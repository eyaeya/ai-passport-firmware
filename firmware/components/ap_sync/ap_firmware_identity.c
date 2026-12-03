#include "ap_firmware_identity.h"
#include "esp_app_desc.h"
#include <stdint.h>
#include <string.h>

static bool label(char out[33], const char field[32]) {
  size_t n = 0;
  while (n < 32 && field[n]) {
    char c = field[n];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == '+')) {
      out[0] = 0; return false;
    }
    out[n++] = c;
  }
  out[n] = 0;
  return n != 0;
}
bool ap_firmware_version(char out[33]) {
  if (!out) return false;
  const esp_app_desc_t *d = esp_app_get_description();
  if (!d) { out[0] = 0; return false; }
  return label(out, d->version);
}
bool ap_firmware_identity_read(ap_firmware_identity_t *out) {
  if (!out) return false;
  memset(out, 0, sizeof(*out));
  const esp_app_desc_t *d = esp_app_get_description();
  if (!d || !label(out->firmware_version, d->version) ||
      !label(out->project_name, d->project_name)) return false;
  /* IDF patches these bytes after linking. Do not use its cached short string:
   * CONFIG_APP_RETRIEVE_LEN_ELF_SHA is 9 in the locked release configuration. */
  const volatile uint8_t *hash = d->app_elf_sha256;
  static const char hex[] = "0123456789abcdef";
  uint8_t any = 0;
  for (unsigned i = 0; i < 32; ++i) {
    uint8_t byte = hash[i]; any |= byte;
    out->app_elf_sha256[2*i] = hex[byte >> 4];
    out->app_elf_sha256[2*i+1] = hex[byte & 15];
  }
  if (!any) { memset(out, 0, sizeof(*out)); return false; }
  return true;
}
