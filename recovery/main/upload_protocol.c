#include "upload_protocol.h"
#include <string.h>

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}
static void put32(uint8_t *p, uint32_t n)
{
    for (unsigned i=0;i<4;i++) p[i]=(uint8_t)(n>>(8*i));
}
static bool nonzero(const uint8_t *p, size_t n)
{
    uint8_t any=0; for(size_t i=0;i<n;i++) any|=p[i]; return any!=0;
}
static void release(ap_upload_session_t *s)
{
    if(s->port_live) { s->port_live=false; s->port.release(s->port.context); }
}
static void failure(ap_upload_session_t *s, ap_upload_fault_t error)
{
    if(!error.error || error.error>AP_UPLOAD_ERROR_CANCELLED) error.error=AP_UPLOAD_ERROR_STORAGE;
    if(error.stage>AP_UPLOAD_MAX_STAGE) error.stage=0;
    s->fault=error; s->state=AP_UPLOAD_STATE_FAILED; release(s);
}
static bool port_ok(ap_upload_session_t *s, ap_upload_fault_t result)
{
    if(result.error || result.native || result.stage>AP_UPLOAD_MAX_STAGE) { failure(s,result); return false; }
    s->fault=result; return true;
}

bool ap_upload_init(ap_upload_session_t *s, const uint8_t card[6], uint32_t nonce,
                    const ap_upload_port_t *port)
{
    if(!s || !card || !nonce || !nonzero(card,6) || !port || !port->start ||
       !port->write || !port->finish || !port->release) return false;
    memset(s,0,sizeof(*s)); s->port=*port; memcpy(s->card,card,6); s->boot_nonce=nonce;
    return true;
}
bool ap_upload_attach(ap_upload_session_t *s)
{
    if(!s || !s->boot_nonce || s->attached) return false;
    s->attached=true; s->poisoned=false; s->used=0; s->sequence=0;
    s->expected=AP_UPLOAD_HEADER_BYTES; return true;
}
void ap_upload_detach(ap_upload_session_t *s)
{
    if(!s || !s->attached) return;
    s->attached=false; s->used=0;
    if(s->state==AP_UPLOAD_STATE_RECEIVING || s->state==AP_UPLOAD_STATE_VERIFYING)
        failure(s,(ap_upload_fault_t){.error=AP_UPLOAD_ERROR_CANCELLED,.stage=s->fault.stage});
}
void ap_upload_status(const ap_upload_session_t *s, uint8_t out[AP_UPLOAD_REPLY_BYTES])
{
    memset(out,0,AP_UPLOAD_REPLY_BYTES);
    out[0]=s->state; out[1]=s->fault.error; out[2]=s->fault.stage;
    put32(out+4,s->received); put32(out+8,s->image.image_bytes);
    put32(out+12,(uint32_t)s->fault.native); memcpy(out+16,s->image.operation,16);
    memcpy(out+32,s->card,6); put32(out+40,s->boot_nonce);
}
static bool header(ap_upload_session_t *s)
{
    const uint8_t *p=s->frame; uint32_t bytes=le32(p+12),seq=le32(p+8);
    if(memcmp(p,AP_UPLOAD_MAGIC,4) || p[4]!=AP_UPLOAD_PROTOCOL || p[6] || p[7] ||
       s->sequence==UINT32_MAX || seq!=s->sequence+1 || bytes>AP_UPLOAD_MAX_PAYLOAD_BYTES) return false;
    bool valid=false;
    switch(p[5]) {
    case AP_UPLOAD_OP_START: valid=bytes==AP_UPLOAD_START_BYTES; break;
    case AP_UPLOAD_OP_DATA: valid=bytes>20 && bytes<=AP_UPLOAD_MAX_PAYLOAD_BYTES; break;
    case AP_UPLOAD_OP_FINISH: case AP_UPLOAD_OP_ABORT: valid=bytes==16; break;
    case AP_UPLOAD_OP_QUERY: valid=bytes==AP_UPLOAD_QUERY_BYTES; break;
    }
    if(valid)s->expected=AP_UPLOAD_HEADER_BYTES+bytes;
    return valid;
}
static uint8_t dispatch(ap_upload_session_t *s)
{
    const uint8_t *p=s->frame+AP_UPLOAD_HEADER_BYTES;
    uint8_t op=s->frame[5]; uint32_t bytes=le32(s->frame+12);
    if(op==AP_UPLOAD_OP_START || op==AP_UPLOAD_OP_QUERY) {
        if(memcmp(s->card,p,6) || le32(p+6)!=s->boot_nonce) return AP_UPLOAD_ERROR_IDENTITY;
        if(!nonzero(p+10,16))return AP_UPLOAD_ERROR_IDENTITY;
        if(op==AP_UPLOAD_OP_QUERY)
            return s->attempted && !memcmp(s->image.operation,p+10,16)?0:AP_UPLOAD_ERROR_STATE;
        uint32_t total=le32(p+26);
        if(total<AP_UPLOAD_MIN_APP_BYTES || total>AP_UPLOAD_MAX_APP_BYTES)return AP_UPLOAD_ERROR_SIZE;
        if(s->attempted) {
            /* A lost START receipt must never erase again, even after failure.
             * Matching START only reports the retained state; differing image,
             * operation or boot identity is rejected. */
            return !memcmp(s->image.operation,p+10,16) && total==s->image.image_bytes &&
                !memcmp(s->image.sha256,p+30,32)?0:AP_UPLOAD_ERROR_STATE;
        }
        memcpy(s->image.operation,p+10,16); memcpy(s->image.sha256,p+30,32); s->image.image_bytes=total;
        s->attempted=true; s->port_live=true; s->state=AP_UPLOAD_STATE_RECEIVING;
        port_ok(s,s->port.start(s->port.context,&s->image)); return 0;
    }
    if(!s->attempted || memcmp(p,s->image.operation,16))return AP_UPLOAD_ERROR_IDENTITY;
    if(op==AP_UPLOAD_OP_ABORT) {
        if(s->state==AP_UPLOAD_STATE_RECEIVING)
            failure(s,(ap_upload_fault_t){.error=AP_UPLOAD_ERROR_CANCELLED,.stage=s->fault.stage});
        return 0;
    }
    if(s->state!=AP_UPLOAD_STATE_RECEIVING)return AP_UPLOAD_ERROR_STATE;
    if(op==AP_UPLOAD_OP_DATA) {
        uint32_t offset=le32(p+16),n=bytes-20;
        if(offset!=s->received)return AP_UPLOAD_ERROR_OFFSET;
        if(n>s->image.image_bytes-s->received)return AP_UPLOAD_ERROR_SIZE;
        if(port_ok(s,s->port.write(s->port.context,offset,p+20,n)))s->received+=n;
        return 0;
    }
    if(s->received!=s->image.image_bytes)return AP_UPLOAD_ERROR_SIZE;
    s->state=AP_UPLOAD_STATE_VERIFYING;
    if(port_ok(s,s->port.finish(s->port.context,&s->image))) {
        s->state=AP_UPLOAD_STATE_DONE; release(s);
    }
    return 0;
}
bool ap_upload_feed(ap_upload_session_t *s, const uint8_t *data, size_t bytes,
                    ap_upload_reply_fn emit, void *context)
{
    if(!s || !s->attached || s->poisoned || !data || !bytes ||
        bytes>AP_UPLOAD_MAX_NATIVE_CHUNK_BYTES || !emit) return false;
    while(bytes) {
        size_t n=s->expected-s->used; if(n>bytes)n=bytes;
        memcpy(s->frame+s->used,data,n); s->used+=n;data+=n;bytes-=n;
        if(s->used==AP_UPLOAD_HEADER_BYTES && s->expected==AP_UPLOAD_HEADER_BYTES) {
            if(!header(s)) { s->poisoned=true; return false; }
        }
        if(s->used==s->expected) {
            uint8_t response[AP_UPLOAD_HEADER_BYTES+AP_UPLOAD_REPLY_BYTES]={0};
            uint8_t error=dispatch(s);
            memcpy(response,s->frame,AP_UPLOAD_HEADER_BYTES);
            response[5]|=AP_UPLOAD_RESPONSE; put32(response+12,AP_UPLOAD_REPLY_BYTES);
            ap_upload_status(s,response+AP_UPLOAD_HEADER_BYTES);
            if(error) { response[AP_UPLOAD_HEADER_BYTES+1]=error; put32(response+AP_UPLOAD_HEADER_BYTES+12,0); }
            s->sequence=le32(s->frame+8);s->used=0;s->expected=AP_UPLOAD_HEADER_BYTES;
            if(!emit(context,response,sizeof(response)) || error) { s->poisoned=true; return false; }
        }
    }
    return true;
}
