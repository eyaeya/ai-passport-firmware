#include "ap_identity_internal.h"
#ifdef ESP_PLATFORM
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
int ap_identity_sha256(const uint8_t *p,size_t n,uint8_t out[32]) {
  return mbedtls_sha256(p,n,out,0);
}
int ap_identity_hmac(const uint8_t key[32],const uint8_t *p,size_t n,uint8_t out[32]) {
  return mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),key,32,p,n,out);
}
#else
#include <openssl/evp.h>
#include <openssl/hmac.h>
int ap_identity_sha256(const uint8_t *p,size_t n,uint8_t out[32]) {
  unsigned len=0; return EVP_Digest(p,n,out,&len,EVP_sha256(),NULL)==1&&len==32?0:-1;
}
int ap_identity_hmac(const uint8_t key[32],const uint8_t *p,size_t n,uint8_t out[32]) {
  unsigned len=0; return HMAC(EVP_sha256(),key,32,p,n,out,&len)&&len==32?0:-1;
}
#endif
