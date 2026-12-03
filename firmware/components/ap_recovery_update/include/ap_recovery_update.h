#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Recovery OTA for the experimental 8 MiB layout with a staging partition. */
#define AP_RU_SECTOR 4096u
#define AP_RU_APP 0x10000u
#define AP_RU_STAGE 0x1c0000u
#define AP_RU_RECORD_A 0x2e2000u
#define AP_RU_RECORD_B 0x2e3000u
#define AP_RU_TARGET 0x6c0000u
#define AP_RU_APP_JOURNAL 0x6b8000u
#define AP_RU_MAX_APP (AP_RU_STAGE - AP_RU_APP)
#define AP_RU_MAX_IMAGE (AP_RU_RECORD_A - AP_RU_STAGE)

typedef struct {
  uint32_t revision;
  uint32_t image_bytes;
  uint8_t sha256[32];
  uint8_t signature[64];
} ap_ru_manifest_t;

typedef struct ap_ru_image_identity {
  uint32_t revision, image_bytes;
  uint8_t sha256[32];
} ap_ru_image_identity_t;

typedef enum { AP_RU_MATCH, AP_RU_MISMATCH, AP_RU_CHECK_IO } ap_ru_check_t;
typedef struct {
  bool (*read)(void *ctx, uint32_t offset, void *bytes, size_t length);
  bool (*program)(void *ctx, uint32_t offset, const void *bytes, size_t length);
  bool (*erase_sector)(void *ctx, uint32_t offset);
  bool (*power_ready)(void *ctx);
  bool (*authorize)(void *ctx, const ap_ru_manifest_t *manifest);
  ap_ru_check_t (*image_check)(void *ctx, uint32_t offset, const ap_ru_manifest_t *manifest);
  void *ctx;
  uint32_t running_app_bytes;
  /* Optional pin for an already-installed predecessor. Never authorizes a
   * new download or a pending write. */
  bool (*authorize_predecessor)(void *ctx, const ap_ru_manifest_t *manifest);
} ap_ru_io_t;

typedef enum { AP_RU_EMPTY = 0, AP_RU_PENDING = 1, AP_RU_APPLIED = 2 } ap_ru_phase_t;
typedef enum { AP_RU_OK, AP_RU_DENIED, AP_RU_IO, AP_RU_BUSY, AP_RU_INVALID_IMAGE,
               AP_RU_INVALID_JOURNAL } ap_ru_result_t;
typedef struct {
  ap_ru_manifest_t manifest;
  uint32_t received;
  bool active;
} ap_ru_download_t;

/* The adapter must verify the live partition and running-image extent and hold
 * exclusive maintenance ownership through begin/append/seal, with one active
 * download object. A new boot must discard any previous download object. It
 * must also acquire this ownership before calling resume. authorize checks
 * a signed Recovery manifest and the device's minimum permitted revision.
 * image_check checks exact size, signed digest, image role and loader validity.
 * Flash callbacks may return failure after changing some or all bytes. After
 * an ambiguous seal or apply, query the durable state before continuing. */
/* APPLIED reports the manifest checked at installation. It is not a runtime
 * boot proof. EMPTY returns a zeroed manifest. */
ap_ru_result_t ap_ru_state(const ap_ru_io_t *io, ap_ru_phase_t *phase, ap_ru_manifest_t *manifest);
/* Read/authorize callbacks only. An ordinary app installer may proceed on OK. */
ap_ru_result_t ap_ru_application_install_gate(const ap_ru_io_t *io);
/* Verify the exact pending package and current power readiness before requesting a reboot. */
ap_ru_result_t ap_ru_reboot_gate(const ap_ru_io_t *io, const ap_ru_image_identity_t *expected);
ap_ru_result_t ap_ru_begin(const ap_ru_io_t *io, ap_ru_download_t *download, const ap_ru_manifest_t *manifest);
ap_ru_result_t ap_ru_append(const ap_ru_io_t *io, ap_ru_download_t *download, uint32_t offset,
                            const void *bytes, uint32_t length);
ap_ru_result_t ap_ru_seal(const ap_ru_io_t *io, ap_ru_download_t *download);
ap_ru_result_t ap_ru_resume(const ap_ru_io_t *io, uint8_t scratch[AP_RU_SECTOR]);
