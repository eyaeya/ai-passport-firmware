#include "ap_identity_internal.h"
#include "ap_contracts.h"
#include <stdbool.h>
#include <string.h>

#define SAFE_MAX UINT64_C(9007199254740991)
_Static_assert(AP_CONTRACT_APC1_BYTES == 103u, "shared APC1 size drift");
static struct { ap_identity_state_t state; uint8_t key[32], card[6];
  uint32_t version; char registration[97]; } identity;
void ap_identity_zero(void *p, size_t n) { volatile uint8_t *v = p; while (n--) *v++ = 0; }
static bool equal(const uint8_t *a, const uint8_t *b, size_t n) {
  volatile unsigned difference = 0;
  for (size_t i = 0; i < n; ++i) difference |= a[i] ^ b[i];
  return difference == 0;
}
static uint32_t le32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p+4)<<32; }
static void put32(uint8_t *p, uint32_t n) { for (unsigned i=0;i<4;i++) p[i]=(uint8_t)(n>>(8*i)); }
static void put64(uint8_t *p, uint64_t n) { for (unsigned i=0;i<8;i++) p[i]=(uint8_t)(n>>(8*i)); }
static int hex_digit(char c) { return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1; }
static bool unhex(const char *text, size_t n, uint8_t *out) {
  if (!text || n%2) return false;
  for (size_t i=0;i<n/2;i++) {
    int a=hex_digit(text[2*i]), b=hex_digit(text[2*i+1]);
    if (a<0 || b<0) return false;
    out[i]=(uint8_t)(a*16+b);
  }
  return true;
}
static void hex(const uint8_t *bytes, size_t n, char *out) {
  static const char digits[]="0123456789abcdef";
  for (size_t i=0;i<n;i++) { out[2*i]=digits[bytes[i]>>4]; out[2*i+1]=digits[bytes[i]&15]; }
  out[n*2]=0;
}
static size_t registration_length(const char text[97]) {
  for (size_t i=0;i<=96;i++) {
    char c=text[i];
    if (!c) return i;
    if (!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-')) return 0;
  }
  return 0;
}
static bool card_text(const char text[13], uint8_t card[6]) { return text[12]==0 && unhex(text,12,card); }
void ap_identity_forget(void) { ap_identity_zero(&identity,sizeof(identity)); }
ap_identity_info_t ap_identity_info(void) {
  ap_identity_info_t out={.state=identity.state};
  if (identity.state==AP_IDENTITY_STATE_READY) { out.key_version=identity.version; hex(identity.card,6,out.card_id); }
  return out;
}
static ap_identity_result_t decode_blob(const uint8_t *raw, size_t n, const uint8_t factory[6]) {
  uint8_t digest[32];
  if (n!=180 || memcmp(raw,"AIC1",4) || le32(raw+4)!=AP_IDENTITY_SCHEMA ||
      !le32(raw+8) || !equal(raw+12,factory,6) || !raw[18] || raw[18]>96 || raw[19])
    return AP_IDENTITY_INVALID;
  for (unsigned i=20+raw[18];i<116;i++) if (raw[i]) return AP_IDENTITY_INVALID;
  char registration[97]={0}; memcpy(registration,raw+20,raw[18]);
  if (registration_length(registration)!=raw[18]) return AP_IDENTITY_INVALID;
  int err=ap_identity_sha256(raw,148,digest);
  bool valid=err==0 && equal(digest,raw+148,32);
  ap_identity_zero(digest,sizeof(digest));
  if (!valid) return err ? AP_IDENTITY_IO_ERROR : AP_IDENTITY_INVALID;
  memcpy(identity.card,raw+12,6); memcpy(identity.key,raw+116,32);
  memcpy(identity.registration,registration,sizeof(registration));
  identity.version=le32(raw+8); identity.state=AP_IDENTITY_STATE_READY;
  return AP_IDENTITY_OK;
}
ap_identity_result_t ap_identity_core_load(const ap_identity_io_t *io, const uint8_t factory[6]) {
  ap_identity_forget();
  if (!io || !io->read || !factory) { identity.state=AP_IDENTITY_STATE_INVALID; return AP_IDENTITY_INVALID; }
  uint8_t raw[180]={0}; size_t n=sizeof(raw);
  ap_identity_result_t result=io->read(io->context,raw,&n);
  if (result==AP_IDENTITY_OK) result=decode_blob(raw,n,factory);
  ap_identity_zero(raw,sizeof(raw));
  if (result!=AP_IDENTITY_OK && result!=AP_IDENTITY_UNINITIALIZED) {
    ap_identity_forget(); identity.state=AP_IDENTITY_STATE_INVALID;
  }
  return result;
}
ap_identity_result_t ap_identity_core_provision(const ap_identity_io_t *io,
    const uint8_t factory[6], const ap_identity_registration_t *r) {
  if (!io || !io->read || !io->write_once || !factory || !r) return AP_IDENTITY_INVALID;
  uint8_t raw[180]={0}, existing[180]={0}, card[6];
  size_t reglen=registration_length(r->registration_id), length=180;
  ap_identity_result_t result=AP_IDENTITY_INVALID;
  if (!reglen || !r->key_version || !card_text(r->card_id,card) || !equal(card,factory,6)) goto done;
  memcpy(raw,"AIC1",4); put32(raw+4,AP_IDENTITY_SCHEMA); put32(raw+8,r->key_version);
  memcpy(raw+12,card,6); raw[18]=(uint8_t)reglen;
  memcpy(raw+20,r->registration_id,reglen); memcpy(raw+116,r->secret,32);
  if (ap_identity_sha256(raw,148,raw+148)) { result=AP_IDENTITY_IO_ERROR; goto done; }
  result=io->read(io->context,existing,&length);
  if (result==AP_IDENTITY_OK) {
    /* Revalidate schema before comparing; never replace malformed or unknown. */
    ap_identity_forget();
    result=decode_blob(existing,length,factory);
    if (result!=AP_IDENTITY_OK) { identity.state=AP_IDENTITY_STATE_INVALID; goto done; }
    result=equal(existing,raw,180)?AP_IDENTITY_OK:AP_IDENTITY_CONFLICT;
    goto done;
  }
  if (result!=AP_IDENTITY_UNINITIALIZED) {
    ap_identity_forget(); identity.state=AP_IDENTITY_STATE_INVALID; goto done;
  }
  ap_identity_forget();
  result=io->write_once(io->context,raw);
  if (result!=AP_IDENTITY_OK) { identity.state=AP_IDENTITY_STATE_INVALID; goto done; }
  length=sizeof(existing); result=io->read(io->context,existing,&length);
  if (result!=AP_IDENTITY_OK || length!=180 || !equal(existing,raw,180)) {
    result=AP_IDENTITY_IO_ERROR; identity.state=AP_IDENTITY_STATE_INVALID; goto done;
  }
  result=decode_blob(existing,length,factory);
done:
  ap_identity_zero(raw,sizeof(raw)); ap_identity_zero(existing,sizeof(existing));
  return result;
}
static int base64_digit(char c) {
  if(c>='A'&&c<='Z')return c-'A';
  if(c>='a'&&c<='z')return c-'a'+26;
  if(c>='0'&&c<='9')return c-'0'+52;
  return c=='-'?62:c=='_'?63:-1;
}
static bool decode_payload(const char *p,size_t n,uint8_t raw[103]) {
  if(!p||n!=138)return false;
  uint32_t acc=0; unsigned bits=0; size_t at=0;
  for(size_t i=0;i<n;i++) {
    int v=base64_digit(p[i]); if(v<0)return false;
    acc=(acc<<6)|(unsigned)v; bits+=6;
    if(bits>=8) {bits-=8; if(at>=103)return false; raw[at++]=(uint8_t)(acc>>bits);}
  }
  return at==103 && bits==4 && !(acc&15u);
}
static bool valid_challenge(const uint8_t raw[103]) {
  return raw && identity.state==AP_IDENTITY_STATE_READY && !memcmp(raw,"APC1",4) &&
    le32(raw+4)==identity.version && equal(raw+8,identity.card,6) &&
    raw[14]>=1 && raw[14]<=3 && le64(raw+95)>0 && le64(raw+95)<=SAFE_MAX;
}
static ap_identity_result_t mac(const char *domain,size_t domain_len,
    const uint8_t *body,size_t n,uint8_t out[32]) {
  uint8_t message[256];
  if(domain_len+n>sizeof(message))return AP_IDENTITY_INVALID;
  memcpy(message,domain,domain_len);memcpy(message+domain_len,body,n);
  int e=ap_identity_hmac(identity.key,message,domain_len+n,out);
  ap_identity_zero(message,sizeof(message));
  return e?AP_IDENTITY_IO_ERROR:AP_IDENTITY_OK;
}
ap_identity_result_t ap_identity_verify_challenge(const char *payload,size_t n,
    const char *server_tag,size_t tag_n,ap_identity_challenge_t *out) {
  if(out)memset(out,0,sizeof(*out));
  if(identity.state!=AP_IDENTITY_STATE_READY)return AP_IDENTITY_UNINITIALIZED;
  uint8_t raw[103]={0},tag[32]={0},expected[32]={0};
  ap_identity_result_t result=AP_IDENTITY_REJECTED;
  if(!out||tag_n!=64||!unhex(server_tag,64,tag)||!decode_payload(payload,n,raw)||!valid_challenge(raw))goto done;
  static const char domain[]="ai-passport:cloud:challenge:v1";
  result=mac(domain,sizeof(domain),raw,103,expected);
  if(result!=AP_IDENTITY_OK)goto done;
  if(!equal(expected,tag,32)){result=AP_IDENTITY_REJECTED;goto done;}
  memcpy(out->raw,raw,103);out->purpose=raw[14];hex(raw+15,16,out->challenge_id);
  out->expires_at_sec=le64(raw+95);
done:
  ap_identity_zero(raw,sizeof(raw));ap_identity_zero(tag,sizeof(tag));ap_identity_zero(expected,sizeof(expected));
  return result;
}
ap_identity_result_t ap_identity_proof(const uint8_t raw[103],char proof[65]) {
  if(proof)memset(proof,0,65);
  if(!proof||!valid_challenge(raw))return AP_IDENTITY_REJECTED;
  uint8_t digest[32]={0};static const char domain[]="ai-passport:cloud:proof:v1";
  ap_identity_result_t result=mac(domain,sizeof(domain),raw,103,digest);
  if(result==AP_IDENTITY_OK)hex(digest,32,proof);
  ap_identity_zero(digest,sizeof(digest));return result;
}
ap_identity_result_t ap_identity_activation_proof(const ap_identity_activation_t *c,char proof[65]) {
  if(proof)memset(proof,0,65);
  if(!c||!proof||identity.state!=AP_IDENTITY_STATE_READY)return AP_IDENTITY_REJECTED;
  uint8_t body[163]={0},card[6],digest[32]={0};size_t n=registration_length(c->registration_id);
  ap_identity_result_t result=AP_IDENTITY_REJECTED;
  if(!n||strcmp(c->registration_id,identity.registration)||!card_text(c->card_id,card)||
      !equal(card,identity.card,6)||c->key_version!=identity.version||
      !c->expires_at_sec||c->expires_at_sec>SAFE_MAX||c->challenge_id[32]||c->nonce[64])goto done;
  memcpy(body,card,6);put32(body+6,c->key_version);body[10]=(uint8_t)n;
  memcpy(body+11,c->registration_id,n);
  if(!unhex(c->challenge_id,32,body+11+n)||!unhex(c->nonce,64,body+27+n))goto done;
  put64(body+59+n,c->expires_at_sec);
  static const char domain[]="ai-passport:provision:activate:v1";
  result=mac(domain,sizeof(domain),body,67+n,digest);
  if(result==AP_IDENTITY_OK)hex(digest,32,proof);
done:
  ap_identity_zero(body,sizeof(body));ap_identity_zero(digest,sizeof(digest));return result;
}

ap_identity_result_t ap_identity_verify_honor(const uint8_t *raw,size_t n,
                                              const uint8_t tag[32]) {
  if(identity.state!=AP_IDENTITY_STATE_READY)return AP_IDENTITY_UNINITIALIZED;
  if(!raw||!tag||n<34||n>112||memcmp(raw,"APH1",4)||
      le32(raw+4)!=identity.version||!equal(raw+8,identity.card,6)||
      !le64(raw+14)||le64(raw+14)>SAFE_MAX)return AP_IDENTITY_REJECTED;
  uint8_t expected[32]={0};static const char domain[]="ai-passport:honor:set:v1";
  ap_identity_result_t result=mac(domain,sizeof(domain),raw,n,expected);
  if(result==AP_IDENTITY_OK&&!equal(expected,tag,32))result=AP_IDENTITY_REJECTED;
  ap_identity_zero(expected,sizeof(expected));return result;
}
