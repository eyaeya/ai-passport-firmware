#include "sdkconfig.h"
#include "ap_sync_tcp.h"
#include "ap_firmware_identity.h"
#include "ap_store.h"
#include "ap_sync_json.h"
#include "ap_sync_time_cache.h"
#include "ap_contract_responses.h"
#ifdef AP_EXPERIMENT_SPLIT_LAYOUT
#include "ap_recovery_stage.h"
#endif
#include "cJSON.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* APT1: opcode, response/final/error bits, status, request id, payload length.
 * Every socket is nonblocking. Pending output owns its bytes until fully sent.
 * Per-poll syscall/byte budgets let the owner service cancel and Wi-Fi events. */
enum { STATUS=1, LIST, AUDIO, ACK, DIAGNOSTICS, END, CARD_INFO, TIME_SET, CLEAN_CORRUPT };
enum { RESPONSE=1, FINAL=2, ERROR=4 };
enum { IDLE_MS=10000, END_DRAIN_MS=2000, POLL_STEPS=24, POLL_BYTES=16384 };
typedef struct {
  int listener, client;
  bool ready, request, close_after, end_drain, end_complete, list_complete;
  uint8_t op, tx_flags, background; /* 1 inspection, 2 unaccepted cleanup */
  uint32_t request_id, body_length, audio_offset, audio_remaining;
  size_t rx_header_used, rx_used, tx_used, tx_sent, list_index, list_count;
  ap_sync_config_t config;
  ap_sync_time_cache_t time_cache;
  uint64_t progress_ms, activity_ms, end_deadline_ms;
  char session_id[33], device_id[13], record_id[33];
  uint8_t rx_header[AP_SYNC_TCP_HEADER_BYTES];
  /* One extra byte is the bounded JSON terminator, not an extra payload byte. */
  char rx_body[AP_SYNC_TCP_REQUEST_MAX+1];
  uint8_t tx[AP_SYNC_TCP_HEADER_BYTES+AP_SYNC_TCP_RESPONSE_MAX];
#ifdef AP_EXPERIMENT_SPLIT_LAYOUT
  bool staging, staging_reported;
  uint32_t staging_last;
#endif
} tcp_state_t;
/* Network-only workspace: recording does not retain its RX/TX allocation. */
static tcp_state_t *state;
#define s (*state)
static bool end_requested, end_sent;
static esp_err_t close_error; /* Sticky: unknown teardown cannot be called clean. */
static uint64_t now_ms(void) { return (uint64_t)esp_timer_get_time()/1000; }
static uint32_t le32(const uint8_t *p) {
  return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
}
static void put32(uint8_t *p,uint32_t n) { for(unsigned i=0;i<4;i++)p[i]=(uint8_t)(n>>(8*i)); }
static bool again(void) { return errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR; }
/* lwIP close can wait for a FIN allocation even on O_NONBLOCK sockets.
 * Its send timeout bounds that wait (rounded by the TCP slow-timer cadence). */
static bool close_timeout(int fd) {
  struct timeval timeout={.tv_sec=0,.tv_usec=250000};
  return setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout))==0;
}
static bool nonblock(int fd) { int f=fcntl(fd,F_GETFL,0); return f>=0 && fcntl(fd,F_SETFL,f|O_NONBLOCK)==0; }
static esp_err_t close_fd(int *fd) {
  if(*fd<0)return ESP_OK;
  int value=*fd; *fd=-1;
  /* POSIX/lwIP close owns teardown even when it reports an error. Never replay a
   * close against a descriptor that might have been reused by another task. */
  if(close(value)==0)return ESP_OK;
  close_error=ESP_FAIL;return ESP_FAIL;
}
static void cancel_background(void) {
  if(s.background==1)(void)ap_store_inspection_cancel();
  if(s.background==2)(void)ap_store_cleanup_prepare_cancel();
  s.background=0;
}
static esp_err_t drop_client(void) {
  cancel_background();
#ifdef AP_EXPERIMENT_SPLIT_LAYOUT
  if(s.staging) ap_rs_esp_close();
  s.staging=false;s.staging_last=0;
#endif
  /* The phone has already released BLE before opening TCP. Once its STATUS
   * claims this product session, a dropped TCP connection is cancellation:
   * ask the owner to release Wi-Fi immediately, without a BLE cancel command.
   * Pre-STATUS connection attempts remain retryable. */
  if(s.client>=0 && s.ready)s.end_complete=true;
  esp_err_t e=close_fd(&s.client);
  s.ready=s.request=s.close_after=s.end_drain=false;
  s.rx_header_used=s.rx_used=s.tx_used=s.tx_sent=0;
  s.body_length=0;
  return e;
}
static char *payload(void) { return (char *)s.tx+AP_SYNC_TCP_HEADER_BYTES; }
static void frame(size_t n,uint8_t flags,uint16_t status) {
  memcpy(s.tx,"APT1",4); s.tx[4]=s.op; s.tx[5]=flags;
  s.tx[6]=(uint8_t)status;s.tx[7]=(uint8_t)(status>>8);
  put32(s.tx+8,s.request_id);put32(s.tx+12,(uint32_t)n);
  s.tx_flags=flags;s.tx_used=AP_SYNC_TCP_HEADER_BYTES+n;s.tx_sent=0;
}
static void error_frame(uint16_t status,const char *code,bool disconnect) {
  int n=snprintf(payload(),AP_SYNC_TCP_RESPONSE_MAX,"{\"error\":\"%s\"}",code);
  s.close_after=disconnect;
  frame((size_t)n,RESPONSE|FINAL|ERROR,status);
}
static void formatted(int n,bool final) {
  if(n<0 || (size_t)n>=AP_SYNC_TCP_RESPONSE_MAX)error_frame(500,"storage_failure",true);
  else frame((size_t)n,RESPONSE|(final?FINAL:0),0);
}
static void store_error(esp_err_t e) {
  if(e==AP_STORE_ERR_INSPECTION_CHANGED)error_frame(409,"inspection_changed",false);
  else if(e==AP_STORE_ERR_REQUEST_CONFLICT)error_frame(409,"request_conflict",false);
  else if(e==AP_STORE_ERR_BUSY)error_frame(409,"busy",false);
  else if(e==ESP_ERR_NOT_FOUND)error_frame(404,"record_not_found",false);
  else if(e==ESP_ERR_INVALID_CRC||e==ESP_ERR_INVALID_ARG)error_frame(400,"invalid_request",false);
  else if(e==ESP_ERR_INVALID_STATE||e==ESP_ERR_NO_MEM)error_frame(409,"busy",false);
  else error_frame(500,"storage_failure",false);
}
static void status_frame(void) {
  size_t count=0;esp_err_t e=ap_store_list(NULL,0,&count);
  if((e!=ESP_OK&&e!=ESP_ERR_INVALID_SIZE)||count>AP_STORE_MAX_RECORDS){error_frame(500,"storage_failure",true);return;}
  uint32_t caps=AP_CAP_REQUIRED;
  if(s.config.cloud_begin&&s.config.cloud_status)caps|=AP_CAP_CLOUD_AUTH_V1;
  if(s.config.honor_set)caps|=AP_CAP_HONOR_V2;
  if(s.config.cleanup_enabled)caps|=AP_CAP_CLEAN_CORRUPT_V2;
  if(s.config.firmware_status)caps|=AP_CAP_FIRMWARE_UPDATE_V1;
  size_t n=ap_contract_status_json(payload(),AP_SYNC_TCP_RESPONSE_MAX,s.session_id,s.device_id,(uint32_t)count,(uint32_t)ap_store_corrupt_count(),caps);
  if(!n)error_frame(500,"storage_failure",true);else frame(n,RESPONSE|FINAL,0);
}
static void cleanup_frame(const ap_store_cleanup_result_t *r) {
  ap_contract_clean_state_t state;
  switch(r->state){
    case AP_STORE_CLEAN_ACCEPTED:state=AP_CLEAN_ACCEPTED;break;
    case AP_STORE_CLEAN_COMPLETE:state=AP_CLEAN_COMPLETE;break;
    case AP_STORE_CLEAN_FAILED:state=AP_CLEAN_FAILED;break;
    default:error_frame(500,"storage_failure",false);return;
  }
  const char *error=r->error==AP_STORE_CLEAN_ERROR_NONE?NULL:
    r->error==AP_STORE_CLEAN_ERROR_INSPECTION_CHANGED?"inspection_changed":
    r->error==AP_STORE_CLEAN_ERROR_STORAGE_FAILURE?"storage_failure":"invalid";
  size_t n=ap_contract_clean_json(payload(),AP_SYNC_TCP_RESPONSE_MAX,r->op_id,r->inspection_id,
      state,r->cleared_count,r->target_count,error);
  if(n)frame(n,RESPONSE|FINAL,0);else error_frame(500,"storage_failure",false);
}
static void inspection_frame(void) {
  ap_store_inspection_t inspection;ap_sync_info_t info={0};
  esp_err_t e=ap_store_inspection_get(&inspection);
  if(e!=ESP_OK){store_error(e);return;}
  if(!s.config.info||s.config.info(&info,s.config.ctx)!=ESP_OK){error_frame(500,"storage_failure",false);return;}
  char version[33];if(!ap_firmware_version(version)){error_frame(500,"storage_failure",false);return;}
  const char *credential=info.credential_state==AP_SYNC_CREDENTIAL_READY?"ready":info.credential_state==AP_SYNC_CREDENTIAL_INVALID?"invalid":"uninitialized";
  ap_contract_device_info_t d={.device_id=s.device_id,.firmware_version=version,.credential_state=credential,
    .fontset_id=s.config.honor_set?info.fontset_id:NULL,.clock_known=info.clock_known,.honor_revision=info.honor_revision,.capabilities=AP_CAP_REQUIRED,
    .has_firmware_update=s.config.firmware_status!=NULL};
  if(s.config.honor_set)d.capabilities|=AP_CAP_HONOR_V2;
  if(s.config.cloud_begin&&s.config.cloud_status)d.capabilities|=AP_CAP_CLOUD_AUTH_V1;
  if(s.config.cleanup_enabled)d.capabilities|=AP_CAP_CLEAN_CORRUPT_V2;
  if(s.config.firmware_status)d.capabilities|=AP_CAP_FIRMWARE_UPDATE_V1;
  ap_contract_anchor_t a={.anchor_seq=info.time.anchor_seq,.anchor_monotonic_ms=info.time.anchor_monotonic_ms,
    .anchor_utc_ms=(uint64_t)info.time.anchor_utc_ms,.tz_offset_min=info.time.tz_offset_min};memcpy(a.boot_id,info.time.boot_id,17);
  size_t n=ap_contract_card_info_json(payload(),AP_SYNC_TCP_RESPONSE_MAX,&d,&a,inspection.inspection_id,inspection.targets,inspection.count);
  if(n)frame(n,RESPONSE|FINAL,0);else error_frame(500,"storage_failure",false);
}
static void background_step(void) {
  /* A live, nonpipelining connection is required until the whole plan commits.
   * Check EOF/new-frame before each 4KiB step; accepted plans are independent. */
  uint8_t byte;int n=recv(s.client,&byte,1,MSG_PEEK);
  if(n>=0||!again()){drop_client();return;}
  esp_err_t e;
  if(s.background==1){
    bool complete=false;e=ap_store_inspection_step(&complete);
    if(e!=ESP_OK){cancel_background();store_error(e);return;}
    if(complete){s.background=0;inspection_frame();}
  }else if(s.background==2){
    bool pending=true;ap_store_cleanup_result_t result={0};e=ap_store_cleanup_prepare_step(&pending,&result);
    if(e!=ESP_OK){cancel_background();store_error(e);return;}
    if(!pending){s.background=0;cleanup_frame(&result);}
  }
  s.progress_ms=s.activity_ms=now_ms();
}
#ifdef AP_EXPERIMENT_SPLIT_LAYOUT
/* The staged sender is strictly serial. EOF or unsolicited input prevents
 * the adapter from starting the next Flash change. */
static bool staging_peer_idle(void) {
  uint8_t byte;
  return recv(s.client,&byte,1,MSG_PEEK)<0 && again();
}
static void begin_staging_request(void) {
  const uint8_t *body=(const uint8_t *)s.rx_body;
  if(!ap_rs_session_matches(body,s.session_id,s.device_id) || s.request_id!=s.staging_last+1){
    drop_client();return;
  }
  if (!s.staging_reported && s.op == AP_RS_BEGIN) {
    s.staging_reported = true;
    if (s.config.status_changed) s.config.status_changed("recovery_receiving", s.config.ctx);
  }
  s.ready=s.request=true;s.staging_last=s.request_id;s.close_after=false;
  ap_rs_esp_exchange(s.op,body,s.body_length,(uint8_t *)payload(),staging_peer_idle);
  if (s.op == AP_RS_SEAL && le32((const uint8_t *)payload() + 22) == AP_RU_OK &&
      le32((const uint8_t *)payload() + 26) == AP_RU_PENDING && s.config.status_changed)
    s.config.status_changed("recovery_staged", s.config.ctx);
  frame(AP_RS_REPLY_BYTES,RESPONSE|FINAL,0);
  memcpy(s.tx,"APRS",4);
  s.progress_ms=s.activity_ms=now_ms();
}
#endif
static void begin_request(void) {
#ifdef AP_EXPERIMENT_SPLIT_LAYOUT
  if(s.staging){begin_staging_request();return;}
#endif
  s.request=true;s.close_after=false;s.rx_body[s.body_length]=0;
  cJSON *j=ap_sync_json_parse(s.rx_body,s.body_length);double v=0;
  if(!j){error_frame(400,"invalid_request",true);return;}
  if(!ap_sync_number(j,"v",2,2,&v)){cJSON_Delete(j);error_frame(409,"version_mismatch",true);return;}
  if(!s.ready&&s.op!=STATUS){cJSON_Delete(j);error_frame(409,"version_mismatch",true);return;}
  if(s.ready&&s.op==STATUS){cJSON_Delete(j);error_frame(409,"busy",false);return;}
  const char *const simple[]={"v"};
  const char *const status_keys[]={"v","session_id","protocol_version","record_schema"};
  const char *const audio_keys[]={"v","record_id","offset","length"};
  const char *const ack_keys[]={"v","record_id","byte_length","sha256"};
  const char *const time_keys[]={"v","op_id","utc_ms","tz_offset_min"};
  const char *const clean_keys[]={"v","op_id","inspection_id","targets"};
  bool keys=s.op==STATUS?ap_sync_keys(j,status_keys,4):
    s.op==AUDIO?ap_sync_keys(j,audio_keys,4):s.op==ACK?ap_sync_keys(j,ack_keys,4):
    s.op==TIME_SET?ap_sync_keys(j,time_keys,4):s.op==CLEAN_CORRUPT?ap_sync_keys(j,clean_keys,4):ap_sync_keys(j,simple,1);
  if(!keys){cJSON_Delete(j);error_frame(400,"invalid_request",false);return;}
  if(s.op==STATUS){
    const char *id=ap_sync_hex_member(j,"session_id",32);double protocol=0,schema=0;
    if(!id||strcmp(id,s.session_id)||!ap_sync_number(j,"protocol_version",2,2,&protocol)||!ap_sync_number(j,"record_schema",2,2,&schema))error_frame(409,"version_mismatch",true);
    else{s.ready=true;s.activity_ms=now_ms();status_frame();}
  }else if(s.op==LIST){
    if(s.list_complete){cJSON_Delete(j);error_frame(409,"request_conflict",false);return;}
    s.list_complete=false;s.list_count=0;s.list_index=0;
    esp_err_t e=ap_store_list(NULL,0,&s.list_count);
    if((e!=ESP_OK&&e!=ESP_ERR_INVALID_SIZE)||s.list_count>AP_STORE_MAX_RECORDS)error_frame(500,"storage_failure",true);
  }else if((s.op==AUDIO||s.op==ACK)&&!s.list_complete){error_frame(409,"busy",false);
  }else if(s.op==AUDIO){
    const char *id=ap_sync_hex_member(j,"record_id",32);double offset=0,length=0;
    if(!id||!ap_sync_number(j,"offset",0,AP_CONTRACT_PAYLOAD_MAX_BYTES,&offset)||!ap_sync_number(j,"length",1,AP_CONTRACT_AUDIO_RANGE_MAX_BYTES,&length))error_frame(400,"invalid_range",false);
    else {ap_record_t r;esp_err_t e=ap_store_get(id,&r);
      if(e!=ESP_OK)store_error(e);
      else if(offset>r.byte_length||length>r.byte_length-(uint32_t)offset)error_frame(400,"invalid_range",false);
      else{memcpy(s.record_id,id,33);s.audio_offset=(uint32_t)offset;s.audio_remaining=(uint32_t)length;}}
  }else if(s.op==ACK){
    const char *id=ap_sync_hex_member(j,"record_id",32),*hash=ap_sync_hex_member(j,"sha256",64);double length=0;
    if(!id||!hash||!ap_sync_number(j,"byte_length",1,AP_CONTRACT_PAYLOAD_MAX_BYTES,&length))error_frame(400,"invalid_request",false);
    else{esp_err_t e=ap_store_ack(id,(uint32_t)length,hash);
      if(e!=ESP_OK)store_error(e);
      else {size_t n=ap_contract_ack_json(payload(),AP_SYNC_TCP_RESPONSE_MAX,id);if(!n)error_frame(500,"storage_failure",true);else frame(n,RESPONSE|FINAL,0);}}
  }else if(s.op==TIME_SET){
    const char *id=ap_sync_hex_member(j,"op_id",32);double utc=0,tz=0;ap_sync_time_result_t t={0};
    if(!id||!ap_sync_number(j,"utc_ms",0,9007199254740991.0,&utc)||!ap_sync_number(j,"tz_offset_min",-840,840,&tz))error_frame(400,"invalid_request",false);
    else if(!s.config.set_time)error_frame(400,"unsupported_operation",false);
    else{esp_err_t e=ap_sync_time_apply(&s.time_cache,&s.config,id,(int64_t)utc,(int32_t)tz,&t);
      if(e==ESP_ERR_INVALID_ARG)error_frame(409,"request_conflict",false);
      else if(e!=ESP_OK)error_frame(409,"busy",false);
      else if(!ap_sync_hex(t.boot_id,16)||!t.anchor_seq||t.anchor_utc_ms<0||t.anchor_monotonic_ms>AP_CONTRACT_JS_SAFE_MAX||(uint64_t)t.anchor_utc_ms>AP_CONTRACT_JS_SAFE_MAX)error_frame(500,"storage_failure",false);
      else {ap_contract_anchor_t a={.anchor_seq=t.anchor_seq,.anchor_monotonic_ms=t.anchor_monotonic_ms,.anchor_utc_ms=(uint64_t)t.anchor_utc_ms,.tz_offset_min=t.tz_offset_min};memcpy(a.boot_id,t.boot_id,17);
        size_t n=ap_contract_time_json(payload(),AP_SYNC_TCP_RESPONSE_MAX,id,&a,false);if(!n)error_frame(500,"storage_failure",true);else frame(n,RESPONSE|FINAL,0);}
    }
  }else if(s.op==CARD_INFO){
    if(!s.config.cleanup_enabled||!s.config.info)error_frame(400,"unsupported_operation",false);
    else {esp_err_t e=ap_store_inspection_begin();if(e==ESP_OK)s.background=1;else store_error(e);}
  }else if(s.op==CLEAN_CORRUPT){
    const char *op=ap_sync_hex_member(j,"op_id",32),*inspection=ap_sync_hex_member(j,"inspection_id",32);
    cJSON *array=cJSON_GetObjectItemCaseSensitive(j,"targets");uint8_t targets[80];size_t count=0;bool valid=cJSON_IsArray(array);
    cJSON *item=NULL;cJSON_ArrayForEach(item,array){
      double value=cJSON_IsNumber(item)?item->valuedouble:-1;
      if(count==80||!isfinite(value)||value<0||value>79||value!=floor(value)||(count&&value<=targets[count-1])){valid=false;break;}
      targets[count++]=(uint8_t)value;
    }
    if(!op||!inspection||!valid||!count)error_frame(400,"invalid_request",false);
    else if(!s.config.cleanup_enabled)error_frame(400,"unsupported_operation",false);
    else {bool pending=false;ap_store_cleanup_result_t result={0};
      esp_err_t e=ap_store_cleanup_prepare(op,inspection,targets,count,&pending,&result);
      if(e!=ESP_OK)store_error(e);else if(pending)s.background=2;else cleanup_frame(&result);}
  }else if(s.op==END){end_requested=true;size_t n=ap_contract_end_json(payload(),AP_SYNC_TCP_RESPONSE_MAX);frame(n,RESPONSE|FINAL,0);
  }else error_frame(400,"unsupported_operation",false);
  if(s.ready)s.activity_ms=now_ms();
  cJSON_Delete(j);
}
static bool manifest_valid(const ap_record_t *r) {
  ap_contract_record_t c={0};
  memcpy(c.record_id,r->record_id,sizeof(c.record_id));memcpy(c.device_id,r->device_id,sizeof(c.device_id));
  memcpy(c.boot_id,r->boot_id,sizeof(c.boot_id));memcpy(c.sha256,r->sha256,sizeof(c.sha256));
#define COPY(field) c.field=r->field
  COPY(sequence);COPY(monotonic_ms);COPY(utc_ms);COPY(time_quality);COPY(sample_rate);COPY(channels);COPY(bitrate);COPY(frame_samples);COPY(pre_skip);COPY(valid_samples);COPY(packet_count);COPY(byte_length);COPY(tz_offset_min);COPY(pcm_peak);COPY(anchor_seq);COPY(anchor_monotonic_ms);COPY(anchor_utc_ms);COPY(start_cue_sample);COPY(start_cue_samples);COPY(warn_cue_sample);COPY(warn_cue_samples);COPY(processing_flags);
#undef COPY
  return ap_contract_record_valid(&c);
}
static void list_frame(void) {
  if(s.list_index==s.list_count){frame(0,RESPONSE|FINAL,0);return;}
  ap_record_t r;esp_err_t e=ap_store_get_at(s.list_index++,&r);
  if(e!=ESP_OK){error_frame(500,"storage_failure",true);return;}
  if(!manifest_valid(&r)||strcmp(r.device_id,s.device_id)){error_frame(500,"storage_failure",true);return;}
  formatted(snprintf(payload(),AP_SYNC_TCP_RESPONSE_MAX,
    "{\"v\":2,\"record_schema\":2,\"record_id\":\"%s\",\"device_id\":\"%s\",\"boot_id\":\"%s\",\"sequence\":%" PRIu32
    ",\"monotonic_ms\":%" PRIu64 ",\"utc_ms\":%" PRId64 ",\"time_quality\":\"accurate\",\"codec\":\"opus\",\"container\":\"ap-opus-packets-v1\","
    "\"sample_rate\":%" PRIu32 ",\"channels\":%u,\"bitrate\":%" PRIu32 ",\"frame_samples\":%u,\"pre_skip\":%" PRIu32
    ",\"valid_samples\":%" PRIu32 ",\"packet_count\":%" PRIu32 ",\"byte_length\":%" PRIu32 ",\"sha256\":\"%s\","
    "\"tz_offset_min\":%" PRId32 ",\"pcm_peak\":%" PRIu32 ",\"anchor_seq\":%" PRIu32 ",\"anchor_monotonic_ms\":%" PRIu64 ",\"anchor_utc_ms\":%" PRId64
    ",\"start_cue_sample\":%" PRIu32 ",\"start_cue_samples\":%" PRIu32 ",\"warn_cue_sample\":%" PRIu32 ",\"warn_cue_samples\":%" PRIu32 ",\"processing_flags\":%" PRIu32 "}",
    r.record_id,r.device_id,r.boot_id,r.sequence,r.monotonic_ms,r.utc_ms,r.sample_rate,r.channels,r.bitrate,r.frame_samples,r.pre_skip,r.valid_samples,r.packet_count,r.byte_length,r.sha256,r.tz_offset_min,r.pcm_peak,r.anchor_seq,r.anchor_monotonic_ms,r.anchor_utc_ms,r.start_cue_sample,r.start_cue_samples,r.warn_cue_sample,r.warn_cue_samples,r.processing_flags),false);
}
static void audio_frame(void) {
  size_t n=s.audio_remaining<AP_SYNC_TCP_RESPONSE_MAX?s.audio_remaining:AP_SYNC_TCP_RESPONSE_MAX,got=0;
  esp_err_t e=ap_store_read(s.record_id,s.audio_offset,payload(),n,&got);
  if(e!=ESP_OK||got!=n){error_frame(500,"storage_failure",false);return;}
  s.audio_offset+=(uint32_t)n;s.audio_remaining-=(uint32_t)n;
  frame(n,RESPONSE|(s.audio_remaining?0:FINAL),0);
}
static bool parse_header(void) {
#ifdef AP_EXPERIMENT_SPLIT_LAYOUT
  if(!memcmp(s.rx_header,"APRS",4)) {
    if((s.ready&&!s.staging) || !ap_rs_esp_available() || s.rx_header[5] || s.rx_header[6] || s.rx_header[7])return false;
    s.op=s.rx_header[4];s.request_id=le32(s.rx_header+8);s.body_length=le32(s.rx_header+12);
    if(!s.request_id || s.body_length>AP_SYNC_TCP_REQUEST_MAX || !ap_rs_length_valid(s.op,s.body_length))return false;
    s.staging=true;return true;
  }
  if(s.staging)return false;
#endif
  if(memcmp(s.rx_header,"APT1",4)||s.rx_header[4]<STATUS||s.rx_header[4]>CLEAN_CORRUPT||s.rx_header[5]||s.rx_header[6]||s.rx_header[7])return false;
  s.op=s.rx_header[4];s.request_id=le32(s.rx_header+8);s.body_length=le32(s.rx_header+12);
  return s.request_id && s.body_length && s.body_length<=AP_SYNC_TCP_REQUEST_MAX;
}
esp_err_t ap_sync_tcp_start(const char *session_id,const char *device_id,const ap_sync_config_t *config) {
  if(state||close_error!=ESP_OK)return ESP_ERR_INVALID_STATE;
  if(!ap_sync_hex(session_id,32)||!ap_sync_hex(device_id,12))return ESP_ERR_INVALID_ARG;
  state=calloc(1,sizeof(*state));
  if(!state)return ESP_ERR_NO_MEM;
  s.listener=s.client=-1;end_requested=end_sent=false;
  memcpy(s.session_id,session_id,33);memcpy(s.device_id,device_id,13);if(config)s.config=*config;
  int fd=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
  if(fd<0){free(state);state=NULL;return ESP_FAIL;}
  int one=1;
  /* Production port is fixed. Only a host test can inject an ephemeral port. */
#if !defined(ESP_PLATFORM) && defined(AP_SYNC_TCP_HOST_PORT)
  unsigned port=AP_SYNC_TCP_HOST_PORT;
#else
  unsigned port=AP_SYNC_TCP_PORT;
#endif
  struct sockaddr_in address={.sin_family=AF_INET,.sin_port=htons(port),
    .sin_addr={.s_addr=htonl(INADDR_ANY)}};
  if(!close_timeout(fd)||setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one))!=0||!nonblock(fd)||
     bind(fd,(const struct sockaddr *)&address,sizeof(address))!=0||listen(fd,1)!=0) {
    close_fd(&fd);if(close_error==ESP_OK){free(state);state=NULL;}return ESP_FAIL;
  }
  s.listener=fd;s.activity_ms=now_ms();return ESP_OK;
}
bool ap_sync_tcp_poll(void) {
  if(!state)return false;
  if(s.end_complete)return true;
  if(s.listener<0||close_error!=ESP_OK)return false;
  size_t budget=POLL_BYTES;
  for(unsigned step=0;step<POLL_STEPS && budget;step++) {
    if(s.client<0) {
      int fd=accept(s.listener,NULL,NULL);
      if(fd<0)return false;
      if(!close_timeout(fd)||!nonblock(fd)){close_fd(&fd);return false;}
      s.client=fd;s.progress_ms=now_ms();
    }
    uint64_t now=now_ms();
    if(s.end_drain) {
      uint8_t byte;int n=recv(s.client,&byte,1,0);
      if(n==0 || (n<0&&!again()) || now>=s.end_deadline_ms) {
        drop_client();s.end_complete=true;return true;
      }
      /* No additional business command is accepted after END. */
      return false;
    }
    if(now-s.progress_ms>=IDLE_MS){drop_client();return s.end_complete;}
    if(s.tx_used) {
      size_t n=s.tx_used-s.tx_sent;if(n>budget)n=budget;
      int sent=send(s.client,s.tx+s.tx_sent,n,0);
      if(sent<0){if(!again())drop_client();return s.end_complete;}
      if(sent==0){drop_client();return s.end_complete;}
      s.tx_sent+=(size_t)sent;budget-=(size_t)sent;s.progress_ms=now;
      if(s.ready)s.activity_ms=now;
      if(s.tx_sent<s.tx_used)continue;
      s.tx_used=s.tx_sent=0;
      if(s.tx_flags&FINAL) {
        s.request=false;s.rx_header_used=s.rx_used=s.body_length=0;
        if(s.close_after){drop_client();return s.end_complete;}
#ifdef AP_EXPERIMENT_SPLIT_LAYOUT
        if(s.staging)continue;
#endif
        if(s.op==LIST && !(s.tx_flags&ERROR))s.list_complete=true;
        if(s.op==END && !(s.tx_flags&ERROR)) {end_sent=true;s.end_drain=true;s.end_deadline_ms=now+END_DRAIN_MS;return false;}
      }
      continue;
    }
    if(s.request) {
      if(s.background){background_step();return s.end_complete;}
      if(s.op==LIST)list_frame();
      else if(s.op==AUDIO)audio_frame();
      else {drop_client();return s.end_complete;} /* Single-frame operations already queued. */
      continue;
    }
    bool header=s.rx_header_used<AP_SYNC_TCP_HEADER_BYTES;
    void *dest=header?(void *)(s.rx_header+s.rx_header_used):(void *)(s.rx_body+s.rx_used);
    size_t need=header?AP_SYNC_TCP_HEADER_BYTES-s.rx_header_used:s.body_length-s.rx_used;
    if(need>budget)need=budget;
    int got=recv(s.client,dest,need,0);
    if(got<0){if(!again())drop_client();return s.end_complete;}
    if(got==0){drop_client();return s.end_complete;}
    budget-=(size_t)got;s.progress_ms=now;
    if(header) {
      s.rx_header_used+=(size_t)got;
      if(s.rx_header_used==AP_SYNC_TCP_HEADER_BYTES && !parse_header()){drop_client();return s.end_complete;}
    } else {
      s.rx_used+=(size_t)got;
      if(s.rx_used==s.body_length){begin_request();if(s.client<0)return s.end_complete;}
    }
  }
  return false;
}
esp_err_t ap_sync_tcp_stop(void) {
  if(!state)return close_error;
  esp_err_t client=drop_client(),listener=close_fd(&s.listener);
  s.end_complete=false;memset(s.session_id,0,sizeof(s.session_id));
  esp_err_t result=close_error!=ESP_OK?close_error:client!=ESP_OK?client:listener;
  /* Unknown socket teardown keeps its workspace and blocks future start. */
  if(result==ESP_OK){free(state);state=NULL;}
  return result;
}
uint64_t ap_sync_tcp_last_activity_ms(void){return state?s.activity_ms:0;}
bool ap_sync_tcp_busy(void){return state&&s.client>=0;}
bool ap_sync_tcp_active(void){return state||close_error!=ESP_OK;}
bool ap_sync_tcp_cleanup_confirmed(void){return !ap_sync_tcp_active();}
bool ap_sync_tcp_end_requested(void){return end_requested;}

bool ap_sync_tcp_end_sent(void){return end_sent;}
