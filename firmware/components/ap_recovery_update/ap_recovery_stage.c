#include "ap_recovery_stage.h"
#include "ap_contract_codec.h"

_Static_assert(AP_RU_EMPTY == 0 && AP_RU_PENDING == 1 && AP_RU_APPLIED == 2 &&
               AP_RU_OK == 0 && AP_RU_DENIED == 1 && AP_RU_IO == 2 && AP_RU_BUSY == 3 &&
               AP_RU_INVALID_IMAGE == 4 && AP_RU_INVALID_JOURNAL == 5,
               "Recovery staging receipt wire values are fixed");

bool ap_rs_length_valid(uint8_t op, size_t bytes) {
  if (op == AP_RS_BEGIN) return bytes == AP_RS_BEGIN_BYTES;
  if (op == AP_RS_APPEND) return bytes > AP_RS_ID_BYTES + 4 && bytes <= AP_RS_ID_BYTES + 4 + AP_RS_MAX_CHUNK;
  return (op == AP_RS_SEAL || op == AP_RS_STATE) && bytes == AP_RS_ID_BYTES;
}

bool ap_rs_session_matches(const uint8_t *identity, const char session[33], const char card[13]) {
  if (!identity || !ap_contract_hex(session, 32) || !ap_contract_hex(card, 12)) return false;
  for (size_t i = 0; i < AP_RS_ID_BYTES; i++) {
    const char *hex = i < 16 ? session + i * 2 : card + (i - 16) * 2;
    if (identity[i] != ((ap_contract_nibble(hex[0]) << 4) | ap_contract_nibble(hex[1]))) return false;
  }
  return true;
}

void ap_rs_reply(uint8_t out[AP_RS_REPLY_BYTES], const uint8_t identity[AP_RS_ID_BYTES], ap_ru_result_t result) {
  memset(out, 0, AP_RS_REPLY_BYTES);
  if (identity) memcpy(out, identity, AP_RS_ID_BYTES);
  ap_contract_p32(out + 22, result);
}

void ap_rs_exchange(const ap_ru_io_t *io, ap_ru_download_t *download, uint8_t op,
                    const uint8_t *body, size_t bytes, uint8_t out[AP_RS_REPLY_BYTES]) {
  ap_ru_result_t result = AP_RU_DENIED;
  ap_ru_manifest_t manifest = {0};
  uint32_t phase = AP_RU_EMPTY, received = 0;
  if (!download || !body || !ap_rs_length_valid(op, bytes)) {
    ap_rs_reply(out, body && bytes >= AP_RS_ID_BYTES ? body : NULL, result);
    return;
  }
  const uint8_t *data = body + AP_RS_ID_BYTES;
  if (op == AP_RS_BEGIN && !download->active) {
    manifest.revision = ap_contract_u32(data);
    manifest.image_bytes = ap_contract_u32(data + 4);
    memcpy(manifest.sha256, data + 8, sizeof(manifest.sha256));
    memcpy(manifest.signature, data + 40, sizeof(manifest.signature));
    result = ap_ru_begin(io, download, &manifest);
  } else if (op == AP_RS_APPEND) {
    result = ap_ru_append(io, download, ap_contract_u32(data), data + 4, (uint32_t)(bytes - AP_RS_ID_BYTES - 4));
  } else if (op == AP_RS_SEAL) {
    result = ap_ru_seal(io, download);
  } else if (op == AP_RS_STATE && !download->active) {
    result = AP_RU_OK;
  }
  if (result == AP_RU_OK && download->active) {
    phase = AP_RS_RECEIVING;
    manifest = download->manifest;
    received = download->received;
  } else if (result == AP_RU_OK) {
    ap_ru_phase_t durable;
    result = ap_ru_state(io, &durable, &manifest);
    if (result == AP_RU_OK) {
      phase = durable;
      received = manifest.image_bytes;
    }
  }
  ap_rs_reply(out, body, result);
  if (result == AP_RU_OK) {
    ap_contract_p32(out + 26, phase);
    ap_contract_p32(out + 30, received);
    ap_contract_p32(out + 34, manifest.image_bytes);
    ap_contract_p32(out + 38, manifest.revision);
    memcpy(out + 42, manifest.sha256, sizeof(manifest.sha256));
  }
}
