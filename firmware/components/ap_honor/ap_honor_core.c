#include "ap_honor_core.h"
#include "ap_honor_signature.h"
#include <string.h>
static uint32_t le32(const uint8_t *p){return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static uint64_t le64(const uint8_t *p){return le32(p)|(uint64_t)le32(p+4)<<32;}
static void put32(uint8_t *p,uint32_t n){for(unsigned i=0;i<4;i++)p[i]=(uint8_t)(n>>(8*i));}
static uint32_t crc(const uint8_t *p,size_t n){uint32_t c=~0u;while(n--){c^=*p++;for(unsigned i=0;i<8;i++)c=c&1?(c>>1)^0xedb88320u:c>>1;}return ~c;}
static int digit(char c){return c>='A'&&c<='Z'?c-'A':c>='a'&&c<='z'?c-'a'+26:c>='0'&&c<='9'?c-'0'+52:c=='-'?62:c=='_'?63:-1;}
static bool unbase64(const char *text,size_t n,uint8_t raw[112],size_t *len){
  if(!text||n<46||n>150||n%4==1)return false;
  uint32_t acc=0;unsigned bits=0;*len=0;
  for(size_t i=0;i<n;i++){int d=digit(text[i]);if(d<0)return false;acc=(acc<<6)|(unsigned)d;bits+=6;
    if(bits>=8){bits-=8;if(*len==112)return false;raw[(*len)++]=(uint8_t)(acc>>bits);}}
  return *len>=34&&(!bits||!(acc&((1u<<bits)-1)));
}
static int hex(char c){return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1;}
static bool tag_decode(const char *text,size_t n,uint8_t out[64]){
  if(!text||n!=128)return false;
  for(unsigned i=0;i<64;i++){int a=hex(text[2*i]),b=hex(text[2*i+1]);if(a<0||b<0)return false;out[i]=(uint8_t)(a*16+b);}return true;
}
static ap_honor_result_t authenticated(const uint8_t *raw,size_t n,const uint8_t tag[64],
    const ap_honor_trust_t *trust,
    const char *fontset,ap_honor_validate_fn validate,bool historical,ap_honor_value_t *v){
  if(!trust||!trust->root.key_id||trust->root.point[0]!=4)return AP_HONOR_UNSUPPORTED;
  if(!ap_honor_signature_verify(raw,n,tag,trust->root.key_id,trust->root.point,trust->card))return AP_HONOR_AUTH_REJECTED;
  unsigned f=raw[30];if(f<1||f>32||32u+f>=n)return AP_HONOR_INVALID_REQUEST;
  unsigned g=raw[31+f];if(g<1||g>48||32u+f+g!=n)return AP_HONOR_INVALID_REQUEST;
  for(unsigned i=0;i<f;i++){char c=(char)raw[31+i];if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='.'))return AP_HONOR_INVALID_REQUEST;}
  memset(v,0,sizeof(*v));v->revision=le64(raw+14);v->number=le64(raw+22);
  memcpy(v->fontset,raw+31,f);memcpy(v->group,raw+32+f,g);
  /* UI owns strict UTF-8/control/glyph/16-unit and actual ink width checks. */
  if(memchr(v->group,0,g))return AP_HONOR_INVALID_REQUEST;
  if(!historical&&(!fontset||strcmp(fontset,v->fontset)||!validate||!validate(v->group,v->number)))return AP_HONOR_UNSUPPORTED;
  return AP_HONOR_OK;
}
static ap_honor_result_t read_blob(ap_honor_state_t *out,const ap_honor_io_t *io,
    const ap_honor_trust_t *trust,const char *fontset,ap_honor_validate_fn validate){
  if(!out||!io||!io->read)return AP_HONOR_STORAGE_FAILURE;
  memset(out,0,sizeof(*out));
  if(!trust||!trust->root.key_id||trust->root.point[0]!=4)return AP_HONOR_UNSUPPORTED;
  size_t n=192;ap_honor_io_result_t r=io->read(io->ctx,out->blob,&n);
  if(r==AP_HONOR_IO_ABSENT){out->available=true;return AP_HONOR_OK;}
  if(r!=AP_HONOR_IO_OK||n!=192)return AP_HONOR_STORAGE_FAILURE;
  const uint8_t *b=out->blob;unsigned bytes=b[6];
  if(memcmp(b,"AHN2",4)||b[4]!=2||b[5]||bytes<34||bytes>112||b[7]||
     le32(b+184)!=crc(b,184)||le32(b+188))return AP_HONOR_STORAGE_FAILURE;
  for(unsigned i=8+bytes;i<120;i++)if(b[i])return AP_HONOR_STORAGE_FAILURE;
  ap_honor_result_t result=authenticated(b+8,bytes,b+120,trust,fontset,validate,true,&out->value);
  if(result!=AP_HONOR_OK)return result;
  /* r3 extends every r2 display size. Render a verified, stored r2 package
   * while awaiting reissuance for r3. Incoming writes still require r3. */
  bool compatible=fontset&&(!strcmp(fontset,out->value.fontset)||
    (!strcmp(fontset,"ap-noto-sc-2.004-r3")&&!strcmp(out->value.fontset,"ap-noto-sc-2.004-r2")));
  out->present=true;out->available=compatible&&validate&&validate(out->value.group,out->value.number);
  return out->available?AP_HONOR_OK:AP_HONOR_UNSUPPORTED;
}
ap_honor_result_t ap_honor_core_load(ap_honor_state_t *s,const ap_honor_io_t *io,
    const ap_honor_trust_t *trust,const char *fontset,ap_honor_validate_fn validate){return read_blob(s,io,trust,fontset,validate);}
ap_honor_result_t ap_honor_core_set(ap_honor_state_t *s,const ap_honor_io_t *io,
    const ap_honor_trust_t *trust,const char *fontset,ap_honor_validate_fn validate,const char *payload,size_t payload_len,
    const char *server_tag,size_t tag_len){
  if(!s||!io||!io->write)return AP_HONOR_STORAGE_FAILURE;
  uint8_t blob[192]={0};size_t bytes;
  if(!unbase64(payload,payload_len,blob+8,&bytes)||!tag_decode(server_tag,tag_len,blob+120))return AP_HONOR_INVALID_REQUEST;
  ap_honor_value_t value;ap_honor_result_t result=authenticated(blob+8,bytes,blob+120,trust,fontset,validate,false,&value);
  if(result!=AP_HONOR_OK)return result;
  /* Reload durability before every update. An earlier write may have committed
   * despite an IO error; retry must reconcile that exact version, not regress. */
  ap_honor_state_t durable;
  result=read_blob(&durable,io,trust,fontset,validate);if(result!=AP_HONOR_OK&&!(result==AP_HONOR_UNSUPPORTED&&durable.present))return result;
  memcpy(blob,"AHN2",4);blob[4]=2;blob[6]=(uint8_t)bytes;put32(blob+184,crc(blob,184));
  if(durable.present){
    if(value.revision<durable.value.revision)return AP_HONOR_STALE;
    if(value.revision==durable.value.revision){
      if(blob[6]!=durable.blob[6]||memcmp(blob+8,durable.blob+8,bytes))return AP_HONOR_CONFLICT;
      *s=durable;return AP_HONOR_OK;
    }
  }
  if(io->write(io->ctx,blob)!=AP_HONOR_IO_OK)return AP_HONOR_STORAGE_FAILURE;
  result=read_blob(&durable,io,trust,fontset,validate);
  if(result!=AP_HONOR_OK||!durable.present||memcmp(blob,durable.blob,192))return AP_HONOR_STORAGE_FAILURE;
  *s=durable;return AP_HONOR_OK;
}
const char *ap_honor_error(ap_honor_result_t r){switch(r){
  case AP_HONOR_OK:return "";case AP_HONOR_INVALID_REQUEST:return "invalid_request";
  case AP_HONOR_AUTH_REJECTED:return "auth_rejected";case AP_HONOR_CREDENTIAL_UNAVAILABLE:return "credential_unavailable";
  case AP_HONOR_STALE:return "honor_stale_revision";case AP_HONOR_CONFLICT:return "honor_conflict";
  case AP_HONOR_UNSUPPORTED:return "honor_unsupported";default:return "storage_failure";}}
