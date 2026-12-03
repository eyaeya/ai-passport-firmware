#pragma once
#include "ap_store.h"
#include "ap_tone.h"
#include <stdbool.h>
typedef enum {
  AP_AUDIO_READY,
  AP_AUDIO_SAVED,
  AP_AUDIO_PLAYING,
  AP_AUDIO_DONE,
  AP_AUDIO_FAILED,
  AP_AUDIO_DISCARDED
} ap_audio_event_t;
typedef struct {
  uint32_t samples, packets, rx_overflows, queue_peak, capture_stack_bytes,
      worker_stack_bytes;
  uint64_t encode_max_us, write_max_us, ready_latency_us, save_latency_us,
      playback_start_latency_us;
  /* Terminal-only throughput counters. Elapsed values include preemption;
   * they are not exclusive CPU-cycle measurements. */
  uint64_t encode_total_us, write_total_us, yield_total_us, pipeline_us,
      capture_read_max_us, capture_queue_wait_total_us, capture_queue_wait_max_us,
      capture_elapsed_us;
  uint32_t encode_calls, encode_over_frame, write_calls, yield_count,
      captured_samples, queued_samples;
  uint32_t playback_samples, playback_total_samples;
  /* TX scheduling observations, NOT calibrated microphone/acoustic ranges.
   * start_* is the conservative union of preview tick + START, including gap.
   * Endpoints are clipped to valid samples in persisted metadata. */
  uint32_t start_cue_sample, start_cue_samples, warn_cue_sample, warn_cue_samples;
  uint32_t cue_written_samples; /* Recording TX only; excludes terminal/idle cues. */
  uint32_t cue_errors; /* Recording/terminal/idle cue faults, not voice failure. */
  uint64_t cue_write_max_us;
  bool playback_started;
  /* Valid only after this job's corresponding task/sample completed. A failed
   * job can have valid metrics; zero bytes with validity false is not headroom. */
  bool worker_stack_valid, capture_stack_valid, record_metrics_valid;
} ap_audio_metrics_t;
/* READY/PLAYING originate on audio tasks and must remain short/nonblocking.
 * Terminal SAVED/DONE/FAILED/DISCARDED runs on the 4 KiB supervisor after the codec's
 * resources/32 KiB stack are reclaimed and busy is cleared. Successful cues
 * leave the codec warm for 2 idle seconds after drain; the terminal does not
 * imply power is already off, and keepalive never retains application owner.
 * Reliable terminal
 * delivery may wait for space in the application's bounded event queue; the
 * application retains audio ownership until it consumes that terminal event. */
typedef void (*ap_audio_callback_t)(ap_audio_event_t event, esp_err_t error,
                                    void *context);
/* Serial startup initialization; allocation failure permits retry. */
esp_err_t ap_audio_init(ap_audio_callback_t cb, void *context);
esp_err_t ap_audio_record(const ap_record_t *record, int64_t pressed_us);
/* Product input starts speculative capture and schedules TICK from its first
 * PCM block, without a separate cue job or delayed RX. Confirm schedules START.
 * Only confirm permits Flash begin;
 * a delayed UI owner can never turn an unconfirmed tap into a saved record. */
esp_err_t ap_audio_preview(const ap_record_t *record, int64_t pressed_us);
void ap_audio_confirm(void);
esp_err_t ap_audio_play(const char *record_id);
/* Lightweight supervisor job: no codec task or whole-waveform allocation.
 * Busy requests are rejected, not queued behind recording. App may retain one
 * pending UI cue; never replace a result/reject cue with an older tick.
 * Preview tick, recording start/warn and committed saved/short are emitted internally.
 * Warm idle accepts the next job immediately; no extra task or delayed job. */
esp_err_t ap_audio_cue(ap_cue_t cue);
/* Stops active work; when idle, cancels warm keepalive via supervisor notification.
 * Power calls never execute on the caller's context. */
void ap_audio_stop(void);
/* Discard wins before the atomic commit boundary; once committing, terminal
 * remains SAVED/FAILED. Never dispatch a tap action until that terminal. */
void ap_audio_discard(void);
bool ap_audio_busy(void);
ap_audio_metrics_t ap_audio_metrics(void);
/* Explicit task-context diagnostic only, never an ISR or per-frame metrics
 * read. IDF reports stack high-water in bytes; zero means unavailable (or no
 * measured headroom). Successful serial initialization keeps the supervisor
 * handle alive for the application lifetime. */
uint32_t ap_audio_supervisor_stack_bytes(void);
