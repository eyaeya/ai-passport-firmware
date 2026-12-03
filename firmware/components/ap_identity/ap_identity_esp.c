#include "ap_identity_internal.h"
#include "esp_partition.h"
#include "esp_mac.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <stdbool.h>
#include <string.h>

/* This component is the sole owner of identity NVS. Startup/load and controlled
 * provisioning must be serialized by the caller; no live radio may provision.
 * The read-only descriptor prevents even SDK recovery/GC writes during load. */
static const esp_partition_t *partition(void) {
  const esp_partition_t *p=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,ESP_PARTITION_SUBTYPE_DATA_NVS,"identity");
  return p&&p->address==0x6b4000&&p->size==0x4000?p:NULL;
}
static ap_identity_result_t storage_error(esp_err_t e) {
  return e==ESP_ERR_NVS_TYPE_MISMATCH||e==ESP_ERR_NVS_INVALID_LENGTH||
    e==ESP_ERR_NVS_NEW_VERSION_FOUND||e==ESP_ERR_NVS_NO_FREE_PAGES?
    AP_IDENTITY_INVALID:AP_IDENTITY_IO_ERROR;
}
static ap_identity_result_t erased(const esp_partition_t *p,bool *blank) {
  uint8_t data[256];*blank=true;
  for(size_t offset=0;offset<p->size;offset+=sizeof(data)) {
    if(esp_partition_read(p,offset,data,sizeof(data))!=ESP_OK) {
      ap_identity_zero(data,sizeof(data));return AP_IDENTITY_IO_ERROR;
    }
    for(size_t i=0;i<sizeof(data);i++)if(data[i]!=255)*blank=false;
  }
  ap_identity_zero(data,sizeof(data));return AP_IDENTITY_OK;
}
/* Exact empty-state witnesses from the locked IDF 5.5.3 NVS v2 generator:
 * seq=0, namespace id=1, valid header/item CRC, no previous/erased entries.
 * Compare all 16 KiB, not only NVS's recovered in-memory index. This deliberately
 * rejects foreign entries and every partial/corrupt blob, even if NVS hides it. */
static const uint8_t namespace_prefix[96]={
  0xfe,0xff,0xff,0xff,0x00,0x00,0x00,0x00,0xfe,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
  0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x84,0x2d,0xba,0xb9,
  0xfe,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
  0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
  0x00,0x01,0x01,0xff,0xfc,0xc6,0x4a,0x0c,0x61,0x70,0x5f,0x69,0x64,0x65,0x6e,0x74,
  0x69,0x74,0x79,0x00,0x00,0x00,0x00,0x00,0x01,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
};
static ap_identity_result_t verified_empty(const esp_partition_t *p,bool has_namespace) {
  uint8_t data[256];
  for(size_t offset=0;offset<p->size;offset+=sizeof(data)) {
    if(esp_partition_read(p,offset,data,sizeof(data))!=ESP_OK) {
      ap_identity_zero(data,sizeof(data));return AP_IDENTITY_IO_ERROR;
    }
    for(size_t i=0;i<sizeof(data);i++) {
      size_t pos=offset+i;
      uint8_t expected=pos<(has_namespace?96u:32u)?namespace_prefix[pos]:255;
      if(data[i]!=expected) {
        ap_identity_zero(data,sizeof(data));return AP_IDENTITY_INVALID;
      }
    }
  }
  ap_identity_zero(data,sizeof(data));return AP_IDENTITY_UNINITIALIZED;
}
static ap_identity_result_t read_identity(void *unused,uint8_t out[180],size_t *length) {
  (void)unused;const esp_partition_t *p=partition();
  if(!p||!out||!length)return AP_IDENTITY_INVALID;
  bool blank;ap_identity_result_t result=erased(p,&blank);
  if(result!=AP_IDENTITY_OK)return result;
  if(blank)return AP_IDENTITY_UNINITIALIZED;
  esp_partition_t ro=*p;ro.readonly=true;
  /* Alias ensures a previously mounted RW identity handle cannot be reused. */
  strcpy(ro.label,"ap_id_ro");
  esp_err_t e=nvs_flash_init_partition_ptr(&ro);
  if(e!=ESP_OK)return storage_error(e);
  nvs_handle_t handle=0;
  e=nvs_open_from_partition(ro.label,AP_IDENTITY_NAMESPACE,NVS_READONLY,&handle);
  result=e==ESP_ERR_NVS_NOT_FOUND?verified_empty(p,false):storage_error(e);
  if(e==ESP_OK) {
    size_t n=0;e=nvs_get_blob(handle,AP_IDENTITY_BLOB_KEY,NULL,&n);
    if(e==ESP_ERR_NVS_NOT_FOUND) {
      /* Only this byte-exact namespace-only witness is an unbound retry
       * window. No written credential/pending bytes may be treated as empty. */
      result=verified_empty(p,true);
    } else if(e!=ESP_OK)result=storage_error(e);
    else if(n!=180||*length<n)result=AP_IDENTITY_INVALID;
    else { e=nvs_get_blob(handle,AP_IDENTITY_BLOB_KEY,out,&n);*length=n;
      result=e==ESP_OK?AP_IDENTITY_OK:storage_error(e); }
    nvs_close(handle);
  }
  if(nvs_flash_deinit_partition(ro.label)!=ESP_OK)result=AP_IDENTITY_IO_ERROR;
  return result;
}
static ap_identity_result_t write_identity(void *unused,const uint8_t raw[180]) {
  uint8_t existing[180]={0};size_t length=sizeof(existing);
  ap_identity_result_t result=read_identity(unused,existing,&length);
  ap_identity_zero(existing,sizeof(existing));
  if(result!=AP_IDENTITY_UNINITIALIZED)return result==AP_IDENTITY_OK?AP_IDENTITY_CONFLICT:result;
  const esp_partition_t *p=partition();if(!p)return AP_IDENTITY_INVALID;
  esp_partition_t rw=*p;strcpy(rw.label,"ap_id_rw");
  esp_err_t e=nvs_flash_init_partition_ptr(&rw);
  if(e!=ESP_OK)return storage_error(e);
  nvs_handle_t handle=0;e=nvs_open_from_partition(rw.label,AP_IDENTITY_NAMESPACE,NVS_READWRITE,&handle);
  if(e==ESP_OK) {
    e=nvs_set_blob(handle,AP_IDENTITY_BLOB_KEY,raw,180);
    if(e==ESP_OK)e=nvs_commit(handle);
    nvs_close(handle);
  }
  result=e==ESP_OK?AP_IDENTITY_OK:storage_error(e);
  if(nvs_flash_deinit_partition(rw.label)!=ESP_OK)result=AP_IDENTITY_IO_ERROR;
  return result;
}
static const ap_identity_io_t io={.read=read_identity,.write_once=write_identity};
ap_identity_result_t ap_identity_load(void) {
  uint8_t factory[6];
  if(esp_efuse_mac_get_default(factory)!=ESP_OK){
    (void)ap_identity_core_load(NULL,NULL);return AP_IDENTITY_IO_ERROR;
  }
  return ap_identity_core_load(&io,factory);
}
ap_identity_result_t ap_identity_provision(const ap_identity_registration_t *r) {
  uint8_t factory[6];
  if(esp_efuse_mac_get_default(factory)!=ESP_OK)return AP_IDENTITY_IO_ERROR;
  return ap_identity_core_provision(&io,factory,r);
}
