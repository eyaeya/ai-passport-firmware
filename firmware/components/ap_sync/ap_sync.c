#include "ap_sync.h"
#include "../../../contracts/flash_layout.h"
#include "ap_firmware_identity.h"
#include "ap_recovery_update.h"
#include "ap_sync_bootstrap.h"
#include "ap_sync_json.h"
#include "ap_sync_tcp.h"
#include "ap_sync_time_cache.h"
#include "ap_sync_validation.h"
#include "ap_contract_responses.h"
#include "arch/sys_arch.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "nimble/ble.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "store/config/ble_store_config.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
void ble_store_config_init(void);
#if !CONFIG_BT_NIMBLE_SECURITY_ENABLE || !CONFIG_BT_NIMBLE_SM_SC || CONFIG_BT_NIMBLE_SM_LVL != 1
#error "Reviewed GATT baseline requires security level 1; no new pairing"
#endif
#define NO_CONN BLE_HS_CONN_HANDLE_NONE
#define SESSION_IDLE_MS 60000
#define SESSION_MAX_MS 300000
/* Keep a full ATT response plus its L2CAP header within one controller ACL packet. */
#define SYNC_ATT_MTU 247
_Static_assert(SYNC_ATT_MTU + 4 <= BLE_ACL_MAX_PKT_SIZE, "Sync ATT response must fit one ACL packet");
/* ESP-IDF task stack sizes are bytes. APH2/NVS runs on this persistent
 * worker too; the former 4 KiB budget overflowed on a real honor commit.
 * Reserve before UI/audio initialization; verify target high-water after IO. */
#define SYNC_WORKER_STACK_BYTES 8192
static const char *TAG="ap_sync";
static const ble_uuid128_t service_uuid =
    BLE_UUID128_INIT(0x01, 0xd2, 0xa4, 0x12, 0x8e, 0x6c, 0x22, 0x9c, 0x7b, 0x4f,
                     0x30, 0x6f, 0x01, 0x00, 0x7a, 0x8e);
static const ble_uuid128_t control_uuid =
    BLE_UUID128_INIT(0x01, 0xd2, 0xa4, 0x12, 0x8e, 0x6c, 0x22, 0x9c, 0x7b, 0x4f,
                     0x30, 0x6f, 0x02, 0x00, 0x7a, 0x8e);
static const ble_uuid128_t status_uuid =
    BLE_UUID128_INIT(0x01, 0xd2, 0xa4, 0x12, 0x8e, 0x6c, 0x22, 0x9c, 0x7b, 0x4f,
                     0x30, 0x6f, 0x03, 0x00, 0x7a, 0x8e);

static ap_sync_config_t config;
static SemaphoreHandle_t mutex;
static QueueHandle_t commands;
static TaskHandle_t worker_handle;
static esp_netif_t *ap_netif;
static uint16_t connection=NO_CONN,status_handle;
static uint32_t link_epoch,session_epoch;
static uint8_t own_addr_type;
static bool advertising_data_ready,active,ending,wifi_initialized,tcp_started,app_acquired,cleanup_failed;
static uint64_t started_ms;
static bool start_consumed;
static char device_id[13],session_id[33],ssid[33],start_request[33];
static char response[512]="{}",control_buffer[512];
/* Used only by the NimBLE host callback; the worker publishes to response. */
static char status_snapshot[sizeof(response)];
static uint16_t status_snapshot_bytes;
static size_t control_used;
static uint64_t control_last;
typedef enum { CMD_INFO,CMD_FIRMWARE_STATUS,CMD_FIRMWARE_ENTER,CMD_RECOVERY_OTA_STATUS,CMD_RECOVERY_OTA_REBOOT,
               CMD_TIME,CMD_START,CMD_CANCEL,CMD_SYNC_STOP,CMD_AUTH_BEGIN,CMD_SYNC_INVENTORY,
               CMD_AUTH_STATUS,CMD_AUTH_CANCEL,CMD_HONOR,CMD_UNSUPPORTED } command_kind_t;
typedef struct {
  command_kind_t kind; uint16_t conn; uint32_t epoch;
  char request_id[33],target[33],stop_card[13],stop_session[33];int64_t utc_ms;int32_t timezone;
  char payload[151], server_tag[129];
  uint32_t ota_revision, ota_image_bytes;
  bool staged_handoff;
} command_t;
static ap_sync_time_cache_t time_cache;
static uint32_t time_cache_epoch;
static uint64_t now_ms(void){return (uint64_t)esp_timer_get_time()/1000;}
/* AP_SYNC_VALIDATION_DIAGNOSTICS_BEGIN: tested as the actual source block. */
#if defined(AP_VALIDATION_BUILD) && AP_VALIDATION_BUILD == 1
static portMUX_TYPE validation_mux = portMUX_INITIALIZER_UNLOCKED;
static ap_sync_validation_t validation_ble;
static void validation_increment(uint32_t *value) {
  if (*value != UINT32_MAX) ++*value;
}
static void validation_invalidate_sample(void) {
  validation_ble.valid_bits &= ~AP_SYNC_VALIDATION_VALID_HOST_SAMPLE;
  validation_ble.adv_active = 0;
  validation_ble.current_connected = 0;
  validation_ble.sample_monotonic_ms = 0;
}
static void validation_clear_attempt(void) {
  validation_ble.valid_bits &= AP_SYNC_VALIDATION_VALID_RESET_REASON;
  validation_ble.ensure_addr_rc = validation_ble.infer_addr_rc = 0;
  validation_ble.adv_data_rc = validation_ble.adv_start_rc = 0;
  validation_invalidate_sample();
}
static void validation_stage(uint32_t stage) {
  portENTER_CRITICAL(&validation_mux);
  validation_ble.stage = stage;
  validation_invalidate_sample();
  if (stage == AP_SYNC_VALIDATION_HOST_SYNCED) {
    validation_increment(&validation_ble.host_synced_count);
    validation_clear_attempt();
  } else if (stage == AP_SYNC_VALIDATION_CONNECTED) {
    validation_increment(&validation_ble.connect_count);
  } else if (stage == AP_SYNC_VALIDATION_DISCONNECTED) {
    validation_increment(&validation_ble.disconnect_count);
  }
  portEXIT_CRITICAL(&validation_mux);
}
static int validation_result(uint32_t stage, uint32_t bit, int result) {
  portENTER_CRITICAL(&validation_mux);
  validation_ble.stage = stage;
  validation_invalidate_sample();
  if (bit == AP_SYNC_VALIDATION_VALID_ENSURE_ADDR) validation_ble.ensure_addr_rc = result;
  else if (bit == AP_SYNC_VALIDATION_VALID_INFER_ADDR) validation_ble.infer_addr_rc = result;
  else if (bit == AP_SYNC_VALIDATION_VALID_ADV_DATA) validation_ble.adv_data_rc = result;
  else if (bit == AP_SYNC_VALIDATION_VALID_ADV_START) validation_ble.adv_start_rc = result;
  validation_ble.valid_bits |= bit;
  portEXIT_CRITICAL(&validation_mux);
  return result;
}
static void validation_reset(int reason) {
  portENTER_CRITICAL(&validation_mux);
  validation_clear_attempt();
  validation_ble.stage = AP_SYNC_VALIDATION_HOST_RESET;
  validation_increment(&validation_ble.host_reset_count);
  validation_ble.last_reset_reason = reason;
  validation_ble.valid_bits |= AP_SYNC_VALIDATION_VALID_RESET_REASON;
  portEXIT_CRITICAL(&validation_mux);
}
static void validation_host_sample(void) {
  /* Only existing NimBLE host callbacks call this. Do not move into the getter:
   * ble_gap_adv_active reads host state, and the NPL event queue can block. */
  uint32_t active_now = ble_gap_adv_active() ? 1u : 0u;
  uint32_t connected_now = connection != NO_CONN ? 1u : 0u;
  uint32_t sampled_ms = (uint32_t)now_ms();
  portENTER_CRITICAL(&validation_mux);
  validation_ble.adv_active = active_now;
  validation_ble.current_connected = connected_now;
  validation_ble.sample_monotonic_ms = sampled_ms;
  validation_ble.valid_bits |= AP_SYNC_VALIDATION_VALID_HOST_SAMPLE;
  portEXIT_CRITICAL(&validation_mux);
}
void ap_sync_validation_snapshot(ap_sync_validation_t *out) {
  if (!out) return;
  portENTER_CRITICAL(&validation_mux);
  *out = validation_ble;
  portEXIT_CRITICAL(&validation_mux);
}
#define SYNC_VALIDATION_STAGE(stage) validation_stage(stage)
#define SYNC_VALIDATION_RESULT(stage, bit, expression) validation_result(stage, bit, expression)
#define SYNC_VALIDATION_RESET(reason) validation_reset(reason)
#define SYNC_VALIDATION_SAMPLE() validation_host_sample()
#else
#define SYNC_VALIDATION_STAGE(stage) ((void)0)
#define SYNC_VALIDATION_RESULT(stage, bit, expression) (expression)
#define SYNC_VALIDATION_RESET(reason) ((void)0)
#define SYNC_VALIDATION_SAMPLE() ((void)0)
#endif
/* AP_SYNC_VALIDATION_DIAGNOSTICS_END */
static void lock(void){xSemaphoreTake(mutex,portMAX_DELAY);}
static void unlock(void){xSemaphoreGive(mutex);}
static void random_hex(char *out,size_t n){static const char h[]="0123456789abcdef";for(size_t i=0;i<n;i++){uint8_t b=(uint8_t)esp_random();out[2*i]=h[b>>4];out[2*i+1]=h[b&15];}out[2*n]=0;}
static bool current(const command_t *c){lock();bool yes=connection==c->conn&&connection!=NO_CONN&&link_epoch==c->epoch;unlock();return yes;}
static void reply(const command_t *c,const char *text){
  lock();bool yes=connection==c->conn&&connection!=NO_CONN&&link_epoch==c->epoch;
  if(yes)snprintf(response,sizeof(response),"%s",text);
  unlock();
  if(yes){struct os_mbuf *m=ble_hs_mbuf_from_flat("!",1);if(m)ble_gatts_notify_custom(c->conn,status_handle,m);}
}
static void failure(const command_t *c,const char *code){char out[192];snprintf(out,sizeof(out),"{\"v\":2,\"state\":\"%s\",\"request_id\":\"%s\",\"error\":\"%s\"}",!strcmp(code,"busy")?"busy":"error",c->request_id,code);reply(c,out);}
static void restart_after_reply(const command_t *c, const char *out) {
  reply(c,out);
  /* The accepted command owns the restart even if its reply is lost.
   * Let the original BLE link close before resetting the controller. */
  const uint64_t deadline = now_ms() + 5000;
  while (current(c) && now_ms() < deadline) vTaskDelay(pdMS_TO_TICKS(25));
  if (!current(c)) vTaskDelay(pdMS_TO_TICKS(250));
  config.firmware_restart(config.ctx);
}

static void recovery_ota_status(const command_t *c) {
  if (!config.recovery_ota_status) { failure(c, "unsupported_operation"); return; }
  if (active || ending || wifi_initialized || tcp_started || app_acquired || cleanup_failed) {
    failure(c, "busy"); return;
  }
  ap_sync_recovery_ota_status_t status = {0};
  const char *error = config.recovery_ota_status(&status, config.ctx);
  if (error) { failure(c, error); return; }
  static const char *const phases[] = {"empty", "pending", "applied"};
  if ((unsigned)status.phase >= sizeof(phases) / sizeof(phases[0])) { failure(c, "storage_failure"); return; }
  char image[144] = "null";
  if (status.phase != AP_SYNC_RECOVERY_EMPTY) {
    char digest[65];
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(status.sha256); ++i) {
      digest[2*i] = digits[status.sha256[i] >> 4];
      digest[2*i+1] = digits[status.sha256[i] & 15];
    }
    digest[64] = 0;
    int n = snprintf(image, sizeof(image), "{\"revision\":%" PRIu32 ",\"image_bytes\":%" PRIu32 ",\"image_sha256\":\"%s\"}",
                     status.revision, status.image_bytes, digest);
    if (n < 0 || (size_t)n >= sizeof(image)) { failure(c, "storage_failure"); return; }
  }
  char out[512];
  int n = snprintf(out, sizeof(out),
      "{\"v\":2,\"state\":\"recovery_ota_status\",\"request_id\":\"%s\",\"device_id\":\"%s\","
      "\"capability\":\"recovery_stage_v1\",\"layout_sha256\":\"7150140a874e1192bc34411a7bd7543847f66ec5ad3bc7e3251f3e2eaeeb6ca9\","
      "\"usb_ready\":%s,\"phase\":\"%s\",\"image\":%s}",
      c->request_id, device_id, status.usb_ready ? "true" : "false", phases[status.phase], image);
  if (n < 0 || (size_t)n >= sizeof(out)) failure(c, "storage_failure");
  else reply(c, out);
}

static void recovery_ota_reboot(const command_t *c) {
  if (!config.recovery_ota_reboot || !config.firmware_restart) { failure(c, "unsupported_operation"); return; }
  if (strcmp(c->stop_card, device_id)) { failure(c, "invalid_request"); return; }
  if (active || ending || wifi_initialized || tcp_started || app_acquired || cleanup_failed) {
    failure(c, "busy"); return;
  }
  ap_ru_image_identity_t expected = {.revision = c->ota_revision, .image_bytes = c->ota_image_bytes};
  for (size_t i = 0; i < sizeof(expected.sha256); ++i)
    expected.sha256[i] = (uint8_t)((ap_contract_nibble(c->payload[2*i]) << 4) | ap_contract_nibble(c->payload[2*i+1]));
  char out[512];
  int n = snprintf(out, sizeof(out),
      "{\"v\":2,\"state\":\"recovery_ota_restarting\",\"request_id\":\"%s\",\"device_id\":\"%s\","
      "\"revision\":%" PRIu32 ",\"image_bytes\":%" PRIu32 ",\"image_sha256\":\"%s\"}",
      c->request_id, device_id, expected.revision, expected.image_bytes, c->payload);
  if (n < 0 || (size_t)n >= sizeof(out)) { failure(c, "storage_failure"); return; }
  const char *error = config.recovery_ota_reboot(&expected, config.ctx);
  if (error) { failure(c, error); return; }
  restart_after_reply(c, out);
}
static void phase(const char *value){if(config.status_changed)config.status_changed(value,config.ctx);}
static void ready(const command_t *c){char out[512];if(ap_contract_ready_json(out,sizeof(out),c->request_id,session_id,device_id))reply(c,out);else failure(c,"storage_failure");}
static void auth_reply(const command_t *c, const ap_auth_result_t *r) {
  char out[512];
  int n;
  if (r->state == AP_AUTH_APPROVED)
    n=snprintf(out,sizeof(out),"{\"v\":2,\"state\":\"approved\",\"request_id\":\"%s\",\"target_request_id\":\"%s\",\"challenge_id\":\"%s\",\"proof\":\"%s\"}",c->request_id,r->target_request_id,r->challenge_id,r->proof);
  else n=snprintf(out,sizeof(out),"{\"v\":2,\"state\":\"%s\",\"request_id\":\"%s\",\"target_request_id\":\"%s\",\"challenge_id\":\"%s\"}",ap_auth_state_name(r->state),c->request_id,r->target_request_id,r->challenge_id);
  if(n<0||(size_t)n>=sizeof(out))failure(c,"auth_rejected");else reply(c,out);
}
static int readonly_store_write(int type,const union ble_store_value *v){(void)type;(void)v;return BLE_HS_ENOTSUP;}
static int readonly_store_delete(int type,const union ble_store_key *v){(void)type;(void)v;return BLE_HS_ENOTSUP;}
static int readonly_store_status(struct ble_store_status_event *e,void *ctx){(void)e;(void)ctx;return BLE_HS_ENOTSUP;}
static bool stop_session(void){
  lock();active=false;ending=true;unlock();
  bool completed=tcp_started&&ap_sync_tcp_end_sent();
  esp_err_t tcp=ap_sync_tcp_stop();if(tcp==ESP_OK)tcp_started=false;
  if(tcp==ESP_OK&&wifi_initialized){
    esp_err_t stopped=esp_wifi_stop();
    if((stopped==ESP_OK||stopped==ESP_ERR_WIFI_NOT_STARTED)&&esp_wifi_deinit()==ESP_OK)wifi_initialized=false;
  }
  bool clean=tcp==ESP_OK&&!tcp_started&&!wifi_initialized;
  if(clean)sys_thread_sem_deinit();
  lock();cleanup_failed=!clean;if(clean)ending=false;unlock();
  if(clean&&app_acquired){app_acquired=false;config.release(completed,config.ctx);}
  phase(clean?"idle":"error");return clean;
}
static esp_err_t start_network(void){
  if(!sys_thread_sem_get())return ESP_ERR_NO_MEM;
  wifi_init_config_t init=WIFI_INIT_CONFIG_DEFAULT();esp_err_t e=esp_wifi_init(&init);if(e!=ESP_OK)return e;wifi_initialized=true;
  if((e=esp_wifi_set_storage(WIFI_STORAGE_RAM))!=ESP_OK)return e;
  wifi_config_t wifi={0};size_t n=strlen(ssid);memcpy(wifi.ap.ssid,ssid,n);wifi.ap.ssid_len=n;
  wifi.ap.channel=1;wifi.ap.max_connection=1;wifi.ap.authmode=WIFI_AUTH_OPEN;
  if((e=esp_wifi_set_mode(WIFI_MODE_AP))!=ESP_OK||(e=esp_wifi_set_config(WIFI_IF_AP,&wifi))!=ESP_OK||(e=esp_wifi_start())!=ESP_OK)return e;
  e=ap_sync_tcp_start(session_id,device_id,&config);if(e==ESP_OK)tcp_started=true;return e;
}
static void worker_command(const command_t *c){
  if(!current(c))return;
  char out[512];
  if(c->kind==CMD_START){
    if(cleanup_failed||ending){failure(c,"cleanup_unconfirmed");return;}
    if(active){if(session_epoch==c->epoch&&!strcmp(c->request_id,start_request))ready(c);else failure(c,"busy");return;}
    if(start_consumed&&session_epoch==c->epoch&&!strcmp(c->request_id,start_request)){failure(c,"operation_not_found");return;}
    if(!config.acquire(config.ctx)){failure(c,"busy");return;}
    if(!current(c)){config.release(false,config.ctx);return;}app_acquired=true;
    memcpy(start_request,c->request_id,33);session_epoch=c->epoch;start_consumed=true;random_hex(session_id,16);snprintf(ssid,sizeof(ssid),"Passport-%s",device_id+6);
    snprintf(out,sizeof(out),"{\"v\":2,\"state\":\"starting\",\"request_id\":\"%s\"}",c->request_id);reply(c,out);phase("starting");
    esp_err_t e=start_network();if(e!=ESP_OK){bool clean=stop_session();failure(c,clean?"network_start_failed":"cleanup_unconfirmed");return;}
    /* Network initialization can yield while BLE disconnects or local cancel
     * marks ending. Publish the ready state and reserve active atomically with
     * the final epoch/cancel check; before this point disconnect invalidates
     * START, after publication ordinary BLE departure hands over to TCP. */
    size_t ready_bytes=ap_contract_ready_json(out,sizeof(out),c->request_id,session_id,device_id);
    lock();
    bool publish=ready_bytes&&connection!=NO_CONN&&connection==c->conn&&link_epoch==c->epoch&&!ending;
    if(publish){active=true;started_ms=now_ms();memcpy(response,out,ready_bytes+1);}
    unlock();
    if(!publish){(void)stop_session();return;}
    if(current(c)){struct os_mbuf *m=ble_hs_mbuf_from_flat("!",1);if(m)ble_gatts_notify_custom(c->conn,status_handle,m);}
    phase("ready");
  }else if(c->kind==CMD_CANCEL){
    if(c->epoch!=session_epoch||strcmp(c->target,start_request)){failure(c,"operation_not_found");return;}
    if(!stop_session()){failure(c,"cleanup_unconfirmed");return;}
    snprintf(out,sizeof(out),"{\"v\":2,\"state\":\"cancelled\",\"request_id\":\"%s\",\"target_request_id\":\"%s\"}",c->request_id,c->target);reply(c,out);
  }else if(c->kind==CMD_SYNC_STOP){
    /* Reconnect is intentional: bind the stop to the exact ready session,
     * never just a suffix or the new BLE connection epoch. Worker serializes
     * START/STOP, so a delayed old token cannot stop a later session. */
    if(!start_consumed||strcmp(c->stop_card,device_id)||strcmp(c->stop_session,session_id)||strcmp(c->target,start_request)){
      failure(c,"operation_not_found");return;
    }
    if((active||ending||wifi_initialized||tcp_started||app_acquired||cleanup_failed)&&!stop_session()){
      failure(c,"cleanup_unconfirmed");return;
    }
    snprintf(out,sizeof(out),"{\"v\":2,\"state\":\"sync_stopped\",\"request_id\":\"%s\",\"device_id\":\"%s\",\"session_id\":\"%s\",\"target_request_id\":\"%s\",\"network_closed\":true}",c->request_id,device_id,session_id,c->target);reply(c,out);
  }else if(c->kind==CMD_INFO){
    ap_sync_info_t info={0};if(!config.info||config.info(&info,config.ctx)!=ESP_OK){failure(c,"busy");return;}
    char version[33];if(!ap_firmware_version(version)){failure(c,"storage_failure");return;}
    const char *credential=info.credential_state==AP_SYNC_CREDENTIAL_READY?"ready":info.credential_state==AP_SYNC_CREDENTIAL_INVALID?"invalid":"uninitialized";
    ap_contract_device_info_t device={.device_id=device_id,.firmware_version=version,
      .credential_state=credential,.fontset_id=config.honor_set?info.fontset_id:NULL,
      .clock_known=info.clock_known,.honor_revision=info.honor_revision,.capabilities=AP_CAP_REQUIRED|AP_CAP_SYNC_STOP_V1,
      .has_firmware_update=config.firmware_status!=NULL};
    if(config.cloud_begin&&config.cloud_status)device.capabilities|=AP_CAP_CLOUD_AUTH_V1;
    if(config.honor_set)device.capabilities|=AP_CAP_HONOR_V2;
    if(config.cleanup_enabled)device.capabilities|=AP_CAP_CLEAN_CORRUPT_V2;
    if(config.firmware_status)device.capabilities|=AP_CAP_FIRMWARE_UPDATE_V1;
    if(config.firmware_enter_recovery&&config.firmware_restart)device.capabilities|=AP_CAP_FIRMWARE_HANDOFF_V1;
    if(ap_contract_info_json(out,sizeof(out),c->request_id,&device))reply(c,out);else failure(c,"storage_failure");
  }else if(c->kind==CMD_SYNC_INVENTORY){
    if(!config.inventory){failure(c,"unsupported_operation");return;}
    if(active||ending||wifi_initialized||app_acquired||cleanup_failed){failure(c,"busy");return;}
    uint32_t records=0,corrupt=0;
    esp_err_t e=config.inventory(&records,&corrupt,config.ctx);
    if(e!=ESP_OK){failure(c,e==ESP_FAIL?"storage_failure":"busy");return;}
    if(ap_contract_sync_inventory_json(out,sizeof(out),c->request_id,device_id,records,corrupt))reply(c,out);
    else failure(c,"storage_failure");
  }else if(c->kind==CMD_FIRMWARE_STATUS){
    if(!config.firmware_status){failure(c,"unsupported_operation");return;}
    ap_sync_firmware_status_t status={0};
    esp_err_t e=config.firmware_status(&status,config.ctx);
    if(e!=ESP_OK){failure(c,e==ESP_FAIL?"storage_failure":"busy");return;}
    ap_firmware_identity_t identity;
    if(!ap_firmware_identity_read(&identity)){failure(c,"storage_failure");return;}
    ap_contract_firmware_status_t value={.device_id=device_id,
      .firmware_version=identity.firmware_version,.project_name=identity.project_name,
      .app_elf_sha256=identity.app_elf_sha256,.storage_ready=status.storage_ready,
      .unsynced_records=status.unsynced_records,.busy=status.busy,
      .battery_valid=status.battery_valid,.battery_percent=status.battery_percent,
      .battery_age_ms=status.battery_age_ms};
    if(ap_contract_firmware_status_json(out,sizeof(out),c->request_id,&value))reply(c,out);else failure(c,"storage_failure");
  }else if(c->kind==CMD_FIRMWARE_ENTER){
    if(!config.firmware_enter_recovery||!config.firmware_restart){failure(c,"unsupported_operation");return;}
    if(strcmp(c->payload,device_id)||c->staged_handoff!=config.staged_firmware_handoff){failure(c,"invalid_request");return;}
    if(active||ending||wifi_initialized||app_acquired||cleanup_failed){failure(c,"busy");return;}
    int committed=config.firmware_enter_recovery(config.ctx);
    if(committed<=0){failure(c,committed==0?"busy":"storage_failure");return;}
    snprintf(out,sizeof(out),"{\"v\":2,\"state\":\"firmware_restarting\",\"request_id\":\"%s\",\"device_id\":\"%s\",\"operation_id\":\"%s\"}",c->request_id,device_id,c->target);
    restart_after_reply(c, out);
  }else if(c->kind==CMD_RECOVERY_OTA_STATUS){
    recovery_ota_status(c);
  }else if(c->kind==CMD_RECOVERY_OTA_REBOOT){
    recovery_ota_reboot(c);
  }else if(c->kind==CMD_TIME){
    ap_sync_time_result_t t={0};
    if(time_cache_epoch!=c->epoch){memset(&time_cache,0,sizeof(time_cache));time_cache_epoch=c->epoch;}
    esp_err_t e=ap_sync_time_apply(&time_cache,&config,c->request_id,c->utc_ms,c->timezone,&t);
    if(e!=ESP_OK){failure(c,e==ESP_ERR_INVALID_ARG?"request_conflict":"busy");return;}
    ap_contract_anchor_t anchor={.anchor_seq=t.anchor_seq,.anchor_monotonic_ms=t.anchor_monotonic_ms,.anchor_utc_ms=(uint64_t)t.anchor_utc_ms,.tz_offset_min=t.tz_offset_min};memcpy(anchor.boot_id,t.boot_id,17);
    if(ap_contract_time_json(out,sizeof(out),c->request_id,&anchor,true))reply(c,out);else failure(c,"storage_failure");
  }else if(c->kind==CMD_HONOR){
    if(!config.honor_set){failure(c,"unsupported_operation");return;}
    if(active||ending||wifi_initialized||app_acquired){failure(c,"busy");return;}
    uint64_t honor_started=now_ms();
    ESP_LOGW(TAG,"honor begin stack_free=%u",(unsigned)uxTaskGetStackHighWaterMark(NULL));
    uint64_t revision=0;const char *error=config.honor_set(c->epoch,c->payload,c->server_tag,&revision,config.ctx);
    ESP_LOGW(TAG,"honor finish ok=%d duration_ms=%llu stack_free=%u",error==NULL,
      (unsigned long long)(now_ms()-honor_started),(unsigned)uxTaskGetStackHighWaterMark(NULL));
    if(error){failure(c,error);return;}
    if(ap_contract_honor_json(out,sizeof(out),c->request_id,revision))reply(c,out);else failure(c,"storage_failure");
  }else if(c->kind==CMD_AUTH_BEGIN||c->kind==CMD_AUTH_STATUS||c->kind==CMD_AUTH_CANCEL){
    if(!config.cloud_begin||!config.cloud_status){failure(c,"unsupported_operation");return;}
    if(c->kind==CMD_AUTH_BEGIN&&(active||ending||wifi_initialized||app_acquired)){failure(c,"busy");return;}
    ap_auth_result_t result={0};
    ap_auth_error_t error=c->kind==CMD_AUTH_BEGIN
      ?config.cloud_begin(c->epoch,c->request_id,c->payload,c->server_tag,&result,config.ctx)
      :config.cloud_status(c->epoch,c->target,c->kind==CMD_AUTH_CANCEL,&result,config.ctx);
    if(error!=AP_AUTH_OK)failure(c,ap_auth_error_code(error));else auth_reply(c,&result);
  }else failure(c,"unsupported_operation");
}
static void worker(void *arg){
  (void)arg;ap_sync_bootstrap_worker_wait();command_t command;
  for(;;){bool polling=tcp_started;if(xQueueReceive(commands,&command,polling?0:pdMS_TO_TICKS(50))==pdTRUE)worker_command(&command);
    lock();bool cancel=ending;unlock();
    if((tcp_started&&ap_sync_tcp_poll())||cancel){(void)stop_session();}
    else if(active){uint64_t now=now_ms(),activity=ap_sync_tcp_last_activity_ms();if(now-started_ms>=SESSION_MAX_MS||(now>=activity&&now-activity>=SESSION_IDLE_MS))(void)stop_session();}
    if(polling)vTaskDelay(1);
  }
}
static int read_status(uint16_t conn, struct ble_gatt_access_ctxt *ctxt) {
  lock();
  if (connection != conn) { unlock(); return BLE_ATT_ERR_UNLIKELY; }
  if (ctxt->offset == 0) {
    status_snapshot_bytes = (uint16_t)strlen(response);
    memcpy(status_snapshot, response, status_snapshot_bytes);
  }
  unlock();
  if (ctxt->offset > status_snapshot_bytes) return BLE_ATT_ERR_INVALID_OFFSET;

  /* NimBLE applies the offset itself. Supply the same full value for every
   * fragment, even when the worker publishes a new reply between ATT reads. */
  return os_mbuf_append(ctxt->om, status_snapshot, status_snapshot_bytes)
      ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
}

static int access_characteristic(uint16_t conn,uint16_t attr,struct ble_gatt_access_ctxt *ctxt,void *arg){
  if (ctxt->op==BLE_GATT_ACCESS_OP_READ_CHR&&ble_uuid_cmp(ctxt->chr->uuid,&status_uuid.u)==0)
    return read_status(conn,ctxt);
  (void)attr;(void)arg;lock();bool linked=connection==conn;uint32_t epoch=link_epoch;unlock();if(!linked)return BLE_ATT_ERR_UNLIKELY;
  if(ctxt->op!=BLE_GATT_ACCESS_OP_WRITE_CHR||ble_uuid_cmp(ctxt->chr->uuid,&control_uuid.u))return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
  uint16_t n=OS_MBUF_PKTLEN(ctxt->om);char part[512];if(n>sizeof(part)||ble_hs_mbuf_to_flat(ctxt->om,part,sizeof(part),NULL))return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
  int done=ap_sync_control_append(control_buffer,&control_used,part,n,now_ms(),&control_last);if(done<0)return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;if(!done)return 0;
  cJSON *j=ap_sync_json_parse(control_buffer,strlen(control_buffer));if(!j)return BLE_ATT_ERR_UNLIKELY;
  cJSON *id=cJSON_GetObjectItemCaseSensitive(j,"request_id"),*op=cJSON_GetObjectItemCaseSensitive(j,"op");
  if(!cJSON_IsString(id)||!ap_sync_request_id(id->valuestring)||!cJSON_IsString(op)){cJSON_Delete(j);return BLE_ATT_ERR_UNLIKELY;}
  command_t c={.conn=conn,.epoch=epoch};snprintf(c.request_id,sizeof(c.request_id),"%s",id->valuestring);double v=0;
  if(!ap_sync_number(j,"v",2,2,&v)){cJSON_Delete(j);failure(&c,"unsupported_version");return 0;}
  const char *const simple[]={"v","op","request_id"},*const timekeys[]={"v","op","request_id","utc_ms","tz_offset_min"},*const cancelkeys[]={"v","op","request_id","target_request_id"};bool valid=true;
  if(!strcmp(op->valuestring,"firmware_enter_recovery")||!strcmp(op->valuestring,"firmware_enter_recovery_staged")){
    const char *const keys[]={"v","op","request_id","device_id","operation_id","image_sha256","image_bytes"};
    cJSON *card=cJSON_GetObjectItemCaseSensitive(j,"device_id"),*operation=cJSON_GetObjectItemCaseSensitive(j,"operation_id"),*sha=cJSON_GetObjectItemCaseSensitive(j,"image_sha256");double bytes=0;
    c.kind=CMD_FIRMWARE_ENTER;
    c.staged_handoff=!strcmp(op->valuestring,"firmware_enter_recovery_staged");
    const uint32_t capacity=c.staged_handoff?AP_LAYOUT_SPLIT_APP_BYTES:AP_LAYOUT_LEGACY_APP_BYTES;
    valid=ap_sync_keys(j,keys,7)&&cJSON_IsString(card)&&ap_contract_hex(card->valuestring,12)&&cJSON_IsString(operation)&&ap_contract_hex(operation->valuestring,32)&&cJSON_IsString(sha)&&ap_contract_hex(sha->valuestring,64)&&ap_sync_number(j,"image_bytes",25,capacity,&bytes);
    if(valid){memcpy(c.payload,card->valuestring,13);memcpy(c.target,operation->valuestring,33);}
  }
  else if(!strcmp(op->valuestring,"sync_stop")){
    const char *const keys[]={"v","op","request_id","device_id","session_id","target_request_id"};
    const char *card=ap_sync_hex_member(j,"device_id",12),*session=ap_sync_hex_member(j,"session_id",32);
    cJSON *target=cJSON_GetObjectItemCaseSensitive(j,"target_request_id");c.kind=CMD_SYNC_STOP;
    valid=ap_sync_keys(j,keys,6)&&card&&session&&cJSON_IsString(target)&&ap_sync_request_id(target->valuestring);
    if(valid){memcpy(c.stop_card,card,13);memcpy(c.stop_session,session,33);snprintf(c.target,sizeof(c.target),"%s",target->valuestring);}
  }
  else if(!strcmp(op->valuestring,"recovery_ota_status")){
    c.kind=CMD_RECOVERY_OTA_STATUS;valid=ap_sync_keys(j,simple,3);
  }
  else if(!strcmp(op->valuestring,"recovery_ota_reboot")){
    const char *const keys[]={"v","op","request_id","device_id","revision","image_bytes","image_sha256"};
    const char *card=ap_sync_hex_member(j,"device_id",12),*sha=ap_sync_hex_member(j,"image_sha256",64);
    double revision=0,bytes=0;
    c.kind=CMD_RECOVERY_OTA_REBOOT;
    valid=ap_sync_keys(j,keys,7)&&card&&sha&&ap_sync_number(j,"revision",1,UINT32_MAX,&revision)&&
      ap_sync_number(j,"image_bytes",256,AP_RU_MAX_IMAGE,&bytes);
    if(valid){
      memcpy(c.stop_card,card,13);memcpy(c.payload,sha,65);
      c.ota_revision=(uint32_t)revision;c.ota_image_bytes=(uint32_t)bytes;
    }
  }
  else if(!strcmp(op->valuestring,"time")){double utc=0,tz=0;c.kind=CMD_TIME;valid=ap_sync_keys(j,timekeys,5)&&ap_sync_number(j,"utc_ms",0,9007199254740991.0,&utc)&&ap_sync_number(j,"tz_offset_min",-840,840,&tz);c.utc_ms=(int64_t)utc;c.timezone=(int32_t)tz;}
  else if(!strcmp(op->valuestring,"cancel")||!strcmp(op->valuestring,"cloud_auth_status")||!strcmp(op->valuestring,"cloud_auth_cancel")){cJSON *target=cJSON_GetObjectItemCaseSensitive(j,"target_request_id");c.kind=!strcmp(op->valuestring,"cancel")?CMD_CANCEL:!strcmp(op->valuestring,"cloud_auth_status")?CMD_AUTH_STATUS:CMD_AUTH_CANCEL;valid=ap_sync_keys(j,cancelkeys,4)&&cJSON_IsString(target)&&ap_sync_request_id(target->valuestring);if(valid)snprintf(c.target,sizeof(c.target),"%s",target->valuestring);}
  else if(!strcmp(op->valuestring,"cloud_auth_begin")||!strcmp(op->valuestring,"honor_set")){
    c.kind=!strcmp(op->valuestring,"honor_set")?CMD_HONOR:CMD_AUTH_BEGIN;
    valid=ap_sync_signed_command(j,c.kind==CMD_HONOR,c.payload,c.server_tag);
  }
  else if(!strcmp(op->valuestring,"sync_inventory")){c.kind=CMD_SYNC_INVENTORY;valid=ap_sync_keys(j,simple,3);}
  else {c.kind=!strcmp(op->valuestring,"start")?CMD_START:!strcmp(op->valuestring,"info")?CMD_INFO:!strcmp(op->valuestring,"firmware_status")?CMD_FIRMWARE_STATUS:CMD_UNSUPPORTED;valid=ap_sync_keys(j,simple,3);}
  cJSON_Delete(j);if(!valid){failure(&c,"invalid_request");return 0;}if(xQueueSend(commands,&c,0)!=pdTRUE)failure(&c,"busy");return 0;
}
static const struct ble_gatt_svc_def services[] = {
    {.type = BLE_GATT_SVC_TYPE_PRIMARY,
     .uuid = &service_uuid.u,
     .characteristics =
         (struct ble_gatt_chr_def[]){
             {.uuid = &control_uuid.u,
              .access_cb = access_characteristic,
              .flags = BLE_GATT_CHR_F_WRITE},
             {.uuid = &status_uuid.u,
              .access_cb = access_characteristic,
              .val_handle = &status_handle,
              .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY},
             {0}}},
    {0}};
static int gap_event(struct ble_gap_event *, void *);
static int prepare_advertising_data(void) {
  struct ble_hs_adv_fields fields = {0};
  fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
  fields.uuids128 = (ble_uuid128_t *)&service_uuid;
  fields.num_uuids128 = 1;
  fields.uuids128_is_complete = 1;
  int result = ble_gap_adv_set_fields(&fields);
  if (result != 0)
    return result;
  struct ble_hs_adv_fields scan = {0};
  const char *name = ble_svc_gap_device_name();
  scan.name = (uint8_t *)name;
  scan.name_len = strlen(name);
  scan.name_is_complete = 1;
  return ble_gap_adv_rsp_set_fields(&scan);
}
static void advertise(void) {
  /* Fixed UUID/name payloads survive ordinary connections. The locked
   * controller allocates a replacement before freeing its previous payload on
   * each set-data command; avoid migrating this tiny persistent buffer into
   * the audio arena every time a peer disconnects. Reconfigure after reset. */
  if (!advertising_data_ready) {
    int result = SYNC_VALIDATION_RESULT(AP_SYNC_VALIDATION_ADV_DATA_DONE,
        AP_SYNC_VALIDATION_VALID_ADV_DATA, prepare_advertising_data());
    if (result != 0) {
      ESP_LOGW(TAG, "advertising_data err=%d", result);
      SYNC_VALIDATION_SAMPLE();
      return; /* Keep false so a subsequent advertising request can retry. */
    }
    advertising_data_ready = true;
  }
  struct ble_gap_adv_params p = {0};
  p.conn_mode = BLE_GAP_CONN_MODE_UND;
  p.disc_mode = BLE_GAP_DISC_MODE_GEN;
  p.itvl_min = 1600;
  p.itvl_max = 1920;
  (void)SYNC_VALIDATION_RESULT(AP_SYNC_VALIDATION_ADV_START_DONE,
      AP_SYNC_VALIDATION_VALID_ADV_START,
      ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &p, gap_event, NULL));
  SYNC_VALIDATION_SAMPLE();
}
static int gap_event(struct ble_gap_event *event, void *arg) {
  (void)arg;
  switch (event->type) {
  case BLE_GAP_EVENT_CONNECT:
    if (event->connect.status) {
      ESP_LOGW(TAG, "gap event=connect status=%d", event->connect.status);
      advertise(); return 0;
    }
    lock(); connection = event->connect.conn_handle; ++link_epoch; strcpy(response,"{}"); status_snapshot_bytes = 0;
    if(config.ble_epoch_changed) config.ble_epoch_changed(link_epoch,config.ctx);
    unlock();
    control_used = 0;
    SYNC_VALIDATION_STAGE(AP_SYNC_VALIDATION_CONNECTED);
    SYNC_VALIDATION_SAMPLE();
    ESP_LOGW(TAG, "gap event=connect status=0 protocol=2");
    break;
  case BLE_GAP_EVENT_DISCONNECT:
    lock();
    bool current = connection == event->disconnect.conn.conn_handle;
    if (current) { connection = NO_CONN; ++link_epoch; strcpy(response,"{}"); status_snapshot_bytes = 0;
      if(config.ble_epoch_changed)config.ble_epoch_changed(link_epoch,config.ctx); }
    unlock();
    if (current) control_used = 0;
    SYNC_VALIDATION_STAGE(AP_SYNC_VALIDATION_DISCONNECTED);
    /* The phone intentionally drops BLE after ready. TCP/Wi-Fi owns its own
     * timeout and END; ordinary BLE disconnect must not cancel that session. */
    advertise();
    break;
  case BLE_GAP_EVENT_ADV_COMPLETE:
    SYNC_VALIDATION_STAGE(AP_SYNC_VALIDATION_ADV_COMPLETE);
    advertise(); break;
  default: break; /* No passkey UI, security initiation or bonded admission. */
  }
  return 0;
}
static void host_synced(void) {
  SYNC_VALIDATION_STAGE(AP_SYNC_VALIDATION_HOST_SYNCED);
  /* STATIC_TO_DYNAMIC host startup reinstalls the default store callbacks.
   * Install read-only peer state after that startup and before advertising.
   * SM_LVL=1 rejects new pairing; old LTK reads remain available. */
  ble_hs_cfg.store_write_cb = readonly_store_write;
  ble_hs_cfg.store_delete_cb = readonly_store_delete;
  ble_hs_cfg.store_status_cb = readonly_store_status;
  advertising_data_ready = false;
  if (SYNC_VALIDATION_RESULT(AP_SYNC_VALIDATION_ENSURE_ADDR_DONE,
          AP_SYNC_VALIDATION_VALID_ENSURE_ADDR, ble_hs_util_ensure_addr(0)) == 0 &&
      SYNC_VALIDATION_RESULT(AP_SYNC_VALIDATION_INFER_ADDR_DONE,
          AP_SYNC_VALIDATION_VALID_INFER_ADDR, ble_hs_id_infer_auto(0, &own_addr_type)) == 0)
    advertise();
  else SYNC_VALIDATION_SAMPLE();
}
static void host_reset(int reason) {
  (void)reason;
  advertising_data_ready = false;
  lock(); connection = NO_CONN; ++link_epoch; strcpy(response,"{}"); status_snapshot_bytes = 0;
  if(config.ble_epoch_changed) config.ble_epoch_changed(link_epoch,config.ctx);
    unlock();
  control_used = 0;
  SYNC_VALIDATION_RESET(reason);
  SYNC_VALIDATION_SAMPLE();
}
static void host_task(void *arg) {
  (void)arg;
  nimble_port_run();
  nimble_port_freertos_deinit();
}
/* Create the original persistent worker before UI/audio fragment the heap.
 * Its entry waits for successful product initialization before doing work. */
esp_err_t ap_sync_prepare_worker(void) {
  if (worker_handle) return ESP_OK;
  return xTaskCreate(worker, "ap_sync", SYNC_WORKER_STACK_BYTES, NULL, 5, &worker_handle) == pdPASS
      ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t ap_sync_init(const ap_sync_config_t *cfg){
  SYNC_VALIDATION_STAGE(AP_SYNC_VALIDATION_INIT_ENTERED);
  if(!cfg||!cfg->acquire||!cfg->release||!cfg->set_time||!cfg->info||mutex)return ESP_ERR_INVALID_ARG;
  if(!ap_sync_bootstrap_ready())return ESP_ERR_INVALID_STATE;
  config=*cfg;bool nimble=false;esp_err_t e=ESP_ERR_NO_MEM;
  mutex=xSemaphoreCreateMutex();commands=xQueueCreate(8,sizeof(command_t));if(!mutex||!commands)goto failed;
  uint8_t mac[6];if((e=esp_read_mac(mac,ESP_MAC_WIFI_STA))!=ESP_OK)goto failed;
  snprintf(device_id,sizeof(device_id),"%02x%02x%02x%02x%02x%02x",mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
  ap_netif=esp_netif_create_default_wifi_ap();if(!ap_netif)goto failed;
  if((e=nimble_port_init())!=ESP_OK)goto failed;
  nimble=true;
  if (ble_att_set_preferred_mtu(SYNC_ATT_MTU) != 0) { e=ESP_FAIL; goto failed; }
  ble_hs_cfg.sync_cb=host_synced;ble_hs_cfg.reset_cb=host_reset;ble_hs_cfg.sm_sec_lvl=1;
  ble_hs_cfg.sm_io_cap=BLE_HS_IO_NO_INPUT_OUTPUT;ble_hs_cfg.sm_bonding=0;ble_hs_cfg.sm_mitm=0;ble_hs_cfg.sm_sc=1;ble_hs_cfg.sm_our_key_dist=0;ble_hs_cfg.sm_their_key_dist=0;
  ble_svc_gap_init();ble_svc_gatt_init();char name[32];snprintf(name,sizeof(name),"AI Passport %s",device_id+6);
  if(ble_svc_gap_device_name_set(name)||ble_gatts_count_cfg(services)||ble_gatts_add_svcs(services)){e=ESP_FAIL;goto failed;}
  ble_store_config_init();ble_hs_cfg.store_write_cb=readonly_store_write;ble_hs_cfg.store_delete_cb=readonly_store_delete;ble_hs_cfg.store_status_cb=readonly_store_status;
  if((e=ap_sync_bootstrap_worker_release())!=ESP_OK)goto failed;
  SYNC_VALIDATION_STAGE(AP_SYNC_VALIDATION_HOST_LAUNCH_REQUESTED);
  nimble_port_freertos_init(host_task);return ESP_OK;
failed:
  if(nimble)nimble_port_deinit();
  if(ap_netif){esp_netif_destroy_default_wifi(ap_netif);ap_netif=NULL;}
  if(commands){vQueueDelete(commands);commands=NULL;}if(mutex){vSemaphoreDelete(mutex);mutex=NULL;}return e;
}
void ap_sync_cancel(void){if(mutex){lock();ending=true;unlock();}}
bool ap_sync_is_active(void){if(!mutex)return false;lock();bool result=active||ending||cleanup_failed;unlock();return result;}
