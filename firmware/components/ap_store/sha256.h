#pragma once
#include <stddef.h>
#include <stdint.h>
typedef struct {
  uint32_t h[8];
  uint64_t bytes;
  unsigned used;
  uint8_t block[64];
} ap_sha256_t;
void ap_sha256_init(ap_sha256_t *s);
void ap_sha256_update(ap_sha256_t *s, const void *data, size_t n);
void ap_sha256_final(ap_sha256_t *s, uint8_t out[32]);
