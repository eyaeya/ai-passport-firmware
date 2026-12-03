#pragma once
#include <stdbool.h>

/* Running image descriptor, not the raw app.bin SHA or a Flash readback. */
typedef struct {
  char firmware_version[33];
  char project_name[33];
  char app_elf_sha256[65];
} ap_firmware_identity_t;
bool ap_firmware_version(char out[33]);
bool ap_firmware_identity_read(ap_firmware_identity_t *out);
