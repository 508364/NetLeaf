/* 直接编译 Windows TLS 中继步进函数；仅替换外部 I/O、时钟和槽位。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); exit(1); } } while (0)
typedef int SOCKET;
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR (-1)
#define WSAEWOULDBLOCK 10035
#define WSAEINTR 10004
#define MSG_PEEK 2
#define PR_PROXY_BUF_SZ 64
#define NL_TLS_RELAY_BUF_WIN 64

typedef struct {
    void* pr_tls_nb[1];
    int pr_fd_client[1], pr_fd_upstream[1];
    int pr_tls_pend_off[1], pr_tls_pend_len[1], pr_up_pend_len[1], pr_remain[1];
    char* pr_up_pend[1];
    unsigned char* pr_tls_probe_cli_active;
    long long pr_last_active_ms[1];
    int want, closed, probes;
    char upload[64];
} nl_web_server_t;
typedef struct {
    int (*conn_read)(void*,void*,int);
    int (*conn_write)(void*,const void*,int);
} nl_px_tls_api;
static int reads, writes, sends, received, fail_send, now, client_reads;
static char downstream[100], upstream[100];
static int dn, un;
static int tls_read(void* c,void* buf,int cap) {
    (void)c; CHECK(cap>=8); ++reads;
    if (reads==1) { memcpy(buf,"abcdefgh",8); return 8; }
    if (reads==2) { memcpy(buf,"ijkl",4); return 4; }
    return 0;
}
static int tls_write(void* c,const void* buf,int n) {
    (void)c; ++writes;
    if (writes==1 || writes==4) n=2;
    if (writes==2 || writes==5) return 0;
    CHECK(un+n<100); memcpy(upstream+un,buf,n); un+=n; return n;
}
static int nl_px_tls_contract_get(nl_px_tls_api* api) {
    api->conn_read=tls_read; api->conn_write=tls_write; return 1;
}
static int send(SOCKET fd,const char* buf,int n,int flags) {
    (void)flags; CHECK(fd==1); ++sends;
    if (fail_send || sends==2 || sends==3) return SOCKET_ERROR;
    if (sends==1 || sends==4) n=2;
    CHECK(dn+n<100); memcpy(downstream+dn,buf,n); dn+=n; return n;
}
static int recv(SOCKET fd,char* buf,int n,int flags) {
    if (flags==MSG_PEEK) { CHECK(fd==2); return SOCKET_ERROR; }
    CHECK(fd==1 && n>=6);
    client_reads++;
    if (!received++) { memcpy(buf,"upload",6);return 6; }
    return SOCKET_ERROR;
}
static int WSAGetLastError(void) {return fail_send ? 10054 : WSAEWOULDBLOCK;}
static char* pr_tls_relay_pend_win(nl_web_server_t* s,int i) {(void)i;return s->upload;}
static void pr_tls_set_want(nl_web_server_t* s,int i,int w) {(void)i;s->want=w;}
static void pr_tls_relay_probe_win(nl_web_server_t* s,int i) {(void)i;s->probes++;}
static void pr_tls_relay_probe_cli_win(nl_web_server_t* s,int i) {(void)s;(void)i;}
static void pr_tls_relay_close_win(nl_web_server_t* s,int i) {(void)i;s->closed++;}
static long long pr_pool_now_ms(void) {return now;}
#include "../src/windows/nl_tls_relay_pump.inc.c"

int main(void) {
    nl_web_server_t s={0};s.pr_tls_nb[0]=&s;s.pr_fd_client[0]=1;s.pr_fd_upstream[0]=2;
    memcpy(s.upload,"init",4);s.pr_tls_pend_len[0]=4;
    for(now=1;now<=6;now++) {
        CHECK(!pr_tls_relay_step_win(&s,0) && !s.closed && s.want==2);
        if(now==1) CHECK(!reads && s.pr_tls_pend_off[0]==2);
        if(now>=2 && now<=4) CHECK(reads==1 && dn==2 && s.pr_last_active_ms[0]==2 && !received);
        if(now==5) CHECK(reads==1 && dn==4 && s.pr_remain[0]==4);
    }
    CHECK(!strcmp(downstream,"abcdefghijkl") && dn==12);
    CHECK(!s.pr_up_pend_len[0] && !s.pr_remain[0] && !s.probes);
    CHECK(!pr_tls_relay_step_win(&s,0) && s.want==1 && s.probes==1);
    CHECK(!strcmp(upstream,"initupload") && un==10 && !s.closed);
    unsigned char cli_active = 1;
    s.pr_tls_probe_cli_active = &cli_active;
    int before_reads = client_reads;
    CHECK(!pr_tls_relay_step_win(&s,0) && s.want==1 && client_reads==before_reads);
    cli_active = 0;
    fail_send=1;s.pr_up_pend_len[0]=1;
    CHECK(pr_tls_relay_step_win(&s,0)==1 && s.closed==1 && dn==12);
    free(s.pr_up_pend[0]);
    puts("PASS: TLS WANT, partial send, repeated backpressure, exact delivery, error cleanup");
    return 0;
}
