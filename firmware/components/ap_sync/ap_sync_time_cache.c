#include "ap_sync_time_cache.h"
#include "ap_sync_json.h"
#include "ap_contracts.h"
#include <string.h>
esp_err_t ap_sync_time_apply(ap_sync_time_cache_t *cache,const ap_sync_config_t *config,
    const char *id,int64_t utc_ms,int32_t tz,ap_sync_time_result_t *out){
  if(!cache||!config||!config->set_time||!out||!ap_sync_request_id(id)||utc_ms<0||(uint64_t)utc_ms>AP_CONTRACT_JS_SAFE_MAX||tz< -840||tz>840)return ESP_ERR_INVALID_ARG;
  for(unsigned i=0;i<cache->count;i++)if(!strcmp(cache->entries[i].id,id)){
    if(cache->entries[i].utc_ms!=utc_ms||cache->entries[i].tz!=tz)return ESP_ERR_INVALID_ARG;
    *out=cache->entries[i].result;return ESP_OK;
  }
  if(cache->count>=AP_SYNC_TIME_CACHE_CAPACITY)return ESP_ERR_NO_MEM;
  esp_err_t e=config->set_time(id,utc_ms,tz,out,config->ctx);if(e!=ESP_OK)return e;
  if(!ap_sync_hex(out->boot_id,16)||!out->anchor_seq||out->anchor_monotonic_ms>AP_CONTRACT_JS_SAFE_MAX||out->anchor_utc_ms!=utc_ms||out->tz_offset_min!=tz)return ESP_FAIL;
  unsigned i=cache->count++;strcpy(cache->entries[i].id,id);cache->entries[i].utc_ms=utc_ms;cache->entries[i].tz=tz;cache->entries[i].result=*out;return ESP_OK;
}
