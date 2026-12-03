#include "ap_recovery_update.h"
#include "ap_contract_codec.h"

#define RECORD_MAGIC 0x55525041u /* APRU */
#define RECORD_CRC 112u
#define RECORD_COMMIT 116u
#define RECORD_LENGTH 120u

_Static_assert(AP_RU_STAGE % AP_RU_SECTOR == 0 && AP_RU_RECORD_A % AP_RU_SECTOR == 0,
               "Recovery scratch must be sector aligned");
_Static_assert((AP_RU_STAGE % 0x10000u) == (AP_RU_TARGET % 0x10000u),
               "Recovery staging and target must share ESP32-C3 MMU alignment");
_Static_assert(AP_RU_RECORD_A + AP_RU_SECTOR == AP_RU_RECORD_B && AP_RU_RECORD_B + AP_RU_SECTOR == 0x2e4000u,
               "Recovery records must end the staging partition");
_Static_assert(AP_RU_TARGET + AP_RU_MAX_IMAGE <= 0x800000u && AP_RU_MAX_IMAGE % AP_RU_SECTOR == 0,
               "Recovery writes must remain in the existing slot");

typedef struct {
  ap_ru_manifest_t manifest;
  ap_ru_phase_t phase;
  unsigned slot;
} record_t;

static uint32_t record_offset(unsigned slot) { return slot ? AP_RU_RECORD_B : AP_RU_RECORD_A; }

static bool bounds(const ap_ru_manifest_t *manifest) {
  return manifest && manifest->revision && manifest->image_bytes >= 256 && manifest->image_bytes <= AP_RU_MAX_IMAGE;
}

static uint32_t round_sector(uint32_t length) { return (length + AP_RU_SECTOR - 1) & ~(AP_RU_SECTOR - 1u); }

static bool accessible(const ap_ru_io_t *io) {
  return io && io->read && io->program && io->erase_sector && io->power_ready && io->authorize && io->image_check &&
         io->running_app_bytes >= 256 && io->running_app_bytes <= AP_RU_MAX_APP;
}

static ap_ru_check_t blank(const ap_ru_io_t *io, uint32_t offset, uint32_t length) {
  uint8_t bytes[256];
  while (length) {
    uint32_t n = length < sizeof(bytes) ? length : sizeof(bytes);
    if (!io->read(io->ctx, offset, bytes, n)) return AP_RU_CHECK_IO;
    for (uint32_t i = 0; i < n; ++i) if (bytes[i] != 0xff) return AP_RU_MISMATCH;
    offset += n;
    length -= n;
  }
  return AP_RU_MATCH;
}

static ap_ru_result_t ready(const ap_ru_io_t *io) {
  if (!accessible(io) || !io->power_ready(io->ctx)) return AP_RU_DENIED;
  ap_ru_check_t legacy = blank(io, AP_RU_APP_JOURNAL, AP_RU_SECTOR);
  return legacy == AP_RU_MATCH ? AP_RU_OK : legacy == AP_RU_CHECK_IO ? AP_RU_IO : AP_RU_BUSY;
}

static bool decode(const uint8_t bytes[RECORD_LENGTH], record_t *out) {
  if (ap_contract_u32(bytes) != RECORD_MAGIC || ap_contract_u32(bytes + RECORD_COMMIT) != 0 ||
      ap_contract_u32(bytes + RECORD_CRC) != ap_contract_crc32(bytes, RECORD_CRC)) return false;
  uint32_t phase = ap_contract_u32(bytes + 4);
  if (phase != AP_RU_PENDING && phase != AP_RU_APPLIED) return false;
  out->phase = (ap_ru_phase_t)phase;
  out->manifest.revision = ap_contract_u32(bytes + 8);
  out->manifest.image_bytes = ap_contract_u32(bytes + 12);
  memcpy(out->manifest.sha256, bytes + 16, sizeof(out->manifest.sha256));
  memcpy(out->manifest.signature, bytes + 48, sizeof(out->manifest.signature));
  return bounds(&out->manifest);
}

static bool same_manifest(const ap_ru_manifest_t *a, const ap_ru_manifest_t *b) {
  return a->revision == b->revision && a->image_bytes == b->image_bytes &&
         !memcmp(a->sha256, b->sha256, sizeof(a->sha256)) && !memcmp(a->signature, b->signature, sizeof(a->signature));
}

static ap_ru_result_t latest(const ap_ru_io_t *io, record_t *out) {
  *out = (record_t){0};
  bool committed = false;
  for (unsigned slot = 0; slot < 2; ++slot) {
    uint8_t bytes[RECORD_LENGTH];
    record_t item = {.slot = slot};
    if (!io->read(io->ctx, record_offset(slot), bytes, sizeof(bytes))) return AP_RU_IO;
    committed |= ap_contract_u32(bytes + RECORD_COMMIT) == 0;
    if (!decode(bytes, &item)) continue;
    if (item.manifest.revision == out->manifest.revision && !same_manifest(&item.manifest, &out->manifest))
      return AP_RU_INVALID_JOURNAL;
    if (item.manifest.revision > out->manifest.revision ||
        (item.manifest.revision == out->manifest.revision && item.phase > out->phase)) *out = item;
  }
  if (out->phase == AP_RU_EMPTY) return committed ? AP_RU_INVALID_JOURNAL : AP_RU_OK;
  if (io->authorize(io->ctx, &out->manifest)) return AP_RU_OK;
  if (out->phase == AP_RU_APPLIED && io->authorize_predecessor &&
      io->authorize_predecessor(io->ctx, &out->manifest)) return AP_RU_OK;
  return AP_RU_INVALID_JOURNAL;
}

static bool erase(const ap_ru_io_t *io, uint32_t offset) {
  return io->power_ready(io->ctx) && io->erase_sector(io->ctx, offset);
}

static bool program(const ap_ru_io_t *io, uint32_t offset, const void *bytes, size_t length) {
  return io->power_ready(io->ctx) && io->program(io->ctx, offset, bytes, length);
}

static ap_ru_result_t persist(const ap_ru_io_t *io, unsigned slot, ap_ru_phase_t phase, const ap_ru_manifest_t *manifest) {
  uint32_t offset = record_offset(slot);
  uint8_t bytes[RECORD_LENGTH], readback[RECORD_LENGTH];
  ap_contract_p32(bytes, RECORD_MAGIC);
  ap_contract_p32(bytes + 4, phase);
  ap_contract_p32(bytes + 8, manifest->revision);
  ap_contract_p32(bytes + 12, manifest->image_bytes);
  memcpy(bytes + 16, manifest->sha256, sizeof(manifest->sha256));
  memcpy(bytes + 48, manifest->signature, sizeof(manifest->signature));
  ap_contract_p32(bytes + RECORD_CRC, ap_contract_crc32(bytes, RECORD_CRC));
  ap_contract_p32(bytes + RECORD_COMMIT, 0);
  if (!erase(io, offset) || !program(io, offset, bytes, RECORD_COMMIT) ||
      !io->read(io->ctx, offset, readback, sizeof(readback)) || memcmp(bytes, readback, RECORD_COMMIT) ||
      ap_contract_u32(readback + RECORD_COMMIT) != UINT32_MAX) return AP_RU_IO;
  if (!program(io, offset + RECORD_COMMIT, bytes + RECORD_COMMIT, sizeof(uint32_t)) ||
      !io->read(io->ctx, offset, readback, sizeof(readback)) || memcmp(bytes, readback, sizeof(bytes))) return AP_RU_IO;
  return AP_RU_OK;
}

static ap_ru_result_t image_status(ap_ru_check_t check) {
  return check == AP_RU_MATCH ? AP_RU_OK : check == AP_RU_CHECK_IO ? AP_RU_IO : AP_RU_INVALID_IMAGE;
}

static ap_ru_check_t target_check(const ap_ru_io_t *io, const ap_ru_manifest_t *manifest) {
  ap_ru_check_t check = io->image_check(io->ctx, AP_RU_TARGET, manifest);
  if (check != AP_RU_MATCH) return check;
  return blank(io, AP_RU_TARGET + manifest->image_bytes, round_sector(manifest->image_bytes) - manifest->image_bytes);
}

ap_ru_result_t ap_ru_state(const ap_ru_io_t *io, ap_ru_phase_t *phase, ap_ru_manifest_t *manifest) {
  if (!accessible(io) || !phase || !manifest) return AP_RU_DENIED;
  record_t record;
  ap_ru_result_t result = latest(io, &record);
  if (result != AP_RU_OK) return result;
  // The signed record proves an earlier install, but an explicit state read
  // must verify the current target before returning an APPLIED receipt.
  if (record.phase == AP_RU_APPLIED) {
    result = image_status(target_check(io, &record.manifest));
    if (result != AP_RU_OK) return result;
  }
  *phase = record.phase;
  *manifest = record.manifest;
  return AP_RU_OK;
}

ap_ru_result_t ap_ru_application_install_gate(const ap_ru_io_t *io) {
  if (!io || !io->read || !io->authorize) return AP_RU_DENIED;
  record_t record;
  ap_ru_result_t result = latest(io, &record);
  if (result != AP_RU_OK) return result;
  return record.phase == AP_RU_PENDING ? AP_RU_BUSY : AP_RU_OK;
}

ap_ru_result_t ap_ru_reboot_gate(const ap_ru_io_t *io, const ap_ru_image_identity_t *expected) {
  if (!accessible(io) || !expected) return AP_RU_DENIED;
  ap_ru_result_t result = ready(io);
  if (result != AP_RU_OK) return result == AP_RU_DENIED ? AP_RU_BUSY : result;
  record_t record;
  result = latest(io, &record);
  if (result != AP_RU_OK) return result;
  if (record.phase != AP_RU_PENDING || record.manifest.revision != expected->revision ||
      record.manifest.image_bytes != expected->image_bytes ||
      memcmp(record.manifest.sha256, expected->sha256, sizeof(expected->sha256))) return AP_RU_DENIED;
  result = image_status(io->image_check(io->ctx, AP_RU_STAGE, &record.manifest));
  if (result != AP_RU_OK) return result;
  return io->power_ready(io->ctx) ? AP_RU_OK : AP_RU_BUSY;
}

static ap_ru_result_t may_stage(const ap_ru_io_t *io, const ap_ru_manifest_t *manifest, record_t *prior) {
  if (!bounds(manifest)) return AP_RU_DENIED;
  ap_ru_result_t result = ready(io);
  if (result != AP_RU_OK) return result;
  result = latest(io, prior);
  if (result != AP_RU_OK) return result;
  if (prior->phase == AP_RU_PENDING) return AP_RU_BUSY;
  if (manifest->revision <= prior->manifest.revision || !io->authorize(io->ctx, manifest)) return AP_RU_DENIED;
  if (prior->phase == AP_RU_APPLIED) return image_status(target_check(io, &prior->manifest));
  return AP_RU_OK;
}

ap_ru_result_t ap_ru_begin(const ap_ru_io_t *io, ap_ru_download_t *download, const ap_ru_manifest_t *manifest) {
  if (!download) return AP_RU_DENIED;
  download->active = false;
  record_t prior;
  ap_ru_result_t result = may_stage(io, manifest, &prior);
  if (result != AP_RU_OK) return result;
  for (uint32_t pos = 0; pos < round_sector(manifest->image_bytes); pos += AP_RU_SECTOR)
    if (!erase(io, AP_RU_STAGE + pos)) return AP_RU_IO;
  *download = (ap_ru_download_t){.manifest = *manifest, .active = true};
  return AP_RU_OK;
}

ap_ru_result_t ap_ru_append(const ap_ru_io_t *io, ap_ru_download_t *download, uint32_t offset,
                            const void *bytes, uint32_t length) {
  if (!accessible(io) || !download || !download->active || !bounds(&download->manifest) || !bytes || !length ||
      offset != download->received || offset >= download->manifest.image_bytes ||
      length > download->manifest.image_bytes - offset) return AP_RU_DENIED;
  if (!program(io, AP_RU_STAGE + offset, bytes, length)) {
    download->active = false;
    return AP_RU_IO;
  }
  download->received += length;
  return AP_RU_OK;
}

ap_ru_result_t ap_ru_seal(const ap_ru_io_t *io, ap_ru_download_t *download) {
  if (!download || !download->active || download->received != download->manifest.image_bytes) return AP_RU_DENIED;
  download->active = false;
  record_t prior;
  ap_ru_result_t result = may_stage(io, &download->manifest, &prior);
  if (result != AP_RU_OK) return result;
  result = image_status(io->image_check(io->ctx, AP_RU_STAGE, &download->manifest));
  if (result != AP_RU_OK) return result;
  return persist(io, prior.phase == AP_RU_EMPTY ? 0 : 1 - prior.slot, AP_RU_PENDING, &download->manifest);
}

static bool copy_sector(const ap_ru_io_t *io, uint32_t pos, uint32_t image_bytes, uint8_t scratch[AP_RU_SECTOR]) {
  uint32_t length = image_bytes - pos < AP_RU_SECTOR ? image_bytes - pos : AP_RU_SECTOR;
  memset(scratch, 0xff, AP_RU_SECTOR);
  return io->read(io->ctx, AP_RU_STAGE + pos, scratch, length) &&
         program(io, AP_RU_TARGET + pos, scratch, AP_RU_SECTOR);
}

ap_ru_result_t ap_ru_resume(const ap_ru_io_t *io, uint8_t scratch[AP_RU_SECTOR]) {
  if (!scratch) return AP_RU_DENIED;
  ap_ru_result_t result = ready(io);
  if (result != AP_RU_OK) return result;
  record_t prior;
  result = latest(io, &prior);
  if (result != AP_RU_OK || prior.phase != AP_RU_PENDING) return result;
  ap_ru_check_t target = target_check(io, &prior.manifest);
  if (target == AP_RU_CHECK_IO) return AP_RU_IO;
  if (target != AP_RU_MATCH) {
    result = image_status(io->image_check(io->ctx, AP_RU_STAGE, &prior.manifest));
    if (result != AP_RU_OK) return result;
    uint32_t length = prior.manifest.image_bytes;
    if (!erase(io, AP_RU_TARGET) || blank(io, AP_RU_TARGET, AP_RU_SECTOR) != AP_RU_MATCH) return AP_RU_IO;
    for (uint32_t pos = AP_RU_SECTOR; pos < round_sector(length); pos += AP_RU_SECTOR)
      if (!erase(io, AP_RU_TARGET + pos) || !copy_sector(io, pos, length, scratch)) return AP_RU_IO;
    if (!copy_sector(io, 0, length, scratch)) return AP_RU_IO;
    result = image_status(target_check(io, &prior.manifest));
    if (result != AP_RU_OK) return result;
  }
  return persist(io, 1 - prior.slot, AP_RU_APPLIED, &prior.manifest);
}
