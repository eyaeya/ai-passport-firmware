#include "ap_honor_signature.h"
#include <string.h>
#ifdef ESP_PLATFORM
#include "mbedtls/ecdsa.h"
#include "mbedtls/sha256.h"
#else
#include <openssl/evp.h>
#include <openssl/core_names.h>
#include <openssl/param_build.h>
#include <openssl/ecdsa.h>
#endif
static uint32_t le32(const uint8_t *p){return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static bool nonzero(const uint8_t *p){uint8_t n=0;for(unsigned i=0;i<32;i++)n|=p[i];return n!=0;}
static const uint8_t order[32]={0xff,0xff,0xff,0xff,0,0,0,0,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xbc,0xe6,0xfa,0xad,0xa7,0x17,0x9e,0x84,0xf3,0xb9,0xca,0xc2,0xfc,0x63,0x25,0x51};
static const uint8_t half_order[32]={0x7f,0xff,0xff,0xff,0x80,0,0,0,0x7f,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xde,0x73,0x7d,0x56,0xd3,0x8b,0xcf,0x42,0x79,0xdc,0xe5,0x61,0x7e,0x31,0x92,0xa8};
static bool verify(const uint8_t *message,size_t n,const uint8_t sig[64],const uint8_t point[65]){
#ifdef ESP_PLATFORM
  uint8_t hash[32];mbedtls_ecp_group group;mbedtls_ecp_point q;mbedtls_mpi r,s;
  mbedtls_ecp_group_init(&group);mbedtls_ecp_point_init(&q);mbedtls_mpi_init(&r);mbedtls_mpi_init(&s);
  bool ok=mbedtls_sha256(message,n,hash,0)==0&&
    mbedtls_ecp_group_load(&group,MBEDTLS_ECP_DP_SECP256R1)==0&&
    mbedtls_ecp_point_read_binary(&group,&q,point,65)==0&&mbedtls_ecp_check_pubkey(&group,&q)==0&&
    mbedtls_mpi_read_binary(&r,sig,32)==0&&mbedtls_mpi_read_binary(&s,sig+32,32)==0&&
    mbedtls_ecdsa_verify(&group,hash,sizeof(hash),&q,&r,&s)==0;
  mbedtls_mpi_free(&s);mbedtls_mpi_free(&r);mbedtls_ecp_point_free(&q);mbedtls_ecp_group_free(&group);return ok;
#else
  /* Host backend for cross-language vectors; target builds use mbedTLS above. */
  bool ok=false;EVP_PKEY *key=NULL;EVP_PKEY_CTX *ctx=EVP_PKEY_CTX_new_from_name(NULL,"EC",NULL);
  OSSL_PARAM_BLD *builder=OSSL_PARAM_BLD_new();OSSL_PARAM *params=NULL;
  EVP_MD_CTX *md=NULL;ECDSA_SIG *signature=NULL;BIGNUM *r=NULL,*s=NULL;
  unsigned char der[80],*cursor=der;int bytes=0;
  if(!ctx||!builder||!OSSL_PARAM_BLD_push_utf8_string(builder,OSSL_PKEY_PARAM_GROUP_NAME,"prime256v1",0)||
      !OSSL_PARAM_BLD_push_octet_string(builder,OSSL_PKEY_PARAM_PUB_KEY,point,65)||
      !(params=OSSL_PARAM_BLD_to_param(builder))||EVP_PKEY_fromdata_init(ctx)<=0||
      EVP_PKEY_fromdata(ctx,&key,EVP_PKEY_PUBLIC_KEY,params)<=0)goto done;
  signature=ECDSA_SIG_new();r=BN_bin2bn(sig,32,NULL);s=BN_bin2bn(sig+32,32,NULL);
  if(!signature||!r||!s||!ECDSA_SIG_set0(signature,r,s))goto done;
  r=s=NULL;bytes=i2d_ECDSA_SIG(signature,&cursor);md=EVP_MD_CTX_new();
  if(bytes<=0||!md)goto done;
  ok=EVP_DigestVerifyInit(md,NULL,EVP_sha256(),NULL,key)==1&&EVP_DigestVerify(md,der,(size_t)bytes,message,n)==1;
done:
  BN_free(r);BN_free(s);ECDSA_SIG_free(signature);EVP_MD_CTX_free(md);EVP_PKEY_free(key);
  OSSL_PARAM_free(params);OSSL_PARAM_BLD_free(builder);EVP_PKEY_CTX_free(ctx);return ok;
#endif
}
bool ap_honor_signature_verify(const uint8_t *raw,size_t n,const uint8_t sig[64],
    uint32_t key_id,const uint8_t point[65],const uint8_t hardware[6]){
  if(!raw||!sig||!point||!hardware||n<34||n>112||!key_id||point[0]!=4||
      memcmp(raw,"APH2",4)||le32(raw+4)!=key_id||memcmp(raw+8,hardware,6))return false;
  /* JS-safe positive revision, fixed-width uint64 honor number (including 0). */
  uint8_t revision=0;for(unsigned i=14;i<22;i++)revision|=raw[i];
  if(!revision||raw[21]||raw[20]>0x1f)return false;
  unsigned f=raw[30];if(f<1||f>32||32u+f>=n)return false;
  unsigned g=raw[31+f];if(g<1||g>48||32u+f+g!=n)return false;
  for(unsigned i=0;i<f;i++){uint8_t c=raw[31+i];if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='.'))return false;}
  if(memchr(raw+32+f,0,g)||!nonzero(sig)||!nonzero(sig+32)||memcmp(sig,order,32)>=0||memcmp(sig+32,half_order,32)>0)return false;
  static const char domain[]="ai-passport:honor:set:v2";
  uint8_t message[sizeof(domain)+112];memcpy(message,domain,sizeof(domain));memcpy(message+sizeof(domain),raw,n);
  /* UTF-8/glyph/font/ink budgets remain the ap_honor/UI validator's job. */
  return verify(message,sizeof(domain)+n,sig,point);
}
