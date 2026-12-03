#include "ap_audio.h"
#include "ap_gain.h"
#include "ap_contracts.h"
#include "ap_metrics.h"
#include "esp_log.h"
#include <inttypes.h>
#include "bsp_audio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "opus.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#define FRAME 960
/* Match one 240-sample RX DMA descriptor at 16 kHz. Reading 320 samples
 * can leave a partial descriptor which the locked IDF driver discards when
 * its receive-pointer queue is near full without an overflow callback. */
#define BLOCK 240
#define MAX_SAMPLES 480000
#define QUEUE_DEPTH 8
_Static_assert(FRAME % BLOCK == 0, "whole PCM blocks per Opus frame");
_Static_assert(MAX_SAMPLES % BLOCK == 0, "whole PCM blocks at recording limit");
/* PCM producer owns I2S; encoder owns Opus and storage. No whole recording
 * buffer. */
typedef struct {
  int16_t pcm[BLOCK];
  uint16_t count;
  esp_err_t error;
} pcm_block_t;
typedef struct {
  bool record, preview;
  ap_cue_t cue;
  ap_record_t metadata;
  char id[33];
  esp_err_t preparation_error; /* supervisor sets before notifying codec task */
} job_t;
static QueueHandle_t jobs, pcm_queue, results;
static TaskHandle_t supervisor_handle;
/* Only the supervisor touches codec power. The worker may use I2S/format while
 * the supervisor waits for its result, but never opens or closes power itself.
 * A keepalive is not an audio job and holds neither busy nor application owner. */
#define CUE_KEEPALIVE_US INT64_C(2000000)
static bool codec_awake;
static int64_t codec_idle_deadline;
static atomic_bool initialized, busy, stop_requested, pcm_queue_timed_out, discarded;
static atomic_bool confirmed, record_active;
enum { FINISH_CAPTURING, FINISH_CANCELLED, FINISH_COMMITTING, FINISH_COMMITTED };
static atomic_int record_finish;
#define PREFIX_BYTES 2048
#define MIN_SAMPLES 16000
typedef struct {
  ap_record_t metadata;
  uint8_t prefix[PREFIX_BYTES];
  size_t prefix_bytes;
  uint32_t samples, peak;
  bool started;
} record_sink_t;
typedef struct {
  ap_tone_t tone;
  bool tick_attempted, start_attempted, warn_attempted;
  uint32_t start_sample, start_end, warn_sample, warn_end;
  uint32_t start_written, warn_written;
} record_cues_t;
static ap_audio_callback_t callback;
static void *callback_context;
static ap_audio_metrics_t metrics;
static portMUX_TYPE metrics_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t pressed_at, playback_requested_at;
static atomic_int_fast64_t stopped_at;
static void notify(ap_audio_event_t event, esp_err_t err) {
  if (callback)
    callback(event, err, callback_context);
}
static void maximum(uint64_t *target, uint64_t value) {
  if (value > *target)
    *target = value;
}
static uint32_t captured_now(void) {
  taskENTER_CRITICAL(&metrics_lock);
  uint32_t count=metrics.captured_samples;
  taskEXIT_CRITICAL(&metrics_lock);
  return count;
}
static void cue_error(void) {
  taskENTER_CRITICAL(&metrics_lock);
  if(metrics.cue_errors!=UINT32_MAX)metrics.cue_errors++;
  taskEXIT_CRITICAL(&metrics_lock);
}
/* Called by the codec consumer, never the high-priority PCM producer. At most
 * one complete 240-sample TX DMA descriptor per consumed PCM block, with a
 * 1 ms deadline. IDF 5.5.3 may abandon a partially filled descriptor when its
 * completed-buffer queue is almost full; shorter writes can insert silence
 * even when every byte is accepted. Explicit tail padding avoids that hole.
 * TX failure abandons the cue, not the intact microphone data. No drain/wake/
 * format transition is allowed while capture is running. */
static void record_cue_step(record_cues_t *c,uint32_t valid,uint32_t budget) {
  if(!budget||atomic_load(&stop_requested)||atomic_load(&discarded))return;
  if(c->tone.cue==AP_CUE_NONE) {
    if(!c->tick_attempted){c->tick_attempted=true;ap_tone_init(&c->tone,AP_CUE_TICK);}
    else if(atomic_load(&confirmed)) {
      if(!c->start_attempted){c->start_attempted=true;ap_tone_init(&c->tone,AP_CUE_START);}
      else if(valid>=400000&&!c->warn_attempted){
        c->warn_attempted=true;ap_tone_init(&c->tone,AP_CUE_WARN);
      }
    }
  }
  int16_t pcm[BLOCK];
  if(c->tone.cue!=AP_CUE_NONE &&
        !atomic_load(&stop_requested)&&!atomic_load(&discarded)){
    size_t want=budget<BLOCK?budget:BLOCK,count=ap_tone_read(&c->tone,pcm,want),sent=0;
    if(!count){c->tone.cue=AP_CUE_NONE;return;}
    memset(pcm+count,0,(BLOCK-count)*sizeof(*pcm));
    uint32_t before=captured_now();int64_t began=esp_timer_get_time();
    esp_err_t e=bsp_audio_write_counted(pcm,sizeof(pcm),&sent,1);
    uint64_t elapsed=(uint64_t)(esp_timer_get_time()-began);uint32_t after=captured_now();
    bool malformed=sent>sizeof(pcm)||(sent%sizeof(*pcm))!=0;
    uint32_t accepted=malformed?0:(uint32_t)(sent/sizeof(*pcm));
    uint32_t tone_accepted=accepted<count?accepted:(uint32_t)count;
    /* The existing early interval conservatively covers both tick and START,
     * including their gap. It remains an uncalibrated scheduling observation. */
    bool start=c->tone.cue!=AP_CUE_WARN;
    uint32_t *first=start?&c->start_sample:&c->warn_sample;
    uint32_t *end=start?&c->start_end:&c->warn_end;
    uint32_t *written=start?&c->start_written:&c->warn_written;
    if(tone_accepted){
      if(!*written)*first=before;
      *written+=tone_accepted;
      /* A later write may follow a long silent gap. Also preserve queued tail
       * when a backlog produces writes with the same capture count. Include
       * accepted zero padding in this conservative scheduling interval; it is
       * not counted as synthesized cue samples or microphone content. */
      uint32_t base=before>*end?before:*end;
      uint32_t scheduled=base>UINT32_MAX-accepted?UINT32_MAX:base+accepted;
      if(after>scheduled)scheduled=after;
      if(scheduled>*end)*end=scheduled;
    }
    taskENTER_CRITICAL(&metrics_lock);
    maximum(&metrics.cue_write_max_us,elapsed);
    metrics.cue_written_samples+=tone_accepted;
    metrics.start_cue_sample=c->start_sample;metrics.start_cue_samples=c->start_end-c->start_sample;
    metrics.warn_cue_sample=c->warn_sample;metrics.warn_cue_samples=c->warn_end-c->warn_sample;
    taskEXIT_CRITICAL(&metrics_lock);
    if(e!=ESP_OK||malformed||sent!=sizeof(pcm)){cue_error();c->tone.cue=AP_CUE_NONE;return;}
    if(c->tone.sample==ap_tone_samples(c->tone.cue))c->tone.cue=AP_CUE_NONE;
  }
}
static uint32_t cue_clip(uint32_t *start,uint32_t end,uint32_t valid) {
  if(*start>=valid||end<=*start){*start=0;return 0;}
  return (end>valid?valid:end)-*start;
}
/* Fixed scalar diagnostics, never audio, record IDs or credentials. These are
 * sequential snapshots; the global last allocation failure can be from another
 * task. Only preparation, terminal and error paths log (not successful frames). */
/* At the locked WARN level, successful jobs must not perform either heap
 * diagnostics or USB console output. This is a C constant comparison: the
 * ESP_LOG_INFO enum must not be used in a preprocessor #if expression. */
#define AUDIO_RESULT_LOG(error, ...) do { \
  if ((error) == ESP_OK) { ESP_LOGI("ap_audio", __VA_ARGS__); } \
  else { ESP_LOGW("ap_audio", __VA_ARGS__); } \
} while (0)
static void audio_memory(const char *stage, esp_err_t error) {
  if (error == ESP_OK && LOG_LOCAL_LEVEL < ESP_LOG_INFO) return;
  ap_metrics_snapshot_t heap = ap_metrics_sample();
  ap_metrics_alloc_failure_t failure = ap_metrics_last_alloc_failure();
  AUDIO_RESULT_LOG(error, "audio stage=%s err=%" PRId32
           " internal_free=%zu internal_largest=%zu internal_min=%zu"
           " dma_free=%zu dma_largest=%zu alloc_fail=%" PRIu32
           " alloc_last_size=%zu alloc_last_caps=0x%08" PRIx32,
           stage, (int32_t)error, heap.free_internal, heap.largest_internal,
           heap.min_internal, heap.free_dma, heap.largest_dma,
           failure.count, failure.size, failure.caps);
}
static void capture(void *arg) {
  (void)arg;
  pcm_block_t block;
  uint32_t total = 0, initial_overflows = bsp_audio_rx_overflows();
  esp_err_t result = ESP_OK;
  bool ready = false;
  int64_t capture_started_us = esp_timer_get_time();
  while (!atomic_load(&stop_requested) && total < MAX_SAMPLES) {
    size_t received = 0;
    size_t want = MAX_SAMPLES - total;
    if (want > BLOCK)
      want = BLOCK;
    int64_t read_started_us = esp_timer_get_time();
    result = bsp_audio_read_counted(block.pcm, want * sizeof(int16_t),
                                    &received, 200);
    uint64_t read_us = esp_timer_get_time() - read_started_us;
    taskENTER_CRITICAL(&metrics_lock);
    maximum(&metrics.capture_read_max_us, read_us);
    taskEXIT_CRITICAL(&metrics_lock);
    if (result != ESP_OK || received != want * sizeof(int16_t)) {
      if (result == ESP_OK)
        result = ESP_FAIL;
      break;
    }
    if (!ready) {
      ready = true;
      notify(AP_AUDIO_READY, ESP_OK);
    }
    block.count = received / 2;
    block.error = ESP_OK;
    total += block.count;
    taskENTER_CRITICAL(&metrics_lock);
    metrics.samples = total;
    metrics.captured_samples = total;
    taskEXIT_CRITICAL(&metrics_lock);
    int64_t send_started_us = esp_timer_get_time();
    int sent = xQueueSend(pcm_queue, &block, pdMS_TO_TICKS(20));
    uint64_t send_us = esp_timer_get_time() - send_started_us;
    taskENTER_CRITICAL(&metrics_lock);
    metrics.capture_queue_wait_total_us += send_us;
    maximum(&metrics.capture_queue_wait_max_us, send_us);
    if (sent == pdTRUE)
      metrics.queued_samples += block.count;
    taskEXIT_CRITICAL(&metrics_lock);
    if (sent != pdTRUE) {
      result = ESP_ERR_TIMEOUT;
      atomic_store(&pcm_queue_timed_out, true);
      break;
    }
    uint32_t peak = uxQueueMessagesWaiting(pcm_queue);
    taskENTER_CRITICAL(&metrics_lock);
    if (peak > metrics.queue_peak)
      metrics.queue_peak = peak;
    taskEXIT_CRITICAL(&metrics_lock);
    if (bsp_audio_rx_overflows() != initial_overflows) {
      result = ESP_FAIL;
      break;
    }
  }
  taskENTER_CRITICAL(&metrics_lock);
  metrics.capture_elapsed_us = esp_timer_get_time() - capture_started_us;
  metrics.rx_overflows = bsp_audio_rx_overflows() - initial_overflows;
  metrics.capture_stack_bytes = uxTaskGetStackHighWaterMark(NULL);
  metrics.capture_stack_valid = true;
  taskEXIT_CRITICAL(&metrics_lock);
  block.count = 0;
  block.error = result;
  /* Consumer always drains through the sentinel, even on encode/write failure.
   */
  xQueueSend(pcm_queue, &block, portMAX_DELAY);
  /* The consumer owns this task's handle and reclaims it after the sentinel.
   * Self-deletion defers stack/TCB release to IDLE, allowing a following short
   * preview/record to overlap the old 3 KiB allocation. Never self-delete; on
   * the single-core C3 the consumer can also delete us at the send boundary,
   * before we reach this suspension. No work follows the terminal send. */
  for (;;)
    vTaskSuspend(NULL);
}
static esp_err_t encode_packet(OpusEncoder *encoder, const int16_t *frame,
                               uint32_t *packets, int64_t *last_yield_us, record_sink_t *sink) {
  unsigned char packet[1275 + 2];
  int64_t started = esp_timer_get_time();
  int size = opus_encode(encoder, frame, FRAME, packet + 2, 1275);
  taskENTER_CRITICAL(&metrics_lock);
  uint64_t encode_us = esp_timer_get_time() - started;
  maximum(&metrics.encode_max_us, encode_us);
  metrics.encode_total_us += encode_us;
  metrics.encode_calls++;
  if (encode_us > 60000)
    metrics.encode_over_frame++;
  taskEXIT_CRITICAL(&metrics_lock);
  if (size <= 0 || size > 1275)
    return ESP_FAIL;
  packet[0] = size & 255;
  packet[1] = (size >> 8) & 255;
  started = esp_timer_get_time();
  esp_err_t error = ESP_OK;
  if (!sink->started) {
    if ((size_t)size + 2 > sizeof(sink->prefix) - sink->prefix_bytes)
      return ESP_ERR_INVALID_SIZE;
    memcpy(sink->prefix + sink->prefix_bytes, packet, size + 2);
    sink->prefix_bytes += size + 2;
    if (sink->samples >= MIN_SAMPLES && atomic_load(&confirmed) &&
        !atomic_load(&discarded)) {
      error = ap_store_begin(&sink->metadata);
      if (error == ESP_OK) {
        sink->started = true;
        error = ap_store_append(sink->prefix, sink->prefix_bytes);
        sink->prefix_bytes = 0;
      }
    }
  } else {
    error = ap_store_append(packet, size + 2);
  }
  taskENTER_CRITICAL(&metrics_lock);
  uint64_t write_us = esp_timer_get_time() - started;
  maximum(&metrics.write_max_us, write_us);
  metrics.write_total_us += write_us;
  metrics.write_calls++;
  taskEXIT_CRITICAL(&metrics_lock);
  if (error == ESP_OK) {
    (*packets)++;
    /* Give priority-0 IDLE an opportunity even with PCM backlog. Check
     * at packet boundaries (including delay-flush packets), so a slow encode
     * can overrun 250 ms; this is not a preemption deadline. Never catch up by
     * sleeping repeatedly. With the locked 1000 Hz ticks, a one-tick delay can
     * expire at the next tick almost immediately. Two ticks span one complete
     * tick interval; other ready tasks can still run first, so this is not an
     * IDLE execution guarantee. Keep the sampling/backpressure checks active. */
    if (esp_timer_get_time() - *last_yield_us >= 250000) {
      int64_t yield_started_us = esp_timer_get_time();
      vTaskDelay(2);
      *last_yield_us = esp_timer_get_time();
      taskENTER_CRITICAL(&metrics_lock);
      metrics.yield_total_us += *last_yield_us - yield_started_us;
      metrics.yield_count++;
      taskEXIT_CRITICAL(&metrics_lock);
    }
  }
  return error;
}
static esp_err_t record_run(const ap_record_t *metadata,bool preview) {
  if (metadata->time_quality != AP_TIME_EXACT || !metadata->anchor_seq)
    return ESP_ERR_INVALID_STATE;
  record_sink_t sink = {.metadata = *metadata};
  record_cues_t cues = {.tick_attempted=!preview};
  int error;
  OpusEncoder *encoder =
      opus_encoder_create(16000, 1, OPUS_APPLICATION_VOIP, &error);
  if (!encoder || error != OPUS_OK) {
    if (encoder)
      opus_encoder_destroy(encoder);
    audio_memory("encoder_create", ESP_ERR_NO_MEM);
    return ESP_ERR_NO_MEM;
  }
  audio_memory("encoder_create", ESP_OK);
  opus_int32 lookahead = 0;
  if (opus_encoder_ctl(encoder, OPUS_SET_BITRATE(metadata->bitrate)) !=
          OPUS_OK ||
      opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(1)) != OPUS_OK ||
      opus_encoder_ctl(encoder, OPUS_SET_VBR(0)) != OPUS_OK ||
      opus_encoder_ctl(encoder, OPUS_SET_DTX(0)) != OPUS_OK ||
      opus_encoder_ctl(encoder, OPUS_SET_INBAND_FEC(0)) != OPUS_OK ||
      opus_encoder_ctl(encoder, OPUS_GET_LOOKAHEAD(&lookahead)) != OPUS_OK ||
      lookahead < 0) {
    opus_encoder_destroy(encoder);
    return ESP_FAIL;
  }
  esp_err_t result = ESP_OK;
  if (atomic_load(&stop_requested)) {
    opus_encoder_destroy(encoder);
    atomic_store(&discarded, true);
    return ESP_OK;
  }
  result = bsp_audio_set_format(16000, 16, 1);
  if (result != ESP_OK) {
    opus_encoder_destroy(encoder);
    return result;
  }
  bsp_audio_set_volume(100);
  xQueueReset(pcm_queue);
  atomic_store(&pcm_queue_timed_out, false);
  /* Log before restarting RX so logging cannot delay draining fresh capture. */
  audio_memory("capture_create_before", ESP_OK);
  if (!atomic_load(&stop_requested))
    result = bsp_audio_restart_capture();
  if (result == ESP_OK) {
    int64_t started = esp_timer_get_time();
    uint64_t mono = (uint64_t)started / 1000;
    if (mono < sink.metadata.monotonic_ms ||
        mono - sink.metadata.monotonic_ms >
          (uint64_t)(9007199254740991LL - sink.metadata.utc_ms)) {
      result = ESP_ERR_INVALID_ARG;
    } else {
      sink.metadata.utc_ms += (int64_t)(mono - sink.metadata.monotonic_ms);
      sink.metadata.monotonic_ms = mono;
    }
    taskENTER_CRITICAL(&metrics_lock);
    metrics.ready_latency_us = started - pressed_at;
    taskEXIT_CRITICAL(&metrics_lock);
  }
  if (result != ESP_OK) {
    opus_encoder_destroy(encoder);
    return result;
  }
  bool cancelled = atomic_load(&stop_requested);
  int64_t pipeline_started_us = esp_timer_get_time();
  int64_t last_yield_us = pipeline_started_us;
  TaskHandle_t capture_task = NULL;
  bool capture_created = !cancelled &&
      xTaskCreate(capture, "ap_capture", 3072, NULL, 7, &capture_task) == pdPASS;
  if (!capture_created) {
    audio_memory(cancelled ? "capture_cancelled" : "capture_create",
                 cancelled ? ESP_OK : ESP_ERR_NO_MEM);
    opus_encoder_destroy(encoder);
    if (cancelled) {
      atomic_store(&discarded, true);
      return ESP_OK;
    }
    return ESP_ERR_NO_MEM;
  }
  int16_t frame[FRAME];
  uint32_t fill = 0, valid = 0, packets = 0;
  pcm_block_t block;
  while (xQueueReceive(pcm_queue, &block, portMAX_DELAY) == pdTRUE) {
    if (block.count == 0) {
      if (result == ESP_OK)
        result = block.error;
      break;
    }
    if (result != ESP_OK)
      continue;
    if (fill + block.count > FRAME) {
      result = ESP_FAIL;
      atomic_store(&stop_requested, true);
      continue;
    }
    memcpy(frame + fill, block.pcm, block.count * sizeof(int16_t));
    fill += block.count;
    valid += block.count;
    sink.samples = valid;
    record_cue_step(&cues,valid,block.count);
    for (unsigned i = 0; i < block.count; i++) {
      int32_t v = block.pcm[i];
      uint32_t magnitude = (uint32_t)(v < 0 ? -v : v);
      if (magnitude > sink.peak) sink.peak = magnitude;
    }
    if (fill == FRAME) {
      result = encode_packet(encoder, frame, &packets, &last_yield_us, &sink);
      fill = 0;
      if (result != ESP_OK)
        atomic_store(&stop_requested, true);
    }
  }
  /* A valid permanent queue and portMAX_DELAY deliver the producer sentinel,
   * including cancellation/read/encode/store failures. All I2S reads and the
   * capture HWM sample precede it. Free the non-running producer synchronously
   * before TX drain, encoder flush/commit or any externally visible terminal;
   * this handle has one owner and is never passed to self-delete. */
  vTaskDelete(capture_task);
  /* Log queue failure on the large worker after capture has ended. Do not add
   * printf stack or logger delays to the 3 KiB PCM producer / success frames. */
  if (atomic_load(&pcm_queue_timed_out))
    audio_memory("capture_queue_timeout", ESP_ERR_TIMEOUT);
  /* Capture has ended. Drain accepted TX before shutdown, never while the
   * bounded PCM queue must remain serviced. A cue fault cannot discard voice. */
  if((cues.start_written||cues.warn_written) && bsp_audio_drain(500,NULL,NULL)!=ESP_OK)
    cue_error();
  /* A discarded preparation is never committed. Flush enough encoder delay,
     then decoder trims real lookahead and valid captured samples. */
  if (result == ESP_OK && valid >= MIN_SAMPLES && atomic_load(&confirmed) &&
      !atomic_load(&discarded)) {
    uint32_t required = valid + (uint32_t)lookahead;
    if (fill) {
      memset(frame + fill, 0, (FRAME - fill) * sizeof(int16_t));
      result = encode_packet(encoder, frame, &packets, &last_yield_us, &sink);
    }
    memset(frame, 0, sizeof(frame));
    while (result == ESP_OK && packets * FRAME < required)
      result = encode_packet(encoder, frame, &packets, &last_yield_us, &sink);
    if (result == ESP_OK) {
      uint32_t start_length=cue_clip(&cues.start_sample,cues.start_end,valid);
      uint32_t warn_length=cue_clip(&cues.warn_sample,cues.warn_end,valid);
      uint32_t flags=(start_length||warn_length)?AP_CONTRACT_CUE_TIMING_UNCALIBRATED:0;
      result = ap_store_update_audio_metadata(sink.peak,cues.start_sample,start_length,
          cues.warn_sample,warn_length,flags);
      taskENTER_CRITICAL(&metrics_lock);
      metrics.start_cue_sample=cues.start_sample;metrics.start_cue_samples=start_length;
      metrics.warn_cue_sample=cues.warn_sample;metrics.warn_cue_samples=warn_length;
      taskEXIT_CRITICAL(&metrics_lock);
    }
    if (result == ESP_OK) {
      int expected = FINISH_CAPTURING;
      /* This CAS is the cancellation boundary. A discard before it wins and
       * aborts; after it commit owns the outcome and must report SAVED/FAILED,
       * never claim DISCARDED for a record already durably made LIVE. */
      if (atomic_compare_exchange_strong(&record_finish, &expected, FINISH_COMMITTING)) {
        result = ap_store_commit(valid, packets, lookahead, NULL);
        if (result == ESP_OK) atomic_store(&record_finish, FINISH_COMMITTED);
      } else {
        atomic_store(&discarded, true);
      }
    }
  } else if (result == ESP_OK) {
    atomic_store(&discarded, true);
  }
  if (sink.started && (result != ESP_OK || atomic_load(&discarded)))
    ap_store_abort();
  taskENTER_CRITICAL(&metrics_lock);
  metrics.samples = valid;
  metrics.packets = packets;
  metrics.pipeline_us = esp_timer_get_time() - pipeline_started_us;
  metrics.record_metrics_valid = true;
  metrics.save_latency_us = stopped_at ? esp_timer_get_time() - stopped_at : 0;
  taskEXIT_CRITICAL(&metrics_lock);
  opus_encoder_destroy(encoder);
  return result;
}
static bool playback_cancelled(void *context) {
  (void)context;
  return atomic_load(&stop_requested);
}
static esp_err_t codec_sleep(void) {
  codec_idle_deadline = 0;
  esp_err_t result = bsp_audio_sleep();
  codec_awake = false;
  /* A delayed idle cleanup failure is diagnostic, not a second terminal event
   * for an already completed job. BSP retains its error and the next wake
   * attempts a fresh open; never spin/retry sleep without a new use. */
  if (result != ESP_OK) audio_memory("codec_sleep_failed", result);
  return result;
}
static esp_err_t codec_wake(void) {
  if (codec_awake) return ESP_OK;
  esp_err_t result = bsp_audio_wake();
  codec_awake = result == ESP_OK;
  audio_memory("wake", result);
  return result;
}
static TickType_t codec_idle_wait(void) {
  if (!codec_idle_deadline) return portMAX_DELAY;
  int64_t remaining = codec_idle_deadline - esp_timer_get_time();
  if (remaining <= 0) return 0;
  TickType_t ticks = pdMS_TO_TICKS((remaining + 999) / 1000);
  return ticks ? ticks : 1;
}
static esp_err_t playback(const char *id) {
  ap_record_t record;
  esp_err_t result = ap_store_get(id, &record);
  if (result != ESP_OK)
    return result;
  int error;
  OpusDecoder *decoder = opus_decoder_create(16000, 1, &error);
  if (!decoder)
    return ESP_ERR_NO_MEM;
  result = bsp_audio_set_format(16000, 16, 1);
  if (result != ESP_OK) {
    opus_decoder_destroy(decoder);
    return result;
  }
  bsp_audio_set_volume(100);
  uint32_t playback_gain = ap_gain_for_peak(record.pcm_peak);
  taskENTER_CRITICAL(&metrics_lock);
  metrics.playback_samples=0;metrics.playback_total_samples=record.valid_samples;
  taskEXIT_CRITICAL(&metrics_lock);
  notify(AP_AUDIO_PLAYING, ESP_OK);
  unsigned char packet[1275], prefix[2];
  int16_t pcm[FRAME];
  uint32_t offset = 0, skip = record.pre_skip, remaining = record.valid_samples,
           packets = 0;
  while (result == ESP_OK && offset < record.byte_length &&
         !atomic_load(&stop_requested)) {
    size_t got = 0;
    result = ap_store_read(id, offset, prefix, 2, &got);
    if (result != ESP_OK || got != 2) {
      result = ESP_FAIL;
      break;
    }
    offset += 2;
    unsigned length = prefix[0] | ((unsigned)prefix[1] << 8);
    if (!length || length > sizeof(packet) ||
        length > record.byte_length - offset) {
      result = ESP_ERR_INVALID_SIZE;
      break;
    }
    result = ap_store_read(id, offset, packet, length, &got);
    if (result != ESP_OK || got != length) {
      result = ESP_FAIL;
      break;
    }
    offset += length;
    int count = opus_decode(decoder, packet, length, pcm, FRAME, 0);
    if (count < 0) {
      result = ESP_FAIL;
      break;
    }
    packets++;
    unsigned drop = skip < (uint32_t)count ? skip : (uint32_t)count;
    skip -= drop;
    unsigned emit = count - drop;
    if (emit > remaining)
      emit = remaining;
    if (emit) {
      ap_gain_apply(pcm + drop, emit, playback_gain);
      size_t sent = 0;
      int64_t start_write = esp_timer_get_time();
      result = bsp_audio_write_counted(pcm + drop, emit * 2, &sent, 500);
      if (result == ESP_OK && sent) {
        taskENTER_CRITICAL(&metrics_lock);
        if (!metrics.playback_started) {
          metrics.playback_start_latency_us =
              start_write - playback_requested_at;
          metrics.playback_started = true;
        }
        taskEXIT_CRITICAL(&metrics_lock);
      }
      if (sent != emit * 2 && result == ESP_OK)
        result = ESP_FAIL;
      remaining -= sent / 2;
      taskENTER_CRITICAL(&metrics_lock);
      metrics.playback_samples=record.valid_samples-remaining;
      taskEXIT_CRITICAL(&metrics_lock);
    }
  }
  if (result == ESP_OK && !atomic_load(&stop_requested) &&
      (remaining || skip || packets != record.packet_count))
    result = ESP_ERR_INVALID_SIZE;
  if (result == ESP_OK && !atomic_load(&stop_requested)) {
    result = bsp_audio_drain(500, playback_cancelled, NULL);
    // A user cancellation intentionally discards the remaining DMA tail.
    if (result == ESP_ERR_INVALID_STATE && atomic_load(&stop_requested))
      result = ESP_OK;
  }
  opus_decoder_destroy(decoder);
  return result;
}
static esp_err_t cue_run(ap_cue_t cue) {
  esp_err_t result = codec_wake();
  if (result == ESP_OK) result = bsp_audio_set_format(16000, 16, 1);
  bsp_audio_set_volume(100);
  ap_tone_t tone; ap_tone_init(&tone, cue);
  int16_t pcm[BLOCK]; /* One TX DMA descriptor; supervisor stack only. */
  while (result == ESP_OK && !atomic_load(&stop_requested)) {
    size_t count = ap_tone_read(&tone, pcm, BLOCK), sent = 0;
    if (!count) break;
    memset(pcm + count, 0, (BLOCK - count) * sizeof(*pcm));
    result = bsp_audio_write_counted(pcm, sizeof(pcm), &sent, 200);
    if (result == ESP_OK && sent != sizeof(pcm)) result = ESP_FAIL;
  }
  if (result == ESP_OK && !atomic_load(&stop_requested)) {
    result = bsp_audio_drain(500, playback_cancelled, NULL);
    if (result == ESP_ERR_INVALID_STATE && atomic_load(&stop_requested)) result = ESP_OK;
  }
  return result;
}
/* Only the supervisor owns/deletes the codec task. The job remains on its
 * stack until deletion, so the child never refers to an expired argument. */
static void worker(void *arg) {
  const job_t *job = arg;
  /* Keep the verified allocation order: reserve the 32 KiB stack before a cold
   * codec wake allocates smaller objects. If wake blocks, this worker must not
   * touch the BSP yet. Notification is a per-task start gate, not a new queue. */
  (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
  esp_err_t result = job->preparation_error;
  if (result == ESP_OK)
    result = job->record ? record_run(&job->metadata,job->preview) : playback(job->id);
  taskENTER_CRITICAL(&metrics_lock);
  metrics.worker_stack_bytes = uxTaskGetStackHighWaterMark(NULL);
  metrics.worker_stack_valid = true;
  taskEXIT_CRITICAL(&metrics_lock);
  /* One job / one result; capture, Opus and storage cleanup precedes send.
   * The supervisor owns the remaining power transition after deleting us.
   * On C3 the higher-priority supervisor may delete us inside this send,
   * before suspension. It is running instead of us, so IDF vTaskDelete(other)
   * frees the stack synchronously. Never self-delete and rely on idle. */
  xQueueSend(results, &result, portMAX_DELAY);
  for (;;)
    vTaskSuspend(NULL);
}
static void supervisor(void *arg) {
  (void)arg;
  job_t job;
  for (;;) {
    /* Prioritize queued work over expiry. Notifications also wake an idle
     * keepalive for stop/cancel without occupying the single job queue. Only
     * this task can close power; a job arriving during a close queues normally
     * and reopens immediately after that in-progress BSP call, never after 2 s. */
    if (xQueueReceive(jobs, &job, 0) != pdTRUE) {
      TickType_t wait = codec_idle_wait();
      if (codec_idle_deadline && !atomic_load(&busy) &&
          (atomic_load(&stop_requested) || wait == 0)) {
        (void)codec_sleep();
        wait = portMAX_DELAY;
      }
      /* busy can already reserve a job whose producer has not enqueued yet.
       * Its enqueue (or failure) notifies us; avoid a zero-timeout spin. */
      if (wait == 0) wait = portMAX_DELAY;
      (void)ulTaskNotifyTake(pdTRUE, wait);
      continue;
    }
    codec_idle_deadline = 0;
    TaskHandle_t codec = NULL;
    esp_err_t result = ESP_ERR_NO_MEM;
    bool keepalive = false;
    audio_memory("worker_create_before", ESP_OK);
    if (job.cue != AP_CUE_NONE) {
      result = cue_run(job.cue);
      if(result!=ESP_OK)cue_error();
      keepalive = result == ESP_OK && !atomic_load(&stop_requested);
    } else if (xTaskCreate(worker, "ap_audio", 32768, &job, 5, &codec) == pdPASS) {
      job.preparation_error = codec_wake();
      xTaskNotifyGive(codec);
      xQueueReceive(results, &result, portMAX_DELAY);
      vTaskDelete(codec);
    } else {
      result = ESP_ERR_NO_MEM;
      audio_memory("worker_create_failed", result);
    }
    /* Success feedback follows durable commit and codec-stack reclamation.
     * Explicit discard/tap never sounds SHORT. Cue failure is reported in
     * metrics while preserving the actual already-committed record outcome. */
    if(job.record && result==ESP_OK){
      ap_cue_t terminal_cue=AP_CUE_NONE;
      if(atomic_load(&record_finish)==FINISH_COMMITTED)terminal_cue=AP_CUE_SAVED;
      else if(atomic_load(&confirmed)&&atomic_load(&record_finish)==FINISH_CAPTURING&&
              ap_audio_metrics().samples<MIN_SAMPLES)terminal_cue=AP_CUE_SHORT;
      if(terminal_cue!=AP_CUE_NONE){
        atomic_store(&stop_requested,false);
        /* A failed recording TX/drain may leave stale DMA data. Successful
         * recording drain can reuse power; faulted TX must reset before cue. */
        esp_err_t cue_result = ap_audio_metrics().cue_errors ? codec_sleep() : ESP_OK;
        if(cue_result==ESP_OK)cue_result=cue_run(terminal_cue);
        if(cue_result!=ESP_OK)cue_error();
        keepalive=cue_result==ESP_OK&&!atomic_load(&stop_requested);
      }
    }
    if (keepalive) {
      /* Start after the actual drain, not after enqueue or guessed duration. */
      codec_idle_deadline = esp_timer_get_time() + CUE_KEEPALIVE_US;
    } else {
      esp_err_t sleep_result = codec_sleep();
      /* A power fault cannot undo a record already durably committed. */
      if (result == ESP_OK && !(job.record &&
          atomic_load(&record_finish) == FINISH_COMMITTED)) result = sleep_result;
    }
    audio_memory("result", result);
    ap_audio_metrics_t sample = ap_audio_metrics();
    /* Terminal-only scalars also explain failed jobs. Validity distinguishes
     * tasks that never ran from measured zero headroom; no producer logging. */
    AUDIO_RESULT_LOG(result, "audio stage=stack_hwm mode=%s err=%" PRId32
             " worker_valid=%u worker_bytes=%u capture_valid=%u capture_bytes=%u",
             job.record ? "record" : job.cue ? "cue" : "play", (int32_t)result,
             (unsigned)sample.worker_stack_valid,
             sample.worker_stack_valid ? (unsigned)sample.worker_stack_bytes : 0u,
             (unsigned)sample.capture_stack_valid,
             sample.capture_stack_valid ? (unsigned)sample.capture_stack_bytes : 0u);
    if (job.record)
      AUDIO_RESULT_LOG(result, "audio stage=record_metrics valid=%u err=%" PRId32
               " samples=%" PRIu32 " packets=%" PRIu32 " encode_max_us=%" PRIu64
               " write_max_us=%" PRIu64 " queue_peak=%" PRIu32
               " rx_overflows=%" PRIu32,
               (unsigned)sample.record_metrics_valid, (int32_t)result,
               sample.samples, sample.packets, sample.encode_max_us,
               sample.write_max_us, sample.queue_peak, sample.rx_overflows);
    if (job.record)
      AUDIO_RESULT_LOG(result, "audio stage=throughput valid=%u err=%" PRId32
               " encode_calls=%" PRIu32 " encode_total_us=%" PRIu64
               " encode_over_frame=%" PRIu32 " write_calls=%" PRIu32
               " write_total_us=%" PRIu64 " yield_count=%" PRIu32
               " yield_total_us=%" PRIu64 " pipeline_us=%" PRIu64
               " capture_us=%" PRIu64 " read_max_us=%" PRIu64
               " queue_wait_total_us=%" PRIu64 " queue_wait_max_us=%" PRIu64
               " captured_samples=%" PRIu32 " queued_samples=%" PRIu32,
               (unsigned)sample.record_metrics_valid, (int32_t)result,
               sample.encode_calls, sample.encode_total_us, sample.encode_over_frame,
               sample.write_calls, sample.write_total_us, sample.yield_count,
               sample.yield_total_us, sample.pipeline_us, sample.capture_elapsed_us,
               sample.capture_read_max_us, sample.capture_queue_wait_total_us,
               sample.capture_queue_wait_max_us, sample.captured_samples,
               sample.queued_samples);
    /* Clearing busy or publishing the terminal event releases app ownership.
     * Both must happen after explicit reclamation of the large stack. */
    atomic_store(&busy, false);
    notify(result == ESP_OK ? (job.record ? (atomic_load(&discarded) ? AP_AUDIO_DISCARDED : AP_AUDIO_SAVED) : AP_AUDIO_DONE)
                            : AP_AUDIO_FAILED,
           result);
  }
}
esp_err_t ap_audio_init(ap_audio_callback_t cb, void *context) {
  /* Called serially at startup; retry is supported after allocation failure. */
  if (atomic_load(&initialized))
    return ESP_ERR_INVALID_STATE;
  jobs = xQueueCreate(1, sizeof(job_t));
  pcm_queue = xQueueCreate(QUEUE_DEPTH, sizeof(pcm_block_t));
  results = xQueueCreate(1, sizeof(esp_err_t));
  if (!jobs || !pcm_queue || !results)
    goto failed;
  callback = cb;
  callback_context = context;
  if (xTaskCreate(supervisor, "ap_audio_ctl", 4096, NULL, 6, &supervisor_handle) != pdPASS)
    goto failed;
  atomic_store(&initialized, true);
  return ESP_OK;
failed:
  if (results)
    vQueueDelete(results);
  if (pcm_queue)
    vQueueDelete(pcm_queue);
  if (jobs)
    vQueueDelete(jobs);
  results = pcm_queue = jobs = NULL;
  supervisor_handle = NULL;
  callback = NULL;
  callback_context = NULL;
  return ESP_ERR_NO_MEM;
}
static esp_err_t begin_record(const ap_record_t *record, int64_t pressed_us,
                              bool is_confirmed) {
  bool expected = false;
  if (!atomic_load(&initialized) || !record ||
      !atomic_compare_exchange_strong(&busy, &expected, true))
    return ESP_ERR_INVALID_STATE;
  atomic_store(&stop_requested, false);
  atomic_store(&discarded, false);
  atomic_store(&confirmed, is_confirmed);
  atomic_store(&record_active, true);
  atomic_store(&record_finish, FINISH_CAPTURING);
  pressed_at = pressed_us;
  stopped_at = 0;
  taskENTER_CRITICAL(&metrics_lock);
  memset(&metrics, 0, sizeof(metrics));
  taskEXIT_CRITICAL(&metrics_lock);
  job_t job = {.record = true, .preview = !is_confirmed, .metadata = *record};
  if (xQueueSend(jobs, &job, 0) != pdTRUE) {
    atomic_store(&busy, false);
    xTaskNotifyGive(supervisor_handle);
    return ESP_FAIL;
  }
  xTaskNotifyGive(supervisor_handle);
  return ESP_OK;
}
esp_err_t ap_audio_record(const ap_record_t *record, int64_t pressed_us) {
  return begin_record(record, pressed_us, true);
}
esp_err_t ap_audio_preview(const ap_record_t *record, int64_t pressed_us) {
  return begin_record(record, pressed_us, false);
}
void ap_audio_confirm(void) {
  if (atomic_load(&busy) && atomic_load(&record_active) &&
      !atomic_load(&discarded) && !atomic_load(&stop_requested))
    atomic_store(&confirmed, true);
}
esp_err_t ap_audio_play(const char *id) {
  bool expected = false;
  if (!atomic_load(&initialized) || !id || strlen(id) != 32 ||
      !atomic_compare_exchange_strong(&busy, &expected, true))
    return ESP_ERR_INVALID_STATE;
  atomic_store(&stop_requested, false);
  atomic_store(&record_active, false);
  playback_requested_at = esp_timer_get_time();
  taskENTER_CRITICAL(&metrics_lock);
  metrics.worker_stack_valid = metrics.capture_stack_valid = false;
  metrics.record_metrics_valid = false;
  metrics.worker_stack_bytes = metrics.capture_stack_bytes = 0;
  metrics.playback_started = false;
  metrics.playback_start_latency_us = 0;
  metrics.playback_samples=metrics.playback_total_samples=0;
  taskEXIT_CRITICAL(&metrics_lock);
  job_t job = {.record = false};
  memcpy(job.id, id, 33);
  if (xQueueSend(jobs, &job, 0) != pdTRUE) {
    atomic_store(&busy, false);
    xTaskNotifyGive(supervisor_handle);
    return ESP_FAIL;
  }
  xTaskNotifyGive(supervisor_handle);
  return ESP_OK;
}
esp_err_t ap_audio_cue(ap_cue_t cue) {
  bool expected = false;
  if (!atomic_load(&initialized) || !ap_tone_samples(cue) ||
      !atomic_compare_exchange_strong(&busy, &expected, true)) return ESP_ERR_INVALID_STATE;
  atomic_store(&stop_requested, false); atomic_store(&record_active, false);
  taskENTER_CRITICAL(&metrics_lock);
  memset(&metrics, 0, sizeof(metrics));
  taskEXIT_CRITICAL(&metrics_lock);
  job_t job = {.cue = cue};
  if (xQueueSend(jobs, &job, 0) != pdTRUE) {
    atomic_store(&busy, false); xTaskNotifyGive(supervisor_handle); return ESP_FAIL;
  }
  xTaskNotifyGive(supervisor_handle);
  return ESP_OK;
}
void ap_audio_discard(void) {
  int expected = FINISH_CAPTURING;
  if (atomic_load(&record_active) &&
      atomic_compare_exchange_strong(&record_finish, &expected, FINISH_CANCELLED))
    atomic_store(&discarded, true);
  ap_audio_stop();
}
void ap_audio_stop(void) {
  stopped_at = esp_timer_get_time();
  atomic_store(&stop_requested, true);
  if (atomic_load(&initialized)) xTaskNotifyGive(supervisor_handle);
}
bool ap_audio_busy(void) { return atomic_load(&busy); }
ap_audio_metrics_t ap_audio_metrics(void) {
  taskENTER_CRITICAL(&metrics_lock);
  ap_audio_metrics_t copy = metrics;
  taskEXIT_CRITICAL(&metrics_lock);
  return copy;
}
uint32_t ap_audio_supervisor_stack_bytes(void) {
  /* The initialized release/store publishes the handle after task creation.
   * There is no runtime teardown or replacement after successful init. */
  if (!atomic_load(&initialized)) return 0;
  TaskHandle_t handle = supervisor_handle;
  return handle ? (uint32_t)uxTaskGetStackHighWaterMark(handle) : 0;
}
