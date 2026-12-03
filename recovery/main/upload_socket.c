#include "upload_socket.h"
#ifdef ESP_PLATFORM
#include "lwip/sockets.h"
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <string.h>

enum { POLL_STEPS=24, POLL_BYTES=16384, CONNECTION_LIMIT=16 };
static bool again(void) { return errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR; }
static void remember(ap_upload_socket_t *s, ap_upload_io_phase_t phase, int error)
{ if(!s->failure) { s->failure=phase;s->native_error=error; } }
static bool release_fd(ap_upload_socket_t *s,int *fd)
{
    if(*fd<0)return true;
    int value=*fd;*fd=-1;
    /* close owns the fd even on failure. Never replay against a reused fd. */
    if(close(value)==0)return true;
    if(!s->close_error)s->close_error=errno;
    s->close_unknown=true;remember(s,AP_UPLOAD_IO_CLOSE,errno);return false;
}
static bool configure(int fd)
{
    struct timeval timeout={.tv_sec=0,.tv_usec=250000};
    if(setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout))<0)return false;
#ifdef SO_NOSIGPIPE
    int no_signal=1;
    if(setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&no_signal,sizeof(no_signal))<0)return false;
#endif
    int flags=fcntl(fd,F_GETFL,0);
    return flags>=0 && fcntl(fd,F_SETFL,flags|O_NONBLOCK)==0;
}
static bool drop_client(ap_upload_socket_t *s)
{
    if(s->client>=0)ap_upload_detach(s->protocol);
    s->tx_bytes=s->tx_sent=0;
    return release_fd(s,&s->client);
}
ap_upload_socket_outcome_t ap_upload_socket_close(ap_upload_socket_t *s)
{
    if(!s || !s->initialized)return AP_UPLOAD_SOCKET_FAILED;
    s->live=false;
    drop_client(s);release_fd(s,&s->listener);
    if(s->protocol->state==AP_UPLOAD_STATE_DONE)return AP_UPLOAD_SOCKET_INSTALLED;
    return s->failure || s->close_unknown || s->protocol->state==AP_UPLOAD_STATE_FAILED?AP_UPLOAD_SOCKET_FAILED:AP_UPLOAD_SOCKET_STOPPED;
}
bool ap_upload_socket_open(ap_upload_socket_t *s,ap_upload_session_t *protocol,
                           uint64_t now,const ap_upload_socket_limits_t *limits,
                           const char *address,uint16_t port)
{
    if(!s || !protocol || !limits || !address || s->live || s->close_unknown || protocol->attached ||
       !protocol->boot_nonce || !limits->accept_ms || !limits->idle_ms || !limits->session_ms || !limits->done_drain_ms ||
       limits->accept_ms>90000 || limits->idle_ms>30000 || limits->session_ms>300000 || limits->done_drain_ms>5000 ||
       limits->accept_ms>limits->session_ms || limits->idle_ms>limits->session_ms)return false;
    bool target=!strcmp(address,"192.168.4.1") && port==AP_UPLOAD_TCP_PORT;
#ifdef AP_UPLOAD_SOCKET_HOST_TEST
    target=target || (!strcmp(address,"127.0.0.1") && port==0);
#endif
    if(!target)return false;
    *s=(ap_upload_socket_t){.listener=-1,.client=-1,.initialized=true,.protocol=protocol,.limits=*limits,
                            .started_ms=now,.activity_ms=now,.last_ms=now};
    s->listener=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
    if(s->listener<0) { remember(s,AP_UPLOAD_IO_OPEN,errno);return false; }
    if(!configure(s->listener)) { remember(s,AP_UPLOAD_IO_OPTIONS,errno);goto failed; }
    struct sockaddr_in endpoint={.sin_family=AF_INET,.sin_port=htons(port)};
    if(inet_pton(AF_INET,address,&endpoint.sin_addr)!=1) { remember(s,AP_UPLOAD_IO_BIND,EINVAL);goto failed; }
    if(bind(s->listener,(struct sockaddr *)&endpoint,sizeof(endpoint))<0) { remember(s,AP_UPLOAD_IO_BIND,errno);goto failed; }
    /* One active owner; a two-entry kernel backlog tolerates a phone closing a
     * probe and immediately connecting again before the worker's next poll. */
    if(listen(s->listener,2)<0) { remember(s,AP_UPLOAD_IO_LISTEN,errno);goto failed; }
    s->live=true;return true;
failed:
    ap_upload_socket_close(s);return false;
}
static bool queue_reply(void *context,const uint8_t *bytes,size_t count)
{
    ap_upload_socket_t *s=context;
    if(s->tx_bytes || count!=sizeof(s->tx))return false;
    memcpy(s->tx,bytes,count);s->tx_bytes=count;s->tx_sent=0;return true;
}
ap_upload_socket_outcome_t ap_upload_socket_poll(ap_upload_socket_t *s,uint64_t now,bool stop)
{
    if(!s || !s->initialized)return AP_UPLOAD_SOCKET_FAILED;
    if(!s->live)return ap_upload_socket_close(s);
    if(now<s->last_ms) { remember(s,AP_UPLOAD_IO_DEADLINE,0);return ap_upload_socket_close(s); }
    s->last_ms=now;
    if(stop) { s->stopping=true;return ap_upload_socket_close(s); }
    if(s->protocol->state==AP_UPLOAD_STATE_DONE && !s->completed && !s->tx_bytes) { s->completed=true;s->completed_ms=now; }
    if(s->completed && now-s->completed_ms>=s->limits.done_drain_ms)return ap_upload_socket_close(s);
    if(now-s->started_ms>=s->limits.session_ms) { remember(s,AP_UPLOAD_IO_DEADLINE,0);return ap_upload_socket_close(s); }
    if(!s->protocol->attempted && now-s->started_ms>=s->limits.accept_ms) { remember(s,AP_UPLOAD_IO_IDLE,0);return ap_upload_socket_close(s); }
    if(s->client>=0 && now-s->activity_ms>=s->limits.idle_ms) { remember(s,AP_UPLOAD_IO_IDLE,0);return ap_upload_socket_close(s); }
    size_t budget=POLL_BYTES;
    for(unsigned step=0;step<POLL_STEPS && budget;step++) {
        if(s->client<0) {
            int fd=accept(s->listener,NULL,NULL);
            if(fd<0) { if(again())return AP_UPLOAD_SOCKET_RUNNING;remember(s,AP_UPLOAD_IO_ACCEPT,errno);return ap_upload_socket_close(s); }
            s->client=fd;
            if(++s->accepted>CONNECTION_LIMIT) { remember(s,AP_UPLOAD_IO_PROTOCOL,0);return ap_upload_socket_close(s); }
            if(!configure(fd)) {
                remember(s,AP_UPLOAD_IO_OPTIONS,errno);return ap_upload_socket_close(s);
            }
            if(!ap_upload_attach(s->protocol)) { remember(s,AP_UPLOAD_IO_PROTOCOL,0);return ap_upload_socket_close(s); }
            s->activity_ms=now;
        }
        if(s->tx_bytes) {
            size_t want=s->tx_bytes-s->tx_sent;if(want>budget)want=budget;
            int flags=0;
#ifdef MSG_NOSIGNAL
            flags=MSG_NOSIGNAL;
#endif
            ssize_t count=send(s->client,s->tx+s->tx_sent,want,flags);
            if(count<0 && again())return AP_UPLOAD_SOCKET_RUNNING;
            if(count<=0) { remember(s,AP_UPLOAD_IO_WRITE,count<0?errno:0);return ap_upload_socket_close(s); }
            s->tx_sent+=(size_t)count;budget-=(size_t)count;s->activity_ms=now;
            if(s->tx_sent==s->tx_bytes)s->tx_sent=s->tx_bytes=0;
            if(!s->tx_bytes && s->reject_after_reply)return ap_upload_socket_close(s);
            if(!s->tx_bytes && s->protocol->state==AP_UPLOAD_STATE_DONE && !s->completed)return AP_UPLOAD_SOCKET_RUNNING;
            continue;
        }
        /* Read only the remainder of this frame. A glued next request stays
         * in the kernel until the prior response is sent, without an RX queue. */
        size_t want=s->protocol->expected-s->protocol->used;
        if(want>sizeof(s->rx))want=sizeof(s->rx);
        if(want>budget)want=budget;
        ssize_t count=recv(s->client,s->rx,want,0);
        if(count<0 && again())return AP_UPLOAD_SOCKET_RUNNING;
        if(count<=0) {
            if(count<0)remember(s,AP_UPLOAD_IO_READ,errno);
            bool attempted=s->protocol->attempted;
            if(!drop_client(s) || count<0)return ap_upload_socket_close(s);
            if(s->protocol->state==AP_UPLOAD_STATE_DONE)continue;
            if(attempted)return ap_upload_socket_close(s);
            continue; /* Innocent pre-handshake connect/close may retry. */
        }
        budget-=(size_t)count;s->activity_ms=now;
        if(!ap_upload_feed(s->protocol,s->rx,(size_t)count,queue_reply,s)) {
            remember(s,AP_UPLOAD_IO_PROTOCOL,0);
            if(!s->tx_bytes)return ap_upload_socket_close(s);
            s->reject_after_reply=true;
        }
        if(s->protocol->state==AP_UPLOAD_STATE_FAILED)s->reject_after_reply=true;
    }
    return AP_UPLOAD_SOCKET_RUNNING;
}
