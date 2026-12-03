#include "ap_handoff.h"
#include "../../../contracts/flash_layout.h"
#if AP_LAYOUT_HAS_STAGE
#include "ap_recovery_update_esp.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_image_format.h"
#endif
#include "esp_flash.h"
#include "mbedtls/sha256.h"
#include <stdlib.h>
#include <string.h>
static bool read_flash(uint32_t address,void *data,size_t bytes,void *ctx){(void)ctx;return esp_flash_read(NULL,data,address,bytes)==ESP_OK;}
static bool write_flash(uint32_t address,const void *data,size_t bytes,void *ctx){(void)ctx;return esp_flash_write(NULL,data,address,bytes)==ESP_OK;}
static bool erase_flash(uint32_t address,size_t bytes,void *ctx){(void)ctx;return esp_flash_erase_region(NULL,address,bytes)==ESP_OK;}
static bool table_valid(const uint8_t *data,size_t bytes,void *ctx){
  (void)ctx;uint8_t hash[32];
  static const uint8_t expected[32]=AP_LAYOUT_TABLE_SHA_BYTES;
  return bytes==AP_HANDOFF_TABLE_BYTES&&mbedtls_sha256(data,bytes,hash,0)==0&&!memcmp(hash,expected,32);
}
bool ap_handoff_layout_valid_esp(void){
  uint8_t *table=malloc(AP_HANDOFF_TABLE_BYTES);
  if(!table)return false;
  bool valid=read_flash(AP_HANDOFF_TABLE,table,AP_HANDOFF_TABLE_BYTES,NULL)&&table_valid(table,AP_HANDOFF_TABLE_BYTES,NULL);
  free(table);
  return valid;
}
/* The capability is only useful with the installed journal-aware boot hook.
 * Check the known factory boot image before any journal mutation. */
static bool boot_valid(void){
  static const uint8_t expected[32]={0x51,0x5d,0xe8,0x71,0x29,0x07,0xb7,0xf5,0x8c,0x00,0xbc,0xdc,0xab,0x71,0x13,0x9f,0x7f,0x7f,0xfc,0xa9,0xe8,0x84,0x66,0xa1,0x72,0xc9,0x31,0xc8,0x66,0x0c,0x10,0x0f};
  uint8_t block[256],hash[32];mbedtls_sha256_context ctx;mbedtls_sha256_init(&ctx);
  bool ok=mbedtls_sha256_starts(&ctx,0)==0;
  for(uint32_t n=0;ok&&n<21728;n+=sizeof(block)){
    size_t bytes=21728-n<sizeof(block)?21728-n:sizeof(block);
    ok=read_flash(n,block,bytes,NULL)&&mbedtls_sha256_update(&ctx,block,bytes)==0;
  }
  if(ok)ok=mbedtls_sha256_finish(&ctx,hash)==0&&!memcmp(hash,expected,32);
  mbedtls_sha256_free(&ctx);return ok;
}
#if AP_LAYOUT_HAS_STAGE
static bool staged_recovery_descriptor(void){
  const uint32_t first_segment = AP_LAYOUT_RECOVERY_OFFSET + sizeof(esp_image_header_t);
  const uint32_t descriptor = first_segment + sizeof(esp_image_segment_header_t);
  esp_image_header_t header;
  esp_image_segment_header_t segment;
  esp_app_desc_t app;
  static const char role[32] = AP_LAYOUT_SPLIT_RECOVERY_ROLE;
  static const char expected[] = AP_LAYOUT_SPLIT_UPLOAD_DESC;
  char capability[sizeof(expected)];
  return read_flash(AP_LAYOUT_RECOVERY_OFFSET,&header,sizeof(header),NULL) &&
         header.magic==ESP_IMAGE_HEADER_MAGIC && header.chip_id==ESP_CHIP_ID_ESP32C3 && header.hash_appended &&
         read_flash(first_segment,&segment,sizeof(segment),NULL) && segment.data_len>=sizeof(app)+sizeof(capability) &&
         read_flash(descriptor,&app,sizeof(app),NULL) && app.magic_word==ESP_APP_DESC_MAGIC_WORD &&
         !memcmp(app.project_name,role,sizeof(role)) &&
         read_flash(descriptor+sizeof(app),capability,sizeof(capability),NULL) && !memcmp(capability,expected,sizeof(expected));
}

bool ap_handoff_staged_ready_esp(void){
  return ap_handoff_layout_valid_esp() && staged_recovery_descriptor();
}

static bool staged_recovery_verified(void){
  const esp_partition_pos_t position = {.offset=AP_LAYOUT_RECOVERY_OFFSET,.size=AP_LAYOUT_RECOVERY_BYTES};
  esp_image_metadata_t metadata = {0};
  return esp_image_verify(ESP_IMAGE_VERIFY_SILENT,&position,&metadata)==ESP_OK &&
         metadata.start_addr==position.offset && metadata.image.hash_appended;
}
#endif

int ap_handoff_prepare_esp(void){
  if(!boot_valid())return -1;
#if AP_LAYOUT_HAS_STAGE
  if(!ap_handoff_staged_ready_esp() || ap_ru_esp_application_gate()!=AP_RU_OK || !staged_recovery_verified())return -1;
#endif
  uint8_t *scratch=malloc(AP_HANDOFF_TABLE_BYTES);if(!scratch)return -1;
  const ap_handoff_io_t io={read_flash,write_flash,erase_flash,table_valid,NULL};
  int result=ap_handoff_prepare(&io,scratch);free(scratch);return result;
}
