#include "wifi_install.h"
#include "../../contracts/flash_layout.h"
#if AP_LAYOUT_HAS_STAGE
#include "ap_recovery_update_esp.h"
#endif
#define INSTALL_TABLE_SIZE AP_LAYOUT_TABLE_BYTES
#define INSTALL_JOURNAL 0x6b8000u
#define INSTALL_BACKUP 0x6b9000u
#include "mbedtls/md5.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "recovery_clock.h"
#include "local_upload.h"
#include "esp_mac.h"
#include <sys/time.h>

#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_flash.h"
#include "esp_http_client.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_defaults.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "upload_flash_context.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <stdbool.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define NETCFG_PARTITION "netcfg"
#define APP_OFFSET AP_LAYOUT_APP_OFFSET
#define APP_PARTITION_SIZE AP_LAYOUT_APP_BYTES
#define MAX_PUBLIC_APP_SIZE APP_PARTITION_SIZE
#define GOT_IP_BIT BIT0

static const char *TAG = "wifi_install";
_Static_assert(sizeof(time_t)>=8,"Recovery needs 64-bit time_t");

typedef enum { WORK_SCAN, WORK_CONNECT, WORK_DOWNLOAD, WORK_UPLOAD } work_kind_t;
typedef struct {
    work_kind_t kind;
    char ssid[33];
    char password[65];
    char url[INSTALL_URL_MAX + 1];
    uint8_t sha256[32];
    uint32_t total_size;
    uint32_t app_offset;
    local_upload_request_t upload;
} work_t;

static QueueHandle_t s_work_queue;
static EventGroupHandle_t s_wifi_events;
static install_event_cb_t s_callback;
static bool s_wifi_ready;
static bool s_install_busy;
static atomic_bool s_upload_owned,s_upload_stop,s_upload_failed;
static uint32_t s_upload_nonce;
static local_upload_result_t s_upload_result;
static bool s_upload_has_result;
static bool s_local_only,s_upload_has_status,s_upload_ready;
static uint8_t s_upload_status[AP_UPLOAD_REPLY_BYTES];
static SemaphoreHandle_t s_install_guard;
static ap_recovery_clock_t s_clock;
static bool s_has_credentials;
static char s_saved_ssid[33];
static char s_saved_password[65];
/* Initialization runs once before BLE starts. Retain the clock/diagnostic
 * guard after failure; replacing it or retrying over live SDK state is unsafe. */
static bool s_init_attempted;
static atomic_bool s_init_failed;
typedef struct {
    bool netcfg;
    bool event_loop;
    bool wifi;
    esp_netif_t *station;
} init_ownership_t;

static void emit(install_event_t event, uint32_t value, const char *text, int8_t rssi)
{
    if (s_callback) s_callback(event, value, text, rssi);
}

static ap_recovery_diagnostic_t s_detail;

void wifi_install_diagnostic_info(ap_recovery_diagnostic_t *value)
{
    if (s_install_guard) xSemaphoreTake(s_install_guard,portMAX_DELAY);
    *value=s_detail;
    if (s_install_guard) xSemaphoreGive(s_install_guard);
}

static void diagnostic_stage(ap_recovery_stage_t stage)
{
    if (s_install_guard) xSemaphoreTake(s_install_guard,portMAX_DELAY);
    s_detail.stage=stage;
    s_detail.native_error=ESP_OK;
    if (stage==AP_REC_STAGE_CLOCK || stage==AP_REC_STAGE_TLS ||
        stage==AP_REC_STAGE_NETWORK_INIT || stage==AP_REC_STAGE_WIFI || stage==AP_REC_STAGE_SCAN)
        s_detail.http_status=0;
    if (s_install_guard) xSemaphoreGive(s_install_guard);
    emit(INSTALL_EVENT_DETAIL,0,NULL,0);
}

static void diagnostic_failure(esp_err_t error)
{
    if (s_install_guard) xSemaphoreTake(s_install_guard,portMAX_DELAY);
    s_detail.native_error=error;
    if (s_install_guard) xSemaphoreGive(s_install_guard);
    emit(INSTALL_EVENT_DETAIL,0,NULL,0);
}

void wifi_install_initialization_failed(esp_err_t error)
{
    diagnostic_failure(error);
}

static void diagnostic_http(int status)
{
    if (s_install_guard) xSemaphoreTake(s_install_guard,portMAX_DELAY);
    s_detail.http_status=status>=100 && status<=599?(uint16_t)status:0;
    if (s_install_guard) xSemaphoreGive(s_install_guard);
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)data;
    if (s_init_failed) return;
    if(s_upload_owned) { if(base==IP_EVENT || (base==WIFI_EVENT && id==WIFI_EVENT_STA_DISCONNECTED))xEventGroupClearBits(s_wifi_events,GOT_IP_BIT);return; }
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_wifi_events, GOT_IP_BIT);
        emit(INSTALL_EVENT_WIFI_CONNECTED, 0, NULL, 0);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, GOT_IP_BIT);
    }
}

static esp_err_t connect_wifi(const char *ssid, const char *password)
{
    if(s_upload_owned)return ESP_ERR_INVALID_STATE;
    if (!ssid || !*ssid || strlen(ssid) > 32 || !password || strlen(password) > 64) {
        return ESP_ERR_INVALID_ARG;
    }
    wifi_config_t config = { 0 };
    memcpy(config.sta.ssid, ssid, strlen(ssid));
    memcpy(config.sta.password, password, strlen(password));
    config.sta.threshold.authmode = WIFI_AUTH_OPEN;
    xEventGroupClearBits(s_wifi_events, GOT_IP_BIT);
    esp_wifi_disconnect();
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    if (err == ESP_OK) err = esp_wifi_connect();
    if (err != ESP_OK) return err;
    /* A queued local upload owns the radio immediately. Do not make it wait
     * behind the legacy STA path's full 20-second association deadline. */
    for(unsigned attempt=0;attempt<100;attempt++) {
        EventBits_t bits=xEventGroupWaitBits(s_wifi_events,GOT_IP_BIT,pdFALSE,
                                            pdTRUE,pdMS_TO_TICKS(200));
        if(s_upload_owned)return ESP_ERR_INVALID_STATE;
        if(bits & GOT_IP_BIT)return ESP_OK;
    }
    return ESP_ERR_TIMEOUT;
}

static void save_credentials(const char *ssid, const char *password)
{
    nvs_handle_t handle;
    if (nvs_open_from_partition(NETCFG_PARTITION, "wifi", NVS_READWRITE, &handle) != ESP_OK) return;
    if (nvs_set_str(handle, "ssid", ssid) == ESP_OK &&
        nvs_set_str(handle, "password", password) == ESP_OK) {
        nvs_commit(handle);
    }
    nvs_close(handle);
}

static void load_credentials(void)
{
    nvs_handle_t handle;
    if (nvs_open_from_partition(NETCFG_PARTITION, "wifi", NVS_READONLY, &handle) != ESP_OK) return;
    size_t ssid_len = sizeof(s_saved_ssid), password_len = sizeof(s_saved_password);
    if (nvs_get_str(handle, "ssid", s_saved_ssid, &ssid_len) == ESP_OK &&
        nvs_get_str(handle, "password", s_saved_password, &password_len) == ESP_OK &&
        s_saved_ssid[0]) s_has_credentials = true;
    nvs_close(handle);
}

static void scan_networks(void)
{
    diagnostic_stage(AP_REC_STAGE_SCAN);
    esp_err_t err=esp_wifi_scan_start(NULL,true);
    if (err!=ESP_OK) {
        diagnostic_failure(err);
        emit(INSTALL_EVENT_WIFI_FAILED, 0, "SCAN", 0);
        return;
    }
    uint16_t count = 0;
    err=esp_wifi_scan_get_ap_num(&count);
    if (err!=ESP_OK) { diagnostic_failure(err); emit(INSTALL_EVENT_WIFI_FAILED,err,"SCAN",0); return; }
    if (count > 16) count = 16;
    wifi_ap_record_t records[16] = { 0 };
    err=esp_wifi_scan_get_ap_records(&count,records);
    if (err!=ESP_OK) {
        diagnostic_failure(err);
        emit(INSTALL_EVENT_WIFI_FAILED, 0, "SCAN", 0);
        return;
    }
    for (uint16_t i = 0; i < count; ++i) {
        records[i].ssid[sizeof(records[i].ssid) - 1] = 0;
        if (records[i].ssid[0]) emit(INSTALL_EVENT_AP, records[i].authmode,
                                   (const char *)records[i].ssid, records[i].rssi);
    }
    emit(INSTALL_EVENT_AP, 0xffffffffu, "", 0); // end of list
}

static bool table_valid(const uint8_t *table)
{
    static const uint8_t expected[32]=AP_LAYOUT_TABLE_SHA_BYTES;
    uint8_t full[32];
    if (mbedtls_sha256(table,INSTALL_TABLE_SIZE,full,0)!=0) return false;
    if (memcmp(full,expected,32)) return false;
    for (unsigned at=0; at<INSTALL_TABLE_SIZE; at+=32) {
        if (table[at]==0xeb && table[at+1]==0xeb) {
            uint8_t digest[16];
            if (mbedtls_md5(table,at,digest)!=0) return false;
            return !memcmp(table+at+16,digest,16);
        }
        if (table[at]!=0xaa || table[at+1]!=0x50) return false;
    }
    return false;
}

bool wifi_install_layout_ok(void)
{
    uint8_t *table=malloc(INSTALL_TABLE_SIZE);
    if (!table) return false;
    bool ok=esp_flash_read(NULL,table,0x8000,INSTALL_TABLE_SIZE)==ESP_OK && table_valid(table);
    free(table);
    return ok;
}

/* Called before any partition lookup. Raw updates retain the known table;
 * damaged/unknown startup metadata needs an explicit USB recovery plan. */
esp_err_t wifi_install_repair_table(void)
{
    uint32_t marker;
    esp_err_t err=esp_flash_read(NULL,&marker,INSTALL_JOURNAL,4);
    if (err!=ESP_OK || marker==UINT32_MAX) return err;
    uint8_t *saved=malloc(INSTALL_TABLE_SIZE), *current=malloc(INSTALL_TABLE_SIZE);
    if (!saved || !current) { free(saved); free(current); return ESP_ERR_NO_MEM; }
    err=esp_flash_read(NULL,saved,INSTALL_BACKUP,INSTALL_TABLE_SIZE);
    if (err==ESP_OK && !table_valid(saved)) err=ESP_ERR_INVALID_CRC;
    if (err==ESP_OK) err=esp_flash_read(NULL,current,0x8000,INSTALL_TABLE_SIZE);
    if (err==ESP_OK && memcmp(saved,current,INSTALL_TABLE_SIZE)) {
        /* Never bypass IDF's boot/partition protection from a running app. */
        err=ESP_ERR_INVALID_CRC;
    }
    free(saved); free(current);
    return err;
}

static esp_err_t begin_install(void)
{
    diagnostic_stage(AP_REC_STAGE_LAYOUT);
    uint8_t *table=malloc(INSTALL_TABLE_SIZE);
    if (!table) return ESP_ERR_NO_MEM;
    esp_err_t err=esp_flash_read(NULL,table,0x8000,INSTALL_TABLE_SIZE);
    if (err==ESP_OK && !table_valid(table)) err=ESP_ERR_INVALID_CRC;
#if AP_LAYOUT_HAS_STAGE
    if (err==ESP_OK && ap_ru_esp_application_gate()!=AP_RU_OK) err=ESP_ERR_INVALID_STATE;
#endif
    /* Preserve the previous backup if a retry is interrupted during setup. */
    uint32_t marker=0;
    if (err==ESP_OK) err=esp_flash_read(NULL,&marker,INSTALL_JOURNAL,4);
    if (err==ESP_OK && marker==UINT32_MAX) {
        diagnostic_stage(AP_REC_STAGE_BACKUP);
        err=esp_flash_erase_region(NULL,INSTALL_BACKUP,0x1000);
        if (err==ESP_OK) err=esp_flash_write(NULL,table,INSTALL_BACKUP,INSTALL_TABLE_SIZE);
        if (err==ESP_OK) err=esp_flash_read(NULL,table,INSTALL_BACKUP,INSTALL_TABLE_SIZE);
        if (err==ESP_OK && !table_valid(table)) err=ESP_ERR_INVALID_CRC;
        if (err==ESP_OK) diagnostic_stage(AP_REC_STAGE_JOURNAL);
        marker=0x49505234;
        if (err==ESP_OK) err=esp_flash_write(NULL,&marker,INSTALL_JOURNAL,4);
        uint32_t read_marker=0;
        if (err==ESP_OK) err=esp_flash_read(NULL,&read_marker,INSTALL_JOURNAL,4);
        if (err==ESP_OK && read_marker!=marker) err=ESP_ERR_INVALID_CRC;
    }
    free(table);
    return err;
}

static bool clock_current(uint64_t *utc)
{
    int64_t mono=esp_timer_get_time();
    if(mono<0 || xSemaphoreTake(s_install_guard,0)!=pdTRUE)return false;
    bool ok=ap_recovery_clock_get(&s_clock,(uint64_t)mono/1000,utc);
    xSemaphoreGive(s_install_guard);return ok;
}

bool wifi_install_clock_info(uint32_t *nonce, bool *ready)
{
    if(!nonce || !ready || !s_install_guard || xSemaphoreTake(s_install_guard,0)!=pdTRUE)return false;
    uint64_t utc;int64_t mono=esp_timer_get_time();
    *nonce=s_clock.nonce;*ready=mono>=0 && ap_recovery_clock_get(&s_clock,(uint64_t)mono/1000,&utc);
    xSemaphoreGive(s_install_guard);return true;
}

esp_err_t wifi_install_set_time(const uint8_t *packet, size_t bytes)
{
    if(!s_install_guard || xSemaphoreTake(s_install_guard,0)!=pdTRUE)return ESP_ERR_INVALID_STATE;
    ap_recovery_clock_t next=s_clock;
    uint32_t nonce=esp_random();if(!nonce || nonce==s_clock.nonce)nonce=s_clock.nonce==UINT32_MAX?1:s_clock.nonce+1;
    int64_t mono=esp_timer_get_time();
    bool ok=mono>=0 && ap_recovery_clock_set(&next,packet,bytes,nonce,(uint64_t)mono/1000,s_install_busy || s_upload_owned);
    if(ok) {
        struct timeval tv={.tv_sec=(time_t)(next.utc_ms/1000),.tv_usec=(suseconds_t)((next.utc_ms%1000)*1000)};
        ok=settimeofday(&tv,NULL)==0;
    }
    if(ok)s_clock=next;
    xSemaphoreGive(s_install_guard);return ok?ESP_OK:ESP_ERR_INVALID_STATE;
}

#if AP_LAYOUT_HAS_STAGE
/* Exact split application prefix, checked before the local uploader erases
 * factory and checked again after full Flash readback. */
static bool staged_application_prefix(const uint8_t *data, size_t bytes)
{
    static const uint8_t descriptor_magic[] = {0x32, 0x54, 0xcd, 0xab};
    static const char project[32] = "ai_passport_stage";
    return bytes >= STAGED_APP_PREFIX_BYTES && data[0] == 0xe9 && data[1] >= 1 && data[1] <= 16 &&
        (data[3] >> 4) == 3 && data[12] == 5 && data[13] == 0 && data[23] == 1 &&
        !memcmp(data + 32, descriptor_magic, sizeof(descriptor_magic)) && !memcmp(data + 80, project, sizeof(project));
}
#endif

/* Shared finalization for HTTPS pull and local upload. Journal is cleared
 * only after separate full readback, SDK image verification and table readback. */
static esp_err_t verify_written_application(uint32_t total_size, const uint8_t expected_sha[32], uint8_t *table, uint8_t buffer[4096])
{
    esp_err_t err=ESP_OK;
    mbedtls_sha256_context sha;
    /* Full written image readback, separate from the network-input SHA. */
    if (err==ESP_OK) {
        diagnostic_stage(AP_REC_STAGE_READBACK);
        uint8_t actual[32];mbedtls_sha256_init(&sha);
        if (mbedtls_sha256_starts(&sha,0)!=0) err=ESP_FAIL;
        for (uint32_t at=0;err==ESP_OK && at<total_size;) {
            uint32_t n=total_size-at;if(n>4096)n=4096;
            err=esp_flash_read(NULL,buffer,APP_OFFSET+at,n);
            if (err==ESP_OK && mbedtls_sha256_update(&sha,buffer,n)!=0) err=ESP_FAIL;
            at+=n;
        }
        if (err==ESP_OK && mbedtls_sha256_finish(&sha,actual)!=0) err=ESP_FAIL;
        mbedtls_sha256_free(&sha);
        if (err==ESP_OK && memcmp(actual,expected_sha,32)) err=ESP_ERR_INVALID_CRC;
    }
    if (err==ESP_OK) {
        diagnostic_stage(AP_REC_STAGE_IMAGE);
#if AP_LAYOUT_HAS_STAGE
        if (total_size < STAGED_APP_PREFIX_BYTES) return ESP_ERR_INVALID_SIZE;
        err=esp_flash_read(NULL,buffer,APP_OFFSET,STAGED_APP_PREFIX_BYTES);
        if (err!=ESP_OK) return err;
        if (!staged_application_prefix(buffer, STAGED_APP_PREFIX_BYTES)) return ESP_ERR_INVALID_ARG;
#endif
        esp_partition_pos_t pos={.offset=APP_OFFSET,.size=APP_PARTITION_SIZE};
        esp_image_metadata_t metadata={0};
        err=esp_image_verify(ESP_IMAGE_VERIFY,&pos,&metadata);
    }
    if (err==ESP_OK) {
        diagnostic_stage(AP_REC_STAGE_TABLE);
        /* Same-layout raw updates never change the partition table. IDF
         * protects it even while Recovery runs; rewriting identical bytes
         * aborts before the journal can be cleared. Re-read and compare it
         * instead, leaving the pending journal intact on any mismatch. */
        err=esp_flash_read(NULL,buffer,0x8000,INSTALL_TABLE_SIZE);
        if (err==ESP_OK && (!table_valid(buffer) || memcmp(table,buffer,INSTALL_TABLE_SIZE))) err=ESP_ERR_INVALID_CRC;
        if (err==ESP_OK) { diagnostic_stage(AP_REC_STAGE_CLEAR); err=esp_flash_erase_region(NULL,INSTALL_JOURNAL,0x1000); }
    }
    return err;
}

static ap_upload_fault_t upload_result(esp_err_t error, uint8_t code)
{
    if(error!=ESP_OK)diagnostic_failure(error);
    ap_recovery_diagnostic_t detail;wifi_install_diagnostic_info(&detail);
    return (ap_upload_fault_t){.error=error==ESP_OK?0:code,.stage=detail.stage,.native=error};
}

static esp_err_t begin_upload_storage(void)
{
    esp_err_t err=begin_install();
    if(err==ESP_OK) {
        diagnostic_stage(AP_REC_STAGE_ERASE);
        err=esp_flash_erase_region(NULL,APP_OFFSET,APP_PARTITION_SIZE);
    }
    if(err==ESP_OK)diagnostic_stage(AP_REC_STAGE_STREAM);
    return err;
}

static ap_upload_fault_t upload_begin(void *context, const ap_upload_image_t *image)
{
    ap_install_stream_t *s=context;
    if(!s_install_guard || xSemaphoreTake(s_install_guard,0)!=pdTRUE)
        return (ap_upload_fault_t){.error=AP_UPLOAD_ERROR_STATE,.native=ESP_ERR_INVALID_STATE};
    bool available=!s_install_busy && !s->claimed;
    if(available) { s_install_busy=true;s->claimed=true; }
    xSemaphoreGive(s_install_guard);
    if(!available)return (ap_upload_fault_t){.error=AP_UPLOAD_ERROR_STATE,.native=ESP_ERR_INVALID_STATE};
    diagnostic_http(0);diagnostic_stage(AP_REC_STAGE_LAYOUT);
    if(image->image_bytes<AP_UPLOAD_MIN_APP_BYTES || image->image_bytes>APP_PARTITION_SIZE)
        return upload_result(ESP_ERR_INVALID_SIZE,AP_UPLOAD_ERROR_SIZE);
    s->total=image->image_bytes;s->written=0;memcpy(s->expected_sha,image->sha256,32);
    s->table=malloc(INSTALL_TABLE_SIZE);
    if(!s->table)return upload_result(ESP_ERR_NO_MEM,AP_UPLOAD_ERROR_STORAGE);
    esp_err_t err=esp_flash_read(NULL,s->table,0x8000,INSTALL_TABLE_SIZE);
    if(err==ESP_OK && !table_valid(s->table))err=ESP_ERR_INVALID_CRC;
    mbedtls_sha256_init(&s->sha);s->sha_live=true;
    if(err==ESP_OK && mbedtls_sha256_starts(&s->sha,0)!=0)err=ESP_FAIL;
#if !AP_LAYOUT_HAS_STAGE
    if(err==ESP_OK)err=begin_upload_storage();
#endif
    return upload_result(err,AP_UPLOAD_ERROR_STORAGE);
}

static ap_upload_fault_t upload_write(void *context, uint32_t offset, const uint8_t *data, size_t bytes)
{
    ap_install_stream_t *s=context;
    if(!s->claimed || !s->table || !s->sha_live || !data || !bytes || bytes>AP_UPLOAD_MAX_DATA_BYTES ||
       offset!=s->written || offset>s->total || bytes>s->total-offset)
        return upload_result(ESP_ERR_INVALID_ARG,AP_UPLOAD_ERROR_OFFSET);
#if AP_LAYOUT_HAS_STAGE
    if(offset==0) {
        if(!staged_application_prefix(data,bytes)) {
            diagnostic_stage(AP_REC_STAGE_IMAGE);
            return upload_result(ESP_ERR_INVALID_ARG,AP_UPLOAD_ERROR_IMAGE);
        }
        esp_err_t prepared=begin_upload_storage();
        if(prepared!=ESP_OK)return upload_result(prepared,AP_UPLOAD_ERROR_STORAGE);
    }
#endif
    esp_err_t err=mbedtls_sha256_update(&s->sha,data,bytes)==0?ESP_OK:ESP_FAIL;
    if(err==ESP_OK)err=esp_flash_write(NULL,data,APP_OFFSET+offset,bytes);
    if(err==ESP_OK) { s->written+=(uint32_t)bytes;emit(INSTALL_EVENT_PROGRESS,s->written*89u/s->total,NULL,0); }
    return upload_result(err,AP_UPLOAD_ERROR_STORAGE);
}

static ap_upload_fault_t upload_finish(void *context, const ap_upload_image_t *image)
{
    ap_install_stream_t *s=context;
    if(!s->claimed || !s->table || !s->sha_live || s->written!=s->total ||
       image->image_bytes!=s->total || memcmp(image->sha256,s->expected_sha,32))
        return upload_result(ESP_ERR_INVALID_STATE,AP_UPLOAD_ERROR_STATE);
    diagnostic_stage(AP_REC_STAGE_INPUT_HASH);
    uint8_t actual[32];esp_err_t err=mbedtls_sha256_finish(&s->sha,actual)==0?ESP_OK:ESP_FAIL;
    if(err==ESP_OK && memcmp(actual,s->expected_sha,32))err=ESP_ERR_INVALID_CRC;
    uint8_t buffer[4096];
    if(err==ESP_OK)err=verify_written_application(s->total,s->expected_sha,s->table,buffer);
    ap_recovery_diagnostic_t detail;wifi_install_diagnostic_info(&detail);
    uint8_t code=detail.stage==AP_REC_STAGE_IMAGE?AP_UPLOAD_ERROR_IMAGE:
        ((detail.stage==AP_REC_STAGE_INPUT_HASH || detail.stage==AP_REC_STAGE_READBACK) && err==ESP_ERR_INVALID_CRC)?AP_UPLOAD_ERROR_HASH:AP_UPLOAD_ERROR_STORAGE;
    if(err==ESP_OK)diagnostic_stage(AP_REC_STAGE_DONE);
    return upload_result(err,code);
}

static void upload_release(void *context)
{
    ap_install_stream_t *s=context;
    if(s->sha_live) { mbedtls_sha256_free(&s->sha);s->sha_live=false; }
    free(s->table);s->table=NULL;
    if(s->claimed) {
        xSemaphoreTake(s_install_guard,portMAX_DELAY);s_install_busy=false;s->claimed=false;xSemaphoreGive(s_install_guard);
    }
    /* Neither failure nor TCP disconnect may erase the durable journal. */
}

ap_upload_port_t wifi_install_upload_port(ap_install_stream_t *context)
{
    return (ap_upload_port_t){context,upload_begin,upload_write,upload_finish,upload_release};
}

static esp_err_t download_application(const work_t *work)
{
    diagnostic_stage(AP_REC_STAGE_CLOCK);
    if (!(xEventGroupGetBits(s_wifi_events)&GOT_IP_BIT)) { diagnostic_failure(ESP_ERR_INVALID_STATE); return ESP_ERR_INVALID_STATE; }
    if (work->app_offset || strncmp(work->url,"https://",8) || !work->total_size ||
        work->total_size>APP_PARTITION_SIZE) return ESP_ERR_INVALID_ARG;
    /* Recheck clock in the worker, before even opening TLS, never after erase. */
    uint64_t utc;
    if (!clock_current(&utc)) { diagnostic_failure(WIFI_INSTALL_ERR_CLOCK_REQUIRED); return WIFI_INSTALL_ERR_CLOCK_REQUIRED; }
    struct timeval tv={.tv_sec=(time_t)(utc/1000),.tv_usec=(suseconds_t)((utc%1000)*1000)};
    if (settimeofday(&tv,NULL)!=0) { diagnostic_failure(ESP_FAIL); return ESP_FAIL; }
    diagnostic_stage(AP_REC_STAGE_TLS);
    esp_http_client_config_t config={.url=work->url,.crt_bundle_attach=esp_crt_bundle_attach,
        .timeout_ms=15000,.buffer_size=4096,.disable_auto_redirect=true};
    esp_http_client_handle_t client=esp_http_client_init(&config);
    uint8_t *table=malloc(INSTALL_TABLE_SIZE);
    esp_err_t err=ESP_ERR_NO_MEM;
    if (!client || !table) goto done;
    err=esp_http_client_open(client,0);
    if (err!=ESP_OK) goto done;
    diagnostic_stage(AP_REC_STAGE_HTTP);
    int length=esp_http_client_fetch_headers(client);
    int http_status=esp_http_client_get_status_code(client);
    diagnostic_http(http_status);
    if (http_status!=200 || length<0 ||
        (uint32_t)length!=work->total_size) { err=ESP_ERR_INVALID_RESPONSE; goto done; }
    diagnostic_stage(AP_REC_STAGE_LAYOUT);
    err=esp_flash_read(NULL,table,0x8000,INSTALL_TABLE_SIZE);
    if (err==ESP_OK && !table_valid(table)) err=ESP_ERR_INVALID_CRC;
    if (err==ESP_OK) err=begin_install();
    if (err==ESP_OK) { diagnostic_stage(AP_REC_STAGE_ERASE); err=esp_flash_erase_region(NULL,APP_OFFSET,APP_PARTITION_SIZE); }
    if (err!=ESP_OK) goto done;
    diagnostic_stage(AP_REC_STAGE_STREAM);
    uint8_t buffer[4096];uint32_t received=0,last_percent=UINT32_MAX;
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    if (mbedtls_sha256_starts(&sha,0)!=0) err=ESP_FAIL;
    while (err==ESP_OK && received<work->total_size) {
        uint32_t want=sizeof(buffer);
        if (want>work->total_size-received) want=work->total_size-received;
        int got=esp_http_client_read(client,(char *)buffer,want);
        if (got<=0 || (uint32_t)got>want) { err=ESP_ERR_INVALID_RESPONSE; break; }
        if (mbedtls_sha256_update(&sha,buffer,got)!=0) { err=ESP_FAIL; break; }
        err=esp_flash_write(NULL,buffer,APP_OFFSET+received,got);
        if (err!=ESP_OK) break;
        received+=(uint32_t)got;
        uint32_t percent=received*89u/work->total_size;
        if (percent!=last_percent) { emit(INSTALL_EVENT_PROGRESS,percent,NULL,0); last_percent=percent; }
    }
    if (err==ESP_OK) {
        diagnostic_stage(AP_REC_STAGE_INPUT_HASH);
        uint8_t actual[32];
        if (mbedtls_sha256_finish(&sha,actual)!=0) err=ESP_FAIL;
        else if (received!=work->total_size || memcmp(actual,work->sha256,32)) err=ESP_ERR_INVALID_CRC;
    }
    mbedtls_sha256_free(&sha);
    if (err==ESP_OK) err=verify_written_application(work->total_size,work->sha256,table,buffer);
done:
    if (err==ESP_OK) diagnostic_stage(AP_REC_STAGE_DONE);
    else diagnostic_failure(err);
    if (err!=ESP_OK) ESP_LOGE(TAG,"HTTPS install failed: %s",esp_err_to_name(err));
    if (client) esp_http_client_cleanup(client);
    free(table);return err;
}

static bool upload_cancelled(void) { return s_upload_stop; }

static void worker(void *arg)
{
    work_t *work=arg;
    if (s_has_credentials && !s_local_only && !s_upload_owned) {
        emit(INSTALL_EVENT_WIFI_CONNECTING, 0, NULL, 0);
        diagnostic_stage(AP_REC_STAGE_WIFI);
        esp_err_t err=connect_wifi(s_saved_ssid,s_saved_password);
        if (err!=ESP_OK && !s_upload_owned) { diagnostic_failure(err); emit(INSTALL_EVENT_WIFI_FAILED,err,"SAVED",0); }
    }
    for (;;) {
        if (xQueueReceive(s_work_queue, work, portMAX_DELAY) != pdTRUE) continue;
        if(s_upload_owned && work->kind!=WORK_UPLOAD)continue;
        if (work->kind == WORK_SCAN) {
            scan_networks();
        } else if (work->kind == WORK_CONNECT) {
            diagnostic_stage(AP_REC_STAGE_WIFI);
            esp_err_t err = connect_wifi(work->ssid, work->password);
            if (err == ESP_OK) save_credentials(work->ssid, work->password);
            else if(!s_upload_owned) { diagnostic_failure(err); emit(INSTALL_EVENT_WIFI_FAILED,err,"CONNECT",0); }
        } else if(work->kind == WORK_UPLOAD) {
            local_upload_result_t result=local_upload_run(&work->upload,upload_cancelled,emit);
            if(!(result.status[40]|result.status[41]|result.status[42]|result.status[43]))
                ap_upload_gatt_idle(result.status,work->upload.card,work->upload.boot_nonce);
            xSemaphoreTake(s_install_guard,portMAX_DELAY);
            s_upload_result=result;s_upload_has_result=true;
            memcpy(s_upload_status,result.status,sizeof(s_upload_status));s_upload_has_status=true;s_upload_ready=false;
            s_upload_failed=result.restart_required;
            /* Keep the successful installer exclusive during the final
             * DONE notification/reboot delay, as the HTTPS path already does. */
            if(!result.restart_required && !result.installed)s_upload_owned=false;
            xSemaphoreGive(s_install_guard);
            /* A cleared journal means installed even if the final socket
             * receipt was lost; normal-app startup still needs phone proof. */
            emit(result.installed?INSTALL_EVENT_DONE:INSTALL_EVENT_UPLOAD_STOPPED,
                 result.installed?ESP_OK:result.wifi_error?result.wifi_error:ESP_FAIL,NULL,0);
        } else if (work->kind == WORK_DOWNLOAD) {
            esp_err_t err = download_application(work);
            if (err != ESP_OK) {
                xSemaphoreTake(s_install_guard,portMAX_DELAY);
                s_install_busy=false;xSemaphoreGive(s_install_guard);
            }
            emit(err==ESP_OK?INSTALL_EVENT_DONE:err==WIFI_INSTALL_ERR_CLOCK_REQUIRED?INSTALL_EVENT_CLOCK_REQUIRED:INSTALL_EVENT_FAILED,err,NULL,0);
        }
    }
}

static esp_err_t cleanup_initialization(const init_ownership_t *owned)
{
    esp_err_t first=ESP_OK, err;
    /* No worker exists on any failure path. Queue users cannot enter while
     * ready is false; asynchronous Wi-Fi callbacks never access this queue. */
    if (s_work_queue) { vQueueDelete(s_work_queue); s_work_queue=NULL; }
    if (owned->wifi) {
        first=esp_wifi_stop();
        err=esp_wifi_deinit();
        if (err!=ESP_OK) return first==ESP_OK?err:first;
    }
    /* Delete only our default loop, and wait for its callbacks to quiesce
     * before freeing their event group/netif. Failed teardown retains those
     * resources until reboot; it must never leave a callback to freed state. */
    if (owned->event_loop) {
        err=esp_event_loop_delete_default();
        if (err!=ESP_OK) return first==ESP_OK?err:first;
    }
    if (owned->station) {
        err=esp_wifi_clear_default_wifi_driver_and_handlers(owned->station);
        if (err==ESP_OK) esp_netif_destroy(owned->station);
        else if (first==ESP_OK) first=err;
    }
    if (s_wifi_events) { vEventGroupDelete(s_wifi_events); s_wifi_events=NULL; }
    if (owned->netcfg) {
        err=nvs_flash_deinit_partition(NETCFG_PARTITION);
        if (first==ESP_OK) first=err;
    }
    s_has_credentials=false;
    memset(s_saved_ssid,0,sizeof(s_saved_ssid));
    memset(s_saved_password,0,sizeof(s_saved_password));
    /* esp_netif_deinit is unsupported by the locked LwIP port. The global
     * TCP/IP core and diagnostic mutex remain for this one-shot boot. */
    return first;
}

static esp_err_t initialization_error(esp_err_t primary, const init_ownership_t *owned)
{
    s_init_failed=true;
    s_wifi_ready=false;
    esp_err_t cleanup=cleanup_initialization(owned);
    if (cleanup!=ESP_OK) ESP_LOGW(TAG,"init error %d; cleanup error %d; reboot required",primary,cleanup);
    return primary;
}

esp_err_t wifi_install_init(install_event_cb_t callback)
{
    if (s_init_attempted) return ESP_ERR_INVALID_STATE;
    s_init_attempted=true;
    init_ownership_t owned={0};
    s_callback = callback;
    s_install_guard=xSemaphoreCreateMutex();
    if(!s_install_guard) { s_detail.stage=AP_REC_STAGE_NETWORK_INIT; s_detail.native_error=ESP_ERR_NO_MEM; return initialization_error(ESP_ERR_NO_MEM,&owned); }
    diagnostic_stage(AP_REC_STAGE_NETWORK_INIT);
    uint32_t nonce=esp_random();if(!nonce)nonce=1;
    ap_recovery_clock_init(&s_clock,nonce);
    s_upload_nonce=nonce;
    esp_err_t err = nvs_flash_init_partition(NETCFG_PARTITION);
    if (err != ESP_OK) return initialization_error(err,&owned);
    owned.netcfg=true;
    load_credentials();
    s_wifi_events = xEventGroupCreate();
    s_work_queue = xQueueCreate(3, sizeof(work_t));
    if (!s_wifi_events || !s_work_queue) return initialization_error(ESP_ERR_NO_MEM,&owned);
    err = esp_netif_init();
    if (err != ESP_OK) return initialization_error(err,&owned);
    err = esp_event_loop_create_default();
    if (err != ESP_OK) return initialization_error(err,&owned);
    owned.event_loop=true;
    /* The SDK convenience creator aborts on allocation/attach failures.
     * Compose its public steps so this Recovery can report those failures. */
    esp_netif_config_t station_config=ESP_NETIF_DEFAULT_WIFI_STA();
    owned.station=esp_netif_new(&station_config);
    if (!owned.station) return initialization_error(ESP_ERR_NO_MEM,&owned);
    err=esp_netif_attach_wifi_station(owned.station);
    if (err==ESP_OK) err=esp_wifi_set_default_wifi_sta_handlers();
    if (err!=ESP_OK) return initialization_error(err,&owned);
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    init.nvs_enable = 0; // Recovery owns netcfg; app NVS may be absent or being replaced.
    err = esp_wifi_init(&init);
    if (err != ESP_OK) return initialization_error(err,&owned);
    owned.wifi=true;
    err=esp_event_handler_register(WIFI_EVENT,ESP_EVENT_ANY_ID,wifi_event,NULL);
    if (err==ESP_OK) err=esp_event_handler_register(IP_EVENT,IP_EVENT_STA_GOT_IP,wifi_event,NULL);
    if (err==ESP_OK) err=esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err==ESP_OK) err=esp_wifi_set_mode(WIFI_MODE_STA);
    if (err!=ESP_OK) return initialization_error(err,&owned);
    err = esp_wifi_start();
    if (err != ESP_OK) return initialization_error(err,&owned);
    work_t *work=calloc(1,sizeof(*work));
    if (!work) return initialization_error(ESP_ERR_NO_MEM,&owned);
    if (xTaskCreate(worker,"wifi_install",10240,work,4,NULL)!=pdPASS) {
        free(work);
        return initialization_error(ESP_ERR_NO_MEM,&owned);
    }
    s_wifi_ready = true;
    return ESP_OK;
}

static esp_err_t enqueue(const work_t *work)
{
    if (!s_wifi_ready || !s_install_guard ||
        xSemaphoreTake(s_install_guard,0)!=pdTRUE) return ESP_ERR_INVALID_STATE;
    esp_err_t err=s_local_only || s_install_busy || s_upload_owned || s_upload_failed?ESP_ERR_INVALID_STATE:
        xQueueSend(s_work_queue,work,0)==pdTRUE?ESP_OK:ESP_ERR_TIMEOUT;
    xSemaphoreGive(s_install_guard);
    return err;
}

bool wifi_install_connected(void)
{
    return s_wifi_ready && !s_upload_owned && !s_upload_failed && s_wifi_events && (xEventGroupGetBits(s_wifi_events) & GOT_IP_BIT);
}

esp_err_t wifi_install_scan(void)
{
    work_t work = { .kind = WORK_SCAN };
    return enqueue(&work);
}

esp_err_t wifi_install_connect(const char *ssid, const char *password)
{
    if (!ssid || !password || strlen(ssid) > 32 || strlen(password) > 64) return ESP_ERR_INVALID_ARG;
    work_t work = { .kind = WORK_CONNECT };
    strcpy(work.ssid, ssid);
    strcpy(work.password, password);
    return enqueue(&work);
}

esp_err_t wifi_install_download(const char *url, uint32_t total_size,
                                const uint8_t sha256[32], uint32_t app_offset)
{
    if (!url || !sha256 || app_offset || !total_size || total_size>APP_PARTITION_SIZE ||
        strlen(url)>INSTALL_URL_MAX || strncmp(url,"https://",8)) return ESP_ERR_INVALID_ARG;
    if (!s_wifi_ready || xSemaphoreTake(s_install_guard,0)!=pdTRUE) return ESP_ERR_INVALID_STATE;
    uint64_t utc;int64_t mono=esp_timer_get_time();
    bool busy=s_local_only || s_install_busy || s_upload_owned || s_upload_failed;
    bool timed=mono>=0 && ap_recovery_clock_get(&s_clock,(uint64_t)mono/1000,&utc);
    if(!busy && timed)s_install_busy=true;
    xSemaphoreGive(s_install_guard);
    if(busy)return ESP_ERR_INVALID_STATE;
    if(!timed)return WIFI_INSTALL_ERR_CLOCK_REQUIRED;
    work_t work={.kind=WORK_DOWNLOAD,.total_size=total_size,.app_offset=0};
    strcpy(work.url,url);memcpy(work.sha256,sha256,32);
    if(xQueueSend(s_work_queue,&work,0)==pdTRUE)return ESP_OK;
    xSemaphoreTake(s_install_guard,portMAX_DELAY);s_install_busy=false;xSemaphoreGive(s_install_guard);
    return ESP_ERR_TIMEOUT;
}

bool wifi_install_upload_nonce(uint32_t *nonce)
{
    if(!nonce || !s_wifi_ready || !s_install_guard || xSemaphoreTake(s_install_guard,0)!=pdTRUE)return false;
    *nonce=s_upload_nonce;xSemaphoreGive(s_install_guard);return *nonce!=0;
}

static bool upload_identity(const uint8_t card[6],uint32_t nonce)
{
    uint8_t actual[6];
    return card && nonce && nonce==s_upload_nonce && esp_read_mac(actual,ESP_MAC_WIFI_STA)==ESP_OK && !memcmp(card,actual,6);
}

esp_err_t wifi_install_upload_open(const uint8_t card[6],uint32_t nonce)
{
    if(!s_wifi_ready || !upload_identity(card,nonce) || xSemaphoreTake(s_install_guard,0)!=pdTRUE)return ESP_ERR_INVALID_STATE;
    if(s_install_busy || s_upload_owned || s_upload_failed) { xSemaphoreGive(s_install_guard);return ESP_ERR_INVALID_STATE; }
    s_upload_owned=true;s_upload_stop=false;s_upload_has_result=false;s_upload_ready=false;
    work_t work={.kind=WORK_UPLOAD,.upload={.boot_nonce=nonce}};memcpy(work.upload.card,card,6);
    esp_err_t error=xQueueSend(s_work_queue,&work,0)==pdTRUE?ESP_OK:ESP_ERR_TIMEOUT;
    if(error!=ESP_OK)s_upload_owned=false;
    xSemaphoreGive(s_install_guard);return error;
}

esp_err_t wifi_install_upload_stop(const uint8_t card[6],uint32_t nonce)
{
    if(!upload_identity(card,nonce))return ESP_ERR_INVALID_ARG;
    if(s_upload_owned)s_upload_stop=true;
    return ESP_OK;
}

bool wifi_install_upload_result(local_upload_result_t *out)
{
    if(!out || !s_install_guard || xSemaphoreTake(s_install_guard,0)!=pdTRUE)return false;
    bool present=s_upload_has_result;
    if(present)*out=s_upload_result;
    xSemaphoreGive(s_install_guard);return present;
}

esp_err_t wifi_install_init_local(install_event_cb_t callback)
{
    if(s_init_attempted)return ESP_ERR_INVALID_STATE;
    s_local_only=true;return wifi_install_init(callback);
}

void wifi_install_upload_observe(const uint8_t status[AP_UPLOAD_REPLY_BYTES],bool ready)
{
    if(!status || !s_install_guard)return;
    xSemaphoreTake(s_install_guard,portMAX_DELAY);
    bool changed=s_upload_owned && (!s_upload_has_status || memcmp(s_upload_status,status,sizeof(s_upload_status)) || ready!=s_upload_ready);
    if(s_upload_owned) { memcpy(s_upload_status,status,sizeof(s_upload_status));s_upload_has_status=true;s_upload_ready=ready; }
    xSemaphoreGive(s_install_guard);
    if(changed)emit(INSTALL_EVENT_UPLOAD_STATUS,0,NULL,0);
}

bool wifi_install_upload_snapshot(ap_upload_gatt_detail_t *out)
{
    if(!out || !s_wifi_ready || !s_install_guard || xSemaphoreTake(s_install_guard,0)!=pdTRUE)return false;
    *out=(ap_upload_gatt_detail_t){0};
    uint8_t card[6];bool valid=esp_read_mac(card,ESP_MAC_WIFI_STA)==ESP_OK;
    if(valid) {
        if(s_upload_has_status)memcpy(out->status,s_upload_status,sizeof(out->status));
        else ap_upload_gatt_idle(out->status,card,s_upload_nonce);
        if(s_upload_owned && !s_upload_has_result) {
            out->flags=AP_UPLOAD_GATT_ACTIVE;
            if(s_upload_stop)out->flags|=AP_UPLOAD_GATT_STOPPING;
            else if(s_upload_ready)out->flags|=AP_UPLOAD_GATT_READY;
        }
        if(s_upload_has_result) {
            out->flags|=AP_UPLOAD_GATT_RESULT;
            if(s_upload_result.network_closed)out->flags|=AP_UPLOAD_GATT_NETWORK_CLOSED;
            if(s_upload_result.restart_required)out->flags|=AP_UPLOAD_GATT_RESTART_REQUIRED;
            out->io_phase=s_upload_result.io_phase;out->io_error=s_upload_result.io_error;
            out->socket_close_error=s_upload_result.socket_close_error;
            out->wifi_error=s_upload_result.wifi_error;out->wifi_close_error=s_upload_result.wifi_close_error;
        }
    }
    xSemaphoreGive(s_install_guard);return valid;
}
