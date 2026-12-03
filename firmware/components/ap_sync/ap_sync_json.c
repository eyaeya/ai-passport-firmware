#include "ap_sync_json.h"
#include "ap_contracts.h"
#include <math.h>
#include <string.h>

bool ap_sync_hex(const char *s,size_t n) {
  if(!s||strnlen(s,n+1)!=n)return false;
  for(size_t i=0;i<n;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
  return true;
}
bool ap_sync_request_id(const char *s) {
  if(!s||!*s||strnlen(s,33)>32)return false;
  for(;*s;s++)if(!((*s>='0'&&*s<='9')||(*s>='a'&&*s<='z')||(*s>='A'&&*s<='Z')||*s=='_'||*s=='-'))return false;
  return true;
}
bool ap_sync_number(cJSON *j,const char *k,double lo,double hi,double *out) {
  cJSON *v=cJSON_GetObjectItemCaseSensitive(j,k);
  if(!cJSON_IsNumber(v)||!isfinite(v->valuedouble)||floor(v->valuedouble)!=v->valuedouble||v->valuedouble<lo||v->valuedouble>hi)return false;
  *out=v->valuedouble;return true;
}
const char *ap_sync_hex_member(cJSON *j,const char *k,size_t n) {
  cJSON *v=cJSON_GetObjectItemCaseSensitive(j,k);
  return cJSON_IsString(v)&&ap_sync_hex(v->valuestring,n)?v->valuestring:NULL;
}
bool ap_sync_signed_command(cJSON *j,bool honor,char payload[151],char tag[129]) {
  if(!cJSON_IsObject(j)||!payload||!tag)return false;
  const char *const auth[]={"v","op","request_id","payload","server_tag"};
  const char *const signed_honor[]={"v","op","request_id","payload","signature"};
  cJSON *op=cJSON_GetObjectItemCaseSensitive(j,"op"),*id=cJSON_GetObjectItemCaseSensitive(j,"request_id");double v;
  if(!ap_sync_keys(j,honor?signed_honor:auth,5)||!ap_sync_number(j,"v",2,2,&v)||
      !cJSON_IsString(op)||strcmp(op->valuestring,honor?"honor_set":"cloud_auth_begin")||
      !cJSON_IsString(id)||!ap_sync_request_id(id->valuestring))return false;
  cJSON *body=cJSON_GetObjectItemCaseSensitive(j,"payload");
  size_t signature_length=honor?128:64;
  const char *signature=ap_sync_hex_member(j,honor?"signature":"server_tag",signature_length);
  if(!cJSON_IsString(body)||!signature)return false;
  size_t n=strnlen(body->valuestring,151);if(honor?(n<46||n>150):n!=138)return false;
  for(size_t i=0;i<n;i++){char c=body->valuestring[i];if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'))return false;}
  memcpy(payload,body->valuestring,n+1);memcpy(tag,signature,signature_length+1);return true;
}
bool ap_sync_keys(cJSON *j,const char *const *keys,size_t n) {
  size_t count=0;
  for(cJSON *a=j->child;a;a=a->next){bool known=false;
    for(size_t i=0;i<n;i++)if(!strcmp(a->string,keys[i]))known=true;
    if(!known)return false;
    for(cJSON *b=a->next;b;b=b->next)if(!strcmp(a->string,b->string))return false;
    count++;
  }
  return count==n;
}
static bool valid_utf8(const char *text,size_t n) {
  const uint8_t *p=(const uint8_t *)text;
  for(size_t i=0;i<n;){uint32_t cp=p[i++],min=0;unsigned more=0;
    if(cp<0x80)continue;
    if(cp>=0xc2&&cp<=0xdf){cp&=31;more=1;min=0x80;}
    else if(cp>=0xe0&&cp<=0xef){cp&=15;more=2;min=0x800;}
    else if(cp>=0xf0&&cp<=0xf4){cp&=7;more=3;min=0x10000;}
    else return false;
    if(more>n-i)return false;
    while(more--){uint8_t c=p[i++];if((c&0xc0)!=0x80)return false;cp=(cp<<6)|(c&63);}
    if(cp<min||cp>0x10ffff||(cp>=0xd800&&cp<=0xdfff))return false;
  }return true;
}
/* Reject recursion and embedded NUL before cJSON allocation. UTF-8 and JSON
 * escapes remain legal; decoded field validators enforce their own grammar. */
cJSON *ap_sync_json_parse(const char *p,size_t n) {
  if(!p||!n||n>AP_CONTRACT_REQUEST_MAX_BYTES||!valid_utf8(p,n))return NULL;
  bool quoted=false,escaped=false;int depth=0,arrays=0;
  for(size_t i=0;i<n;i++){unsigned char c=(unsigned char)p[i];
    if(!c)return NULL;
    if(quoted){if(c<32)return NULL;
      if(escaped){if(c=='u'&&i+4<n&&!memcmp(p+i+1,"0000",4))return NULL;escaped=false;}
      else if(c=='\\')escaped=true;
      else if(c=='"')quoted=false;
      continue;}
    if(c=='"')quoted=true;
    else if(c=='{'&&++depth!=1)return NULL;
    else if(c=='}'&&--depth!=0)return NULL;
    else if(c=='['&&(depth!=1||++arrays!=1))return NULL;
    else if(c==']'&&--arrays!=0)return NULL;
  }
  if(quoted||depth||arrays)return NULL;
  const char *end=NULL;
  cJSON *j=cJSON_ParseWithLengthOpts(p,n,&end,false);
  if(!cJSON_IsObject(j)){cJSON_Delete(j);return NULL;}
  while(end<p+n&&(*end==' '||*end=='\t'||*end=='\r'||*end=='\n'))end++;
  if(end!=p+n){cJSON_Delete(j);return NULL;}
  for(cJSON *a=j->child;a;a=a->next)
    for(cJSON *b=a->next;b;b=b->next)if(!strcmp(a->string,b->string)){cJSON_Delete(j);return NULL;}
  return j;
}
int ap_sync_control_append(char *b,size_t *used,const void *data,size_t n,uint64_t now,uint64_t *last) {
  const unsigned char *p=data;
  if(*used&&(now<*last||now-*last>=5000)){*used=0;*last=now;return -1;}
  *last=now;
  if(!n||n>AP_CONTRACT_CONTROL_MAX_BYTES||*used+n>AP_CONTRACT_CONTROL_MAX_BYTES){*used=0;return -1;}
  for(size_t i=0;i<n;i++){
    if(p[i]=='\n'){if(i!=n-1||!*used){*used=0;return -1;}b[*used]=0;*used=0;return 1;}
    if(!p[i]||*used>=AP_CONTRACT_CONTROL_MAX_BYTES-1){*used=0;return -1;}
    b[(*used)++]=(char)p[i];
  }return 0;
}
