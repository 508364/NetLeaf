#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/types.h>
#include <sys/select.h>
#include <sys/time.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>

/*
 * Linux 平台 HTTPS（TLS）传输适配层。
 *
 * 职责边界（修正后）：
 *   - core（netleaf_http_common / netleaf_http_linux）：HTTP/1.1、HTTP/2、
 *     WS 协议状态机与 HTTP 服务端生命周期；
 *   - tls2/tls3：TLS 上下文、握手与加解密原语；
 *   - 本文件 + netleaf_http_tls_common.inc.c：只做 TLS 传输适配（挂到 core
 *     服务端），使 core HTTP 变 HTTPS、core WS 变 WSS。
 */

/* TLS 后端别名（NL_HTTPS_USE_TLS3 切换 tls3 / tls2） */
#include "http/nl_http_tls_backend.h"

/* 平台宏：须在 include internal.h 前定义（与 core HTTP 平台文件一致） */
#define NL_HTTPS_SOCK     int
#define NL_HTTPS_CLOSOBJ(s) close(s)
#define NL_HTTPS_INVALID  (-1)
#define NL_HTTPS_SOCK_VALID(s) ((s) >= 0)
#define NL_HTTP_THREAD    pthread_t
#define NL_HTTP_MUTEX     pthread_mutex_t
#define NL_HTTP_MUTEX_INIT(m)    pthread_mutex_init(m, NULL)
#define NL_HTTP_MUTEX_DESTROY(m) pthread_mutex_destroy(m)
#define NL_HTTP_MUTEX_LOCK(m)    pthread_mutex_lock(m)
#define NL_HTTP_MUTEX_UNLOCK(m)  pthread_mutex_unlock(m)

/* 收发/句柄/字符串宏（供公共 TLS 适配实现抹平平台差异） */
#define NL_HTTPS_TO_INT(s)       (s)                 /* mbedTLS 侧句柄为 int，POSIX 恒等 */
#define NL_HTTPS_STRDUP(s)       strdup(s)
#define NL_HTTPS_SEND(s, b, l)   ((int)send((s), (b), (l), 0))
#define NL_HTTPS_RECV(s, b, l)   ((int)recv((s), (b), (l), 0))

/* HTTP 客户端限时非阻塞连接所需平台原语（供 netleaf_http_tls_common.inc.c 使用） */
static inline int nlh_https_set_nonblock(NL_HTTPS_SOCK s, int on) {
    int fl = fcntl((int)s, F_GETFL, 0);
    if (fl < 0) return -1;
    if (on) fl |= O_NONBLOCK;
    else    fl &= ~O_NONBLOCK;
    return fcntl((int)s, F_SETFL, fl) == 0 ? 0 : -1;
}
static inline int nlh_https_connect_pending(void) {
    return errno == EINPROGRESS || errno == EAGAIN || errno == EWOULDBLOCK;
}
static inline long long nlh_https_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + (long long)(ts.tv_nsec / 1000000);
}
/* 等待可写并以 SO_ERROR 判定连接结果：1=已连上；0=超时；-1=失败 */
static inline int nlh_https_wait_writable(NL_HTTPS_SOCK s, int timeout_ms) {
    if (timeout_ms < 0) timeout_ms = 0;
    fd_set wf;
    FD_ZERO(&wf);
    FD_SET((int)s, &wf);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int pr = select((int)s + 1, NULL, &wf, NULL, &tv);
    if (pr <= 0) return pr == 0 ? 0 : -1;
    int err = 0;
    socklen_t el = sizeof(err);
    if (getsockopt((int)s, SOL_SOCKET, SO_ERROR, &err, &el) != 0) return -1;
    return err == 0 ? 1 : -1;
}
#define NL_HTTPS_SET_NONBLOCK(s, on)  nlh_https_set_nonblock((s), (on))
#define NL_HTTPS_CONNECT_PENDING()    nlh_https_connect_pending()
#define NL_HTTPS_NOW_MS()             nlh_https_now_ms()
#define NL_HTTPS_WAIT_WRITABLE(s, ms) nlh_https_wait_writable((s), (ms))
static inline int nlh_https_wait_readable(NL_HTTPS_SOCK s, int timeout_ms) {
    if (timeout_ms < 0) timeout_ms = 0;
    fd_set rf;
    FD_ZERO(&rf);
    FD_SET((int)s, &rf);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int pr = select((int)s + 1, &rf, NULL, NULL, &tv);
    if (pr <= 0) return pr == 0 ? 0 : -1;
    return 1;
}
#define NL_HTTPS_WAIT_READABLE(s, ms) nlh_https_wait_readable((s), (ms))
static inline int nlh_https_set_io_timeout(NL_HTTPS_SOCK s, int timeout_ms) {
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int rcv = setsockopt((int)s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int snd = setsockopt((int)s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return (rcv == 0 && snd == 0) ? 0 : -1;
}
#define NLH_HTTPS_SET_IO_TIMEOUT(s, ms) nlh_https_set_io_timeout((s), (ms))

/* 内部库源码构建：调用原长名实现体不产生 deprecated 告警 */
#define NL_HTTP_INTERNAL_BUILD
#include "netleaf_http.h"
#include "http/netleaf_http_internal.h"
#include "common/nl_ws_frame.h"

/* 平台无关 TLS 传输适配（tls2/3 握手、core HTTP 服务端 TLS 传输挂载、
 * HTTPS/WSS 同端口封装、TLS 客户端会话辅助） */
#include "http/netleaf_http_tls_common.inc.c"
