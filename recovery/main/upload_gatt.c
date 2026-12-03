#include "upload_gatt.h"
#include "../../contracts/flash_layout.h"
#include <string.h>
#if AP_LAYOUT_HAS_STAGE
_Static_assert(AP_LAYOUT_INFO_TAG == AP_UPLOAD_STAGED_LAYOUT_TAG, "staged layout wire marker");
#endif
static void put32(uint8_t *p,uint32_t n){for(unsigned i=0;i<4;i++)p[i]=(uint8_t)(n>>(8*i));}
static uint32_t le32(const uint8_t *p){return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
void ap_upload_gatt_info(uint8_t out[40],const uint8_t card[6],uint32_t nonce,uint32_t flash_bytes,bool layout_ok)
{
    static const char hex[]="0123456789abcdef";
    memset(out,0,40);memcpy(out,"AIPR",4);out[4]=AP_UPLOAD_PROTOCOL;
    out[5]=AP_UPLOAD_INFO_FLAGS & (layout_ok?255:253);
    out[6]=(uint8_t)AP_UPLOAD_RECOVERY_VERSION;out[7]=(uint8_t)(AP_UPLOAD_RECOVERY_VERSION>>8);
    put32(out+8,flash_bytes);put32(out+12,0x6bc000);put32(out+16,0x6c0000);put32(out+20,nonce);
    for(unsigned i=0;i<6;i++){out[24+2*i]=(uint8_t)hex[card[i]>>4];out[25+2*i]=(uint8_t)hex[card[i]&15];}
    out[36]=AP_LAYOUT_INFO_TAG;
    if(AP_LAYOUT_HAS_STAGE)out[37]=AP_UPLOAD_STAGED_APP_UPLOAD;
}
bool ap_upload_gatt_command(const uint8_t *p,size_t n,const uint8_t card[6],uint32_t nonce,uint8_t *command)
{
    size_t expected = AP_LAYOUT_HAS_STAGE ? AP_UPLOAD_STAGED_CONTROL_BYTES : AP_UPLOAD_CONTROL_BYTES;
    if(!p||!card||!command||!nonce||n!=expected||
       (AP_LAYOUT_HAS_STAGE && p[AP_UPLOAD_CONTROL_BYTES] != AP_UPLOAD_STAGED_LAYOUT_TAG)||
       (p[0]!=AP_UPLOAD_CONTROL_OPEN&&p[0]!=AP_UPLOAD_CONTROL_STOP)||memcmp(p+1,card,6)||le32(p+7)!=nonce)return false;
    *command=p[0];return true;
}
void ap_upload_gatt_idle(uint8_t out[AP_UPLOAD_REPLY_BYTES],const uint8_t card[6],uint32_t nonce)
{memset(out,0,AP_UPLOAD_REPLY_BYTES);memcpy(out+32,card,6);put32(out+40,nonce);}
void ap_upload_gatt_detail(uint8_t out[AP_UPLOAD_GATT_DETAIL_BYTES],const ap_upload_gatt_detail_t *detail)
{
    memset(out,0,AP_UPLOAD_GATT_DETAIL_BYTES);memcpy(out,AP_UPLOAD_GATT_MAGIC,4);
    out[4]=AP_UPLOAD_GATT_SCHEMA;out[5]=detail->flags;out[6]=detail->io_phase;
    put32(out+8,(uint32_t)detail->io_error);put32(out+12,(uint32_t)detail->socket_close_error);
    put32(out+16,(uint32_t)detail->wifi_error);put32(out+20,(uint32_t)detail->wifi_close_error);
    memcpy(out+24,detail->status,AP_UPLOAD_REPLY_BYTES);
}
