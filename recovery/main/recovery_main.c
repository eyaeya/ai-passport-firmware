#include "ui_min.h"
#include "wifi_install.h"
#include "upload_gatt.h"
#include "../../contracts/flash_layout.h"

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_flash.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if AP_LAYOUT_HAS_STAGE
/* ESP-IDF places this immediately after the standard app descriptor. The
 * normal app reads it before enabling a staged application handoff. */
const __attribute__((section(".rodata_custom_desc"))) char ap_staged_upload_descriptor[] = AP_LAYOUT_SPLIT_UPLOAD_DESC;
#endif

static const char *TAG="ble_recovery";
static char s_device_name[13];
static uint8_t s_card[6],s_addr_type;
static atomic_uint_least16_t s_conn_handle=BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_status_handle;
static atomic_uchar s_boot_error;
static bool s_layout_valid;
static uint32_t s_flash_size=0x800000;
#define APP_OFFSET AP_LAYOUT_APP_OFFSET
#define NETCFG_OFFSET 0x6BC000
#define NETCFG_SIZE 0x4000
#define RECOVERY_OFFSET 0x6C0000
#define RECOVERY_SIZE 0x140000
#define APP_SIZE AP_LAYOUT_APP_BYTES
#define FLASH_SIZE 0x800000
enum { ERR_FLASH=4, ERR_NETWORK_INIT=8, ERR_UPLOAD=9, ERR_NETWORK_CLOSE=10 };
typedef ap_recovery_status_t ota_status_packet_t;
static uint32_t read_le32(const uint8_t *p)
{return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static void load_device_name(void)
{
    static const char hex[] = "0123456789abcdef";
    uint8_t *mac=s_card;
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    for (size_t i = 0; i < sizeof(s_card); ++i) {
        s_device_name[i * 2] = hex[(mac[i] >> 4) & 0x0f];
        s_device_name[i * 2 + 1] = hex[mac[i] & 0x0f];
    }
    s_device_name[12] = '\0';

    ESP_LOGI(TAG, "BLE name: %s", s_device_name);
}

static bool validate_partition_table(void)
{
    const esp_partition_t *app = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    const esp_partition_t *netcfg = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, "netcfg");
    const esp_partition_t *recovery = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_TEST, "recovery");
    bool valid = s_flash_size == FLASH_SIZE && app && netcfg && recovery &&
                 app->address == APP_OFFSET && app->size == APP_SIZE &&
                 netcfg->address == NETCFG_OFFSET && netcfg->size == NETCFG_SIZE &&
                 recovery->address == RECOVERY_OFFSET && recovery->size == RECOVERY_SIZE &&
                 wifi_install_layout_ok();
    if (!valid) ESP_LOGE(TAG, "unexpected flash partition layout");
    return valid;
}


static ota_status_packet_t current_status(void)
{
    ota_status_packet_t out={.diagnostic_version=AP_UPLOAD_GATT_STATUS_VERSION};
    ap_recovery_diagnostic_t stage;wifi_install_diagnostic_info(&stage);
    out.stage=stage.stage;out.native_error=stage.native_error;
    if(s_boot_error){out.state=4;out.error=s_boot_error;return out;}
    ap_upload_gatt_detail_t detail;
    if(!wifi_install_upload_snapshot(&detail)){out.state=4;out.error=ERR_NETWORK_INIT;return out;}
    out.received=read_le32(detail.status+4);out.total=read_le32(detail.status+8);
    if(detail.flags&AP_UPLOAD_GATT_RESTART_REQUIRED){out.state=12;out.error=ERR_NETWORK_CLOSE;}
    else if(detail.status[0]==AP_UPLOAD_STATE_DONE)out.state=3;
    else if(detail.status[0]==AP_UPLOAD_STATE_FAILED){out.state=4;out.error=ERR_UPLOAD;}
    else if(detail.flags&AP_UPLOAD_GATT_RESULT) {
        out.state=(detail.wifi_error||detail.io_phase)?4:11;
        if(out.state==4)out.error=ERR_UPLOAD;
    } else if(detail.flags&AP_UPLOAD_GATT_STOPPING)out.state=10;
    else if(detail.status[0]==AP_UPLOAD_STATE_VERIFYING)out.state=2;
    else if(detail.status[0]==AP_UPLOAD_STATE_RECEIVING)out.state=stage.stage>=AP_REC_STAGE_INPUT_HASH && stage.stage<=AP_REC_STAGE_CLEAR?2:1;
    else if(detail.flags&AP_UPLOAD_GATT_READY)out.state=9;
    else if(detail.flags&AP_UPLOAD_GATT_ACTIVE)out.state=8;
    if(detail.io_error)out.native_error=detail.io_error;
    else if(detail.wifi_error)out.native_error=detail.wifi_error;
    else if(detail.socket_close_error)out.native_error=detail.socket_close_error;
    else if(detail.wifi_close_error)out.native_error=detail.wifi_close_error;
    return out;
}
static void notify_status(void)
{
    ota_status_packet_t status=current_status();
    const char *label=status.state==1?"DOWNLOAD":status.state==2?"VERIFY":status.state==3?"DONE":
        status.state==4?"ERROR":status.state==8?"AP START":status.state==9?"AP READY":
        status.state==10?"CLOSING":status.state==12?"RESTART":"WAIT";
    unsigned percent=status.total?(unsigned)((uint64_t)status.received*100/status.total):0;
    if(percent>100)percent=100;
    ui_min_show(label,percent);
    uint16_t handle=s_conn_handle;
    if(handle==BLE_HS_CONN_HANDLE_NONE || !s_status_handle)return;
    struct os_mbuf *om=ble_hs_mbuf_from_flat(&status,sizeof(status));
    if(om)ble_gatts_notify_custom(handle,s_status_handle,om);
}
static void installation_event(install_event_t event,uint32_t value,const char *text,int8_t rssi)
{
    (void)value;(void)text;(void)rssi;
    if(event==INSTALL_EVENT_DONE){notify_status();vTaskDelay(pdMS_TO_TICKS(1200));esp_restart();return;}
    if(event==INSTALL_EVENT_DETAIL || event==INSTALL_EVENT_PROGRESS || event==INSTALL_EVENT_UPLOAD_READY ||
       event==INSTALL_EVENT_UPLOAD_STOPPED || event==INSTALL_EVENT_UPLOAD_STATUS)notify_status();
}
static int secure_access(uint16_t conn_handle,uint16_t attr_handle,struct ble_gatt_access_ctxt *ctxt,void *arg)
{
    (void)conn_handle;(void)attr_handle;(void)arg;
    uint8_t packet[AP_UPLOAD_STAGED_CONTROL_BYTES],command;uint32_t nonce;
    uint16_t bytes=OS_MBUF_PKTLEN(ctxt->om);
    if(!s_layout_valid || !wifi_install_upload_nonce(&nonce) || bytes>sizeof(packet) ||
       ble_hs_mbuf_to_flat(ctxt->om,packet,sizeof(packet),NULL)!=0 ||
       !ap_upload_gatt_command(packet,bytes,s_card,nonce,&command))return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    esp_err_t err=command==AP_UPLOAD_CONTROL_OPEN?wifi_install_upload_open(s_card,nonce):wifi_install_upload_stop(s_card,nonce);
    if(err!=ESP_OK)return BLE_ATT_ERR_UNLIKELY;
    notify_status();return 0;
}
static int status_access(uint16_t conn_handle,uint16_t attr_handle,struct ble_gatt_access_ctxt *ctxt,void *arg)
{
    (void)conn_handle;(void)attr_handle;(void)arg;
    ota_status_packet_t status=current_status();
    return os_mbuf_append(ctxt->om,&status,sizeof(status))==0?0:BLE_ATT_ERR_INSUFFICIENT_RES;
}
static int info_access(uint16_t conn_handle,uint16_t attr_handle,struct ble_gatt_access_ctxt *ctxt,void *arg)
{
    (void)conn_handle;(void)attr_handle;(void)arg;
    uint8_t info[40];uint32_t nonce;
    if(!wifi_install_upload_nonce(&nonce))return BLE_ATT_ERR_UNLIKELY;
    ap_upload_gatt_info(info,s_card,nonce,s_flash_size,s_layout_valid);
    return os_mbuf_append(ctxt->om,info,sizeof(info))==0?0:BLE_ATT_ERR_INSUFFICIENT_RES;
}
static int detail_access(uint16_t conn_handle,uint16_t attr_handle,struct ble_gatt_access_ctxt *ctxt,void *arg)
{
    (void)conn_handle;(void)attr_handle;(void)arg;
    uint8_t packet[AP_UPLOAD_GATT_DETAIL_BYTES];ap_upload_gatt_detail_t detail;
    if(!wifi_install_upload_snapshot(&detail))return BLE_ATT_ERR_UNLIKELY;
    ap_upload_gatt_detail(packet,&detail);
    return os_mbuf_append(ctxt->om,packet,sizeof(packet))==0?0:BLE_ATT_ERR_INSUFFICIENT_RES;
}
static const struct ble_gatt_svc_def GATT_SERVICES[]={
 {.type=BLE_GATT_SVC_TYPE_PRIMARY,.uuid=BLE_UUID16_DECLARE(0xFFF0),.characteristics=(struct ble_gatt_chr_def[]){
  {.uuid=BLE_UUID16_DECLARE(0xFFF3),.access_cb=status_access,.val_handle=&s_status_handle,.flags=BLE_GATT_CHR_F_READ|BLE_GATT_CHR_F_NOTIFY},
  {.uuid=BLE_UUID16_DECLARE(0xFFF4),.access_cb=info_access,.flags=BLE_GATT_CHR_F_READ},
  {.uuid=BLE_UUID16_DECLARE(0xFFF6),.access_cb=secure_access,.flags=BLE_GATT_CHR_F_WRITE},
  {.uuid=BLE_UUID16_DECLARE(0xFFF7),.access_cb=detail_access,.flags=BLE_GATT_CHR_F_READ},
  {0}}}, {0}};

static int gap_event(struct ble_gap_event *event, void *arg);

static int advertise(void)
{
    struct ble_hs_adv_fields fields = { 0 };
    const ble_uuid16_t service_uuid = BLE_UUID16_INIT(0xFFF0);
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (const uint8_t *)s_device_name;
    fields.name_len = strlen(s_device_name);
    fields.name_is_complete = 1;
    fields.uuids16 = (ble_uuid16_t *)&service_uuid;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) return rc;
    struct ble_gap_adv_params params = { 0 };
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    return ble_gap_adv_start(s_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            notify_status();
        } else {
            advertise();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        advertise();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        break;
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU %u", event->mtu.value);
        break;
    default:
        break;
    }
    return 0;
}

static void on_sync(void)
{
    if (ble_hs_util_ensure_addr(0) == 0 && ble_hs_id_infer_auto(0, &s_addr_type) == 0) {
        advertise();
    }
}

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void init_ui(void)
{
    if (ui_min_init() != ESP_OK) ESP_LOGE(TAG, "minimal display initialization failed");
}

void app_main(void)
{
    esp_err_t err = wifi_install_repair_table();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Partition repair failed: %s", esp_err_to_name(err));
        init_ui();
        s_boot_error=ERR_FLASH;notify_status();
        return;
    }
    load_device_name();
    if (esp_flash_get_size(esp_flash_default_chip, &s_flash_size) != ESP_OK) s_flash_size = 0;
    s_layout_valid = validate_partition_table();
    init_ui();
    err=wifi_install_init_local(installation_event);
    if(err!=ESP_OK) {
        ESP_LOGE(TAG,"Wi-Fi initialization failed: %s",esp_err_to_name(err));
        wifi_install_initialization_failed(err);
        s_boot_error=ERR_NETWORK_INIT;notify_status();
    }
    notify_status();
    ESP_ERROR_CHECK(nimble_port_init());
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_ERROR_CHECK(ble_svc_gap_device_name_set(s_device_name));
    ESP_ERROR_CHECK(ble_gatts_count_cfg(GATT_SERVICES));
    ESP_ERROR_CHECK(ble_gatts_add_svcs(GATT_SERVICES));
    ble_hs_cfg.sync_cb = on_sync;
    nimble_port_freertos_init(host_task);
}
