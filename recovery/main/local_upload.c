#include "local_upload.h"
#include "upload_socket.h"
#include "mbedtls/sha256.h"
#include "upload_flash_context.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "esp_netif_defaults.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <stdio.h>
#include <string.h>

/* Bounded boot-lifetime workspace. Retain the AP netif and registered handlers
 * until reboot; never free them beneath the shared default event loop. */
static esp_netif_t *s_ap;
static bool s_ap_failed,s_protocol_initialized;
static ap_upload_session_t s_protocol;
static ap_upload_socket_t s_socket;
static ap_install_stream_t s_stream;

static void publish(bool ready)
{
    uint8_t status[AP_UPLOAD_REPLY_BYTES];ap_upload_status(&s_protocol,status);
    wifi_install_upload_observe(status,ready);
}

static esp_err_t open_hotspot(const uint8_t card[6])
{
    if(s_ap_failed)return ESP_ERR_INVALID_STATE;
    if(!s_ap) {
        esp_netif_config_t config=ESP_NETIF_DEFAULT_WIFI_AP();
        s_ap=esp_netif_new(&config);
        if(!s_ap)return ESP_ERR_NO_MEM;
        esp_err_t err=esp_netif_attach_wifi_ap(s_ap);
        if(err==ESP_OK)err=esp_wifi_set_default_wifi_ap_handlers();
        if(err!=ESP_OK) { s_ap_failed=true;return err; }
    }
    esp_err_t err=esp_wifi_stop();
    if(err!=ESP_OK)return err;
    err=esp_wifi_set_mode(WIFI_MODE_AP);
    wifi_config_t config={0};
    int bytes=snprintf((char *)config.ap.ssid,sizeof(config.ap.ssid),"Passport-%02x%02x%02x",card[3],card[4],card[5]);
    if(bytes!=15)return ESP_ERR_INVALID_SIZE;
    config.ap.ssid_len=15;config.ap.channel=1;config.ap.max_connection=1;
    config.ap.authmode=WIFI_AUTH_OPEN;
    if(err==ESP_OK)err=esp_wifi_set_config(WIFI_IF_AP,&config);
    if(err==ESP_OK)err=esp_wifi_start();
    esp_netif_ip_info_t ip;
    if(err==ESP_OK)err=esp_netif_get_ip_info(s_ap,&ip);
    if(err==ESP_OK && (ip.ip.addr!=htonl(0xc0a80401) || ip.gw.addr!=htonl(0xc0a80401) || ip.netmask.addr!=htonl(0xffffff00)))err=ESP_ERR_INVALID_STATE;
    return err;
}

static esp_err_t stop_hotspot(bool *closed)
{
    *closed=false;
    esp_err_t err=esp_wifi_stop();
    if(err!=ESP_OK)return err;
    *closed=true;
    /* Restore an idle STA driver, without connecting remembered credentials. */
    err=esp_wifi_set_mode(WIFI_MODE_STA);
    if(err==ESP_OK)err=esp_wifi_start();
    return err;
}

local_upload_result_t local_upload_run(const local_upload_request_t *request,
                                     bool (*cancelled)(void),install_event_cb_t event)
{
    local_upload_result_t result={0};
    if(!request || !cancelled || !event || !request->boot_nonce || s_ap_failed || s_socket.close_unknown) {
        result.wifi_error=ESP_ERR_INVALID_STATE;result.restart_required=true;return result;
    }
    if(!s_protocol_initialized) {
        ap_upload_port_t port=wifi_install_upload_port(&s_stream);
        if(!ap_upload_init(&s_protocol,request->card,request->boot_nonce,&port)) {
            result.wifi_error=ESP_ERR_INVALID_ARG;return result;
        }
        s_protocol_initialized=true;
    }
    if(memcmp(request->card,s_protocol.card,6) || request->boot_nonce!=s_protocol.boot_nonce) {
        result.wifi_error=ESP_ERR_INVALID_STATE;result.restart_required=true;return result;
    }
    publish(false);
    if(cancelled()) { result.network_closed=true;ap_upload_status(&s_protocol,result.status);return result; }
    bool socket_used=false;
    result.wifi_error=open_hotspot(request->card);
    if(result.wifi_error==ESP_OK) {
        const ap_upload_socket_limits_t limits={90000,15000,300000,2000};
        int64_t micros=esp_timer_get_time();
        socket_used=micros>=0;
        if(micros<0)result.wifi_error=ESP_ERR_INVALID_STATE;
        else if(!ap_upload_socket_open(&s_socket,&s_protocol,(uint64_t)micros/1000,&limits,"192.168.4.1",AP_UPLOAD_TCP_PORT)) {
            result.io_phase=s_socket.failure;result.io_error=s_socket.native_error;
            if(!result.io_phase)result.wifi_error=ESP_ERR_INVALID_STATE;
        } else {
            publish(true);
            event(INSTALL_EVENT_UPLOAD_READY,0,NULL,0);
            ap_upload_socket_outcome_t outcome=AP_UPLOAD_SOCKET_RUNNING;
            while(outcome==AP_UPLOAD_SOCKET_RUNNING) {
                micros=esp_timer_get_time();
                outcome=ap_upload_socket_poll(&s_socket,micros<0?0:(uint64_t)micros/1000,micros<0 || cancelled());
                publish(outcome==AP_UPLOAD_SOCKET_RUNNING);
                if(outcome==AP_UPLOAD_SOCKET_RUNNING)vTaskDelay(pdMS_TO_TICKS(10));
            }
            result.installed=outcome==AP_UPLOAD_SOCKET_INSTALLED;
        }
    }
    publish(false);
    if(socket_used) { result.io_phase=s_socket.failure;result.io_error=s_socket.native_error;result.socket_close_error=s_socket.close_error; }
    result.restart_required=s_ap_failed || s_socket.close_unknown;
    bool closed=false;esp_err_t cleanup=stop_hotspot(&closed);result.network_closed=closed;
    result.wifi_close_error=cleanup;
    if(cleanup!=ESP_OK)result.restart_required=true;
    ap_upload_status(&s_protocol,result.status);
    return result;
}
