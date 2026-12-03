#pragma once
#include <stdbool.h>
#include <stdint.h>
#define AP_CONFETTI_CAPACITY 64u
typedef struct {
  int32_t x, y, vx, vy;
  uint16_t age_ms, life_ms, angle, flip;
  uint8_t spin, flip_step, width, height, color, downward;
} ap_confetti_particle_t;
typedef struct {
  ap_confetti_particle_t particles[AP_CONFETTI_CAPACITY];
  uint64_t last_ms, auto_ms;
  uint32_t random;
  bool active;
  uint8_t cursor;
} ap_confetti_t;
/* Pure fixed-point state; no allocations, no owner/user-activity events. */
void ap_confetti_start(ap_confetti_t *s, uint64_t now, uint32_t seed);
void ap_confetti_stop(ap_confetti_t *s);
void ap_confetti_burst(ap_confetti_t *s, bool down, uint64_t now);
void ap_confetti_step(ap_confetti_t *s, uint64_t now);
unsigned ap_confetti_count(const ap_confetti_t *s);
int16_t ap_confetti_sin(uint16_t angle);
