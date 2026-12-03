#include "ap_honor_core.h"
#include "esp_mac.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <string.h>
#define NS "ap_honor"
#define KEY "state"
static SemaphoreHandle_t mutex;
static ap_honor_state_t state;
static ap_honor_trust_t trust;
static char supported_fontset[33];
static ap_honor_validate_fn validator;
static const esp_partition_t *partition(void){
  const esp_partition_t *p=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,ESP_PARTITION_SUBTYPE_DATA_NVS,"identity");
  return p&&p->address==0x6b4000&&p->size==0x4000?p:NULL;
}
static ap_honor_io_result_t read_honor(void *unused,uint8_t out[192],size_t *length){
  (void)unused;const esp_partition_t *p=partition();if(!p)return AP_HONOR_IO_FAILED;
  esp_partition_t ro=*p;ro.readonly=true;strcpy(ro.label,"ap_honor_ro");
  if(nvs_flash_init_partition_ptr(&ro)!=ESP_OK)return AP_HONOR_IO_FAILED;
  nvs_handle_t handle=0;esp_err_t e=nvs_open_from_partition(ro.label,NS,NVS_READONLY,&handle);
  ap_honor_io_result_t result=e==ESP_ERR_NVS_NOT_FOUND?AP_HONOR_IO_ABSENT:AP_HONOR_IO_FAILED;
  if(e==ESP_OK){
    nvs_iterator_t it=NULL;e=nvs_entry_find(ro.label,NS,NVS_TYPE_ANY,&it);
    bool valid=true,has_key=false;
    while(e==ESP_OK){nvs_entry_info_t entry;if(nvs_entry_info(it,&entry)!=ESP_OK){valid=false;break;}
      if(strcmp(entry.key,KEY)||entry.type!=NVS_TYPE_BLOB||has_key)valid=false;
      has_key=true;e=nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    if(e!=ESP_ERR_NVS_NOT_FOUND)valid=false;
    if(valid&&!has_key)result=AP_HONOR_IO_ABSENT; /* interrupted empty namespace is retryable */
    else if(valid){size_t n=0;e=nvs_get_blob(handle,KEY,NULL,&n);
      if(e==ESP_OK&&n==192&&*length>=192){e=nvs_get_blob(handle,KEY,out,&n);*length=n;if(e==ESP_OK)result=AP_HONOR_IO_OK;}}
    nvs_close(handle);
  }
  if(nvs_flash_deinit_partition(ro.label)!=ESP_OK)result=AP_HONOR_IO_FAILED;
  return result;
}
static ap_honor_io_result_t write_honor(void *unused,const uint8_t blob[192]){
  (void)unused;
  /* Core authenticated the package and reloaded durable state first. Only this
   * namespace is changed; never repair or erase the identity partition. */
  if(!partition())return AP_HONOR_IO_FAILED;
  if(nvs_flash_init_partition("identity")!=ESP_OK)return AP_HONOR_IO_FAILED;
  nvs_handle_t handle=0;esp_err_t e=nvs_open_from_partition("identity",NS,NVS_READWRITE,&handle);
  if(e==ESP_OK){e=nvs_set_blob(handle,KEY,blob,192);if(e==ESP_OK)e=nvs_commit(handle);nvs_close(handle);}
  if(nvs_flash_deinit_partition("identity")!=ESP_OK)e=ESP_FAIL;
  return e==ESP_OK?AP_HONOR_IO_OK:AP_HONOR_IO_FAILED;
}
static const ap_honor_io_t io={.read=read_honor,.write=write_honor};
ap_honor_result_t ap_honor_init(const char *fontset,ap_honor_validate_fn validate){
  if(mutex||!fontset||!fontset[0]||strlen(fontset)>32||!validate)return AP_HONOR_STORAGE_FAILURE;
  mutex=xSemaphoreCreateMutex();if(!mutex)return AP_HONOR_STORAGE_FAILURE;
  strcpy(supported_fontset,fontset);validator=validate;
  if(esp_efuse_mac_get_default(trust.card)!=ESP_OK)return AP_HONOR_STORAGE_FAILURE;
  trust.root=ap_honor_root; /* A failed hardware read must leave no usable root. */
  return ap_honor_core_load(&state,&io,&trust,supported_fontset,validator);
}
ap_honor_result_t ap_honor_get(ap_honor_value_t *out){
  if(!mutex||!out)return AP_HONOR_STORAGE_FAILURE;
  xSemaphoreTake(mutex,portMAX_DELAY);memset(out,0,sizeof(*out));
  ap_honor_result_t result=state.available?AP_HONOR_OK:AP_HONOR_STORAGE_FAILURE;
  if(state.present)*out=state.value;
  xSemaphoreGive(mutex);return result;
}
ap_honor_result_t ap_honor_set(const char *payload,size_t n,const char *tag,size_t tn,ap_honor_value_t *out){
  if(!mutex||!out)return AP_HONOR_STORAGE_FAILURE;
  xSemaphoreTake(mutex,portMAX_DELAY);
  ap_honor_result_t result=ap_honor_core_set(&state,&io,&trust,supported_fontset,validator,payload,n,tag,tn);
  if(result==AP_HONOR_OK)*out=state.value;else memset(out,0,sizeof(*out));
  xSemaphoreGive(mutex);return result;
}
