#include "ap_recovery_update_esp.h"
#include "ap_recovery_stage.h"
#include "../../../contracts/flash_layout.h"
#include "ap_contract_codec.h"
#include "esp_app_desc.h"
#include "esp_flash.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/sha256.h"
#include <inttypes.h>
#include <stdlib.h>

#define TARGET_BYTES 0x140000u
#define RUNTIME_TABLE 0x8000u
static const char *const TAG = "ap_recovery_ota";

_Static_assert(AP_LAYOUT_HAS_STAGE && AP_LAYOUT_APP_OFFSET == AP_RU_APP &&
               AP_LAYOUT_APP_BYTES == AP_RU_MAX_APP && AP_LAYOUT_STAGE_OFFSET == AP_RU_STAGE,
               "Recovery update adapter is restricted to the split layout");
_Static_assert(AP_RU_RECORD_B + AP_RU_SECTOR == AP_RU_STAGE + AP_LAYOUT_STAGE_BYTES,
               "Both Recovery records must fit the staging partition");
_Static_assert(AP_LAYOUT_TABLE_BYTES < AP_RU_SECTOR, "Scratch must hold partition table");

#ifdef AP_RU_EXPERIMENT_ROOT
static const uint8_t table_digest[32] = AP_LAYOUT_TABLE_SHA_BYTES;
static const char recovery_project[] = "ai_passport_rec_stage";
static const char root_hex[] = AP_RU_EXPERIMENT_ROOT;
_Static_assert(sizeof(root_hex) == 131, "Uncompressed P-256 point must be 65 bytes");
#endif

static bool authorize(void *context, const ap_ru_manifest_t *manifest) {
    (void)context;
#ifdef AP_RU_EXPERIMENT_ROOT
    /* The NUL-terminated context and exact runtime table digest are signed
     * with LE32 revision, LE32 size and SHA-256 of the exact raw image. */
    static const char domain[] = "ai-passport:recovery-ota:esp32c3:ai_passport_rec_stage:v1";
    uint8_t point[65], digest[32], message[sizeof(domain) + 72];
    for (size_t i = 0; i < sizeof(point); i++) {
        uint8_t hi = ap_contract_nibble(root_hex[2 * i]), lo = ap_contract_nibble(root_hex[2 * i + 1]);
        point[i] = (hi << 4) | lo;
    }
    memcpy(message, domain, sizeof(domain));
    memcpy(message + sizeof(domain), table_digest, sizeof(table_digest));
    ap_contract_p32(message + sizeof(domain) + 32, manifest->revision);
    ap_contract_p32(message + sizeof(domain) + 36, manifest->image_bytes);
    memcpy(message + sizeof(domain) + 40, manifest->sha256, sizeof(manifest->sha256));
    mbedtls_ecp_group group;
    mbedtls_ecp_point key;
    mbedtls_mpi r, s, half_order;
    mbedtls_ecp_group_init(&group);
    mbedtls_ecp_point_init(&key);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    mbedtls_mpi_init(&half_order);
    bool ok = manifest->revision && manifest->image_bytes >= 256 && manifest->image_bytes <= AP_RU_MAX_IMAGE &&
              mbedtls_sha256(message, sizeof(message), digest, 0) == 0 &&
              mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
              mbedtls_ecp_point_read_binary(&group, &key, point, sizeof(point)) == 0 &&
              mbedtls_ecp_check_pubkey(&group, &key) == 0 &&
              mbedtls_mpi_read_binary(&r, manifest->signature, 32) == 0 &&
              mbedtls_mpi_read_binary(&s, manifest->signature + 32, 32) == 0 &&
              mbedtls_mpi_copy(&half_order, &group.N) == 0 &&
              mbedtls_mpi_shift_r(&half_order, 1) == 0 &&
              mbedtls_mpi_cmp_mpi(&s, &half_order) <= 0 &&
              mbedtls_ecdsa_verify(&group, digest, sizeof(digest), &key, &r, &s) == 0;
    mbedtls_mpi_free(&half_order);
    mbedtls_mpi_free(&s);
    mbedtls_mpi_free(&r);
    mbedtls_ecp_point_free(&key);
    mbedtls_ecp_group_free(&group);
    return ok;
#else
    (void)manifest;
    return false;
#endif
}

static bool authorize_predecessor(void *context, const ap_ru_manifest_t *manifest) {
    (void)context;
#ifdef AP_RU_PREDECESSOR_APPLIED_SHA
    static const char pin[] = AP_RU_PREDECESSOR_APPLIED_SHA;
    _Static_assert(sizeof(pin) == 65, "Predecessor pin must be a SHA-256 digest");
    uint8_t fields[104], digest[32];
    ap_contract_p32(fields, manifest->revision);
    ap_contract_p32(fields + 4, manifest->image_bytes);
    memcpy(fields + 8, manifest->sha256, sizeof(manifest->sha256));
    memcpy(fields + 40, manifest->signature, sizeof(manifest->signature));
    if (mbedtls_sha256(fields, sizeof(fields), digest, 0) != 0) return false;
    for (size_t i = 0; i < sizeof(digest); i++) {
        if (digest[i] != ((ap_contract_nibble(pin[2 * i]) << 4) | ap_contract_nibble(pin[2 * i + 1])))
            return false;
    }
    return true;
#else
    (void)manifest;
    return false;
#endif
}

static bool inside(uint32_t offset, size_t size, uint32_t base, uint32_t extent) {
    return size && offset >= base && offset - base < extent && size <= extent - (offset - base);
}

static bool partition_ok(const esp_partition_t *part, uint32_t offset, uint32_t size) {
    return part && part->address == offset && part->size == size && part->erase_size == AP_RU_SECTOR &&
           !part->encrypted && !part->readonly &&
           part->flash_chip == esp_flash_default_chip;
}

static const esp_partition_t *stage_partition(void) {
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, AP_LAYOUT_STAGE_SUBTYPE, "rec_stage");
    return partition_ok(part, AP_RU_STAGE, AP_LAYOUT_STAGE_BYTES) ? part : NULL;
}

static const esp_partition_t *writable_partition(const ap_ru_esp_context_t *context, uint32_t offset, size_t size) {
    if (inside(offset, size, AP_RU_STAGE, AP_LAYOUT_STAGE_BYTES)) return context->stage;
    if (inside(offset, size, AP_RU_TARGET, AP_RU_MAX_IMAGE)) return context->target;
    return NULL;
}

static bool read_flash(void *opaque, uint32_t offset, void *bytes, size_t size) {
    const ap_ru_esp_context_t *context = opaque;
    if (inside(offset, size, AP_RU_APP_JOURNAL, AP_RU_SECTOR))
        return esp_flash_read(NULL, bytes, offset, size) == ESP_OK;
    const esp_partition_t *part = writable_partition(context, offset, size);
    return part && esp_partition_read(part, offset - part->address, bytes, size) == ESP_OK;
}

#ifdef AP_RU_EXPERIMENT_ROOT
static bool program(void *opaque, uint32_t offset, const void *bytes, size_t size) {
    const ap_ru_esp_context_t *context = opaque;
    const esp_partition_t *part = writable_partition(context, offset, size);
    const esp_err_t status = part ? esp_partition_write(part, offset - part->address, bytes, size) : ESP_ERR_INVALID_ARG;
    if (status != ESP_OK && context->peer_idle)
        ESP_LOGW(TAG, "stage program failed offset=%" PRIu32 " bytes=%zu status=%d", offset, size, (int)status);
    return status == ESP_OK;
}

static bool erase_sector(void *opaque, uint32_t offset) {
    const esp_partition_t *part = writable_partition(opaque, offset, AP_RU_SECTOR);
    if (!part || offset % AP_RU_SECTOR ||
        esp_partition_erase_range(part, offset - part->address, AP_RU_SECTOR) != ESP_OK) return false;
    /* Keep the idle watchdog and USB SOF observer serviceable across a full
     * partition rewrite. The core rechecks power before the next mutation. */
    vTaskDelay(1);
    return true;
}
#endif

static bool (*battery_ready)(void);

void ap_ru_esp_set_battery_check(bool (*check)(void)) {
    battery_ready = check;
}

static bool power_ready(void *opaque) {
    const ap_ru_esp_context_t *context = opaque;
    if (!battery_ready || !battery_ready()) {
        if (context && context->peer_idle) ESP_LOGW(TAG, "stage battery insufficient or unavailable");
        return false;
    }
    if (context && context->peer_idle && !context->peer_idle()) {
        ESP_LOGW(TAG, "stage peer socket not idle");
        return false;
    }
    return true;
}

#ifdef AP_RU_EXPERIMENT_ROOT
static ap_ru_check_t image_check(void *opaque, uint32_t offset, const ap_ru_manifest_t *manifest) {
    ap_ru_esp_context_t *context = opaque;
    if ((offset != AP_RU_STAGE && offset != AP_RU_TARGET) ||
        manifest->image_bytes < 256 || manifest->image_bytes > AP_RU_MAX_IMAGE) return AP_RU_MISMATCH;
    uint8_t digest[32];
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    bool ok = mbedtls_sha256_starts(&sha, 0) == 0;
    for (uint32_t at = 0; ok && at < manifest->image_bytes;) {
        uint32_t size = manifest->image_bytes - at;
        if (size > AP_RU_SECTOR) size = AP_RU_SECTOR;
        ok = read_flash(context, offset + at, context->scratch, size) &&
             mbedtls_sha256_update(&sha, context->scratch, size) == 0;
        at += size;
    }
    ok = ok && mbedtls_sha256_finish(&sha, digest) == 0;
    mbedtls_sha256_free(&sha);
    if (!ok) return AP_RU_CHECK_IO;
    if (memcmp(digest, manifest->sha256, sizeof(digest))) return AP_RU_MISMATCH;

    const esp_partition_pos_t position = {.offset = offset, .size = manifest->image_bytes};
    esp_image_metadata_t metadata = {0};
    esp_err_t result = esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &position, &metadata);
    if (result == ESP_ERR_IMAGE_INVALID) return AP_RU_MISMATCH;
    if (result != ESP_OK) return AP_RU_CHECK_IO;
    if (metadata.start_addr != offset || metadata.image_len != manifest->image_bytes ||
        !metadata.image.hash_appended ||
        !inside(metadata.segment_data[0], sizeof(esp_app_desc_t), offset, manifest->image_bytes))
        return AP_RU_MISMATCH;
    esp_app_desc_t description;
    if (!read_flash(context, metadata.segment_data[0], &description, sizeof(description))) return AP_RU_CHECK_IO;
    return description.magic_word == ESP_APP_DESC_MAGIC_WORD &&
           !strncmp(description.project_name, recovery_project, sizeof(description.project_name))
           ? AP_RU_MATCH : AP_RU_MISMATCH;
}
#endif

ap_ru_result_t ap_ru_esp_application_gate(void) {
    ap_ru_esp_context_t context = {.stage = stage_partition()};
    if (!context.stage) return AP_RU_DENIED;
    const ap_ru_io_t io = {.read = read_flash, .authorize = authorize, .ctx = &context,
                           .authorize_predecessor = authorize_predecessor};
    return ap_ru_application_install_gate(&io);
}

ap_ru_result_t ap_ru_esp_bind(ap_ru_esp_context_t *context, ap_ru_io_t *io, uint8_t scratch[AP_RU_SECTOR]) {
    if (!context || !io || !scratch) return AP_RU_DENIED;
    *io = (ap_ru_io_t){0};
#ifndef AP_RU_EXPERIMENT_ROOT
    return AP_RU_DENIED;
#else
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *stage = stage_partition();
    const esp_partition_t *target = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_TEST, "recovery");
    if (!partition_ok(running, AP_RU_APP, AP_RU_MAX_APP) || running->type != ESP_PARTITION_TYPE_APP ||
        running->subtype != ESP_PARTITION_SUBTYPE_APP_FACTORY || !stage || !partition_ok(target, AP_RU_TARGET, TARGET_BYTES))
        return AP_RU_DENIED;
    uint8_t digest[32];
    if (esp_flash_read(NULL, scratch, RUNTIME_TABLE, AP_LAYOUT_TABLE_BYTES) != ESP_OK ||
        mbedtls_sha256(scratch, AP_LAYOUT_TABLE_BYTES, digest, 0) != 0) return AP_RU_IO;
    if (memcmp(digest, table_digest, sizeof(digest))) return AP_RU_DENIED;
    const esp_partition_pos_t position = {.offset = AP_RU_APP, .size = AP_RU_MAX_APP};
    esp_image_metadata_t metadata = {0};
    if (esp_image_get_metadata(&position, &metadata) != ESP_OK) return AP_RU_IO;
    if (metadata.start_addr != AP_RU_APP || metadata.image_len < 256 || metadata.image_len > AP_RU_MAX_APP ||
        !metadata.image.hash_appended) return AP_RU_DENIED;
    *context = (ap_ru_esp_context_t){.stage = stage, .target = target, .scratch = scratch};
    *io = (ap_ru_io_t){.read = read_flash, .program = program, .erase_sector = erase_sector,
                        .power_ready = power_ready, .authorize = authorize, .image_check = image_check,
                        .ctx = context, .running_app_bytes = metadata.image_len,
                        .authorize_predecessor = authorize_predecessor};
    return AP_RU_OK;
#endif
}

ap_ru_result_t ap_ru_esp_boot_resume(void) {
    ap_ru_result_t result = ap_ru_esp_application_gate();
    if (result != AP_RU_BUSY) return result;
    if (!power_ready(NULL)) return AP_RU_DENIED;
    uint8_t *scratch = malloc(AP_RU_SECTOR);
    if (!scratch) return AP_RU_IO;
    ap_ru_esp_context_t context;
    ap_ru_io_t io;
    result = ap_ru_esp_bind(&context, &io, scratch);
    if (result == AP_RU_OK) result = ap_ru_resume(&io, scratch);
    free(scratch);
    return result;
}

ap_ru_result_t ap_ru_esp_ota_status(ap_ru_phase_t *phase, ap_ru_manifest_t *manifest, bool *power_available) {
    if (!power_available) return AP_RU_DENIED;
    uint8_t *scratch = malloc(AP_RU_SECTOR);
    if (!scratch) return AP_RU_IO;
    ap_ru_esp_context_t context;
    ap_ru_io_t io;
    ap_ru_result_t result = ap_ru_esp_bind(&context, &io, scratch);
    if (result == AP_RU_OK) result = ap_ru_state(&io, phase, manifest);
    if (result == AP_RU_OK) *power_available = power_ready(NULL);
    free(scratch);
    return result;
}

ap_ru_result_t ap_ru_esp_ota_reboot_gate(const ap_ru_image_identity_t *expected) {
    if (!power_ready(NULL)) return AP_RU_BUSY;
    uint8_t *scratch = malloc(AP_RU_SECTOR);
    if (!scratch) return AP_RU_IO;
    ap_ru_esp_context_t context;
    ap_ru_io_t io;
    ap_ru_result_t result = ap_ru_esp_bind(&context, &io, scratch);
    if (result == AP_RU_OK) result = ap_ru_reboot_gate(&io, expected);
    free(scratch);
    return result;
}

/* Independent of the boot-resume context. The hotspot worker holds the
 * exclusive application sync owner until its socket is retired. */
static ap_ru_esp_context_t staging;
static ap_ru_io_t staging_io;
static ap_ru_download_t staging_download;

bool ap_rs_esp_available(void) {
#ifdef AP_RU_EXPERIMENT_ROOT
    return true;
#else
    return false;
#endif
}

void ap_rs_esp_close(void) {
    free(staging.scratch);
    staging = (ap_ru_esp_context_t){0};
    staging_io = (ap_ru_io_t){0};
    staging_download = (ap_ru_download_t){0};
}

void ap_rs_esp_exchange(uint8_t op, const uint8_t *body, size_t bytes,
                         uint8_t out[AP_RS_REPLY_BYTES], bool (*peer_idle)(void)) {
    if (!staging.scratch) {
        uint8_t *scratch = malloc(AP_RU_SECTOR);
        ap_ru_result_t result = scratch ? ap_ru_esp_bind(&staging, &staging_io, scratch) : AP_RU_IO;
        if (result != AP_RU_OK) {
            free(scratch);
            ap_rs_reply(out, body, result);
            return;
        }
    }
    staging.peer_idle = peer_idle;
    ap_rs_exchange(&staging_io, &staging_download, op, body, bytes, out);
}
