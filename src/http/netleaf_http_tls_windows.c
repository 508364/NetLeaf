#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wctype.h>

/*
 * Windows 平台 HTTPS（TLS）传输适配层。
 *
 * 职责边界（修正后）：HTTP/1.1、HTTP/2、WS 协议状态机与 HTTP 服务端
 * 生命周期全部在 core；tls2/tls3 负责 TLS 原语；本文件只提供平台宏并
 * 包含平台无关的 TLS 传输适配实现（netleaf_http_tls_common.inc.c）。
 */

/* TLS 后端别名（NL_HTTPS_USE_TLS3 切换 tls3 / tls2） */
#include "http/nl_http_tls_backend.h"

/* 平台宏：须在 include internal.h 前定义（与 core HTTP 平台文件一致） */
#define NL_HTTPS_SOCK     SOCKET
#define NL_HTTPS_CLOSOBJ(s) closesocket(s)
#define NL_HTTPS_INVALID  INVALID_SOCKET
#define NL_HTTPS_SOCK_VALID(s) ((s) != INVALID_SOCKET)
#define NL_HTTPS_TO_INT(s)     ((int)(s))
#define NL_HTTP_THREAD    HANDLE
#define NL_HTTP_MUTEX     CRITICAL_SECTION
#define NL_HTTP_MUTEX_INIT(m)    InitializeCriticalSection(m)
#define NL_HTTP_MUTEX_DESTROY(m) DeleteCriticalSection(m)
#define NL_HTTP_MUTEX_LOCK(m)    EnterCriticalSection(m)
#define NL_HTTP_MUTEX_UNLOCK(m)  LeaveCriticalSection(m)

/* 收发/字符串宏（供公共 TLS 适配实现抹平平台差异；send/recv 长度参数为 int） */
#define NL_HTTPS_STRDUP(s)       _strdup(s)
#define NL_HTTPS_SEND(s, b, l)   send((s), (b), (int)(l), 0)
#define NL_HTTPS_RECV(s, b, l)   recv((s), (b), (int)(l), 0)

/* HTTP 客户端限时非阻塞连接所需平台原语（供 netleaf_http_tls_common.inc.c 使用） */
static inline int nlh_https_set_nonblock(SOCKET s, int on) {
    u_long v = on ? 1 : 0;
    return ioctlsocket(s, FIONBIO, &v) == 0 ? 0 : -1;
}
static inline int nlh_https_connect_pending(void) {
    int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
}
static inline long long nlh_https_now_ms(void) { return (long long)GetTickCount64(); }
static inline int nlh_https_wait_writable(SOCKET s, int timeout_ms) {
    if (timeout_ms < 0) timeout_ms = 0;
    fd_set wf;
    FD_ZERO(&wf);
    FD_SET(s, &wf);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int pr = select(0, NULL, &wf, NULL, &tv);
    if (pr <= 0) return pr == 0 ? 0 : -1;
    int err = 0;
    int el = sizeof(err);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &el) != 0) return -1;
    return err == 0 ? 1 : -1;
}
#define NL_HTTPS_SET_NONBLOCK(s, on)  nlh_https_set_nonblock((s), (on))
#define NL_HTTPS_CONNECT_PENDING()    nlh_https_connect_pending()
#define NL_HTTPS_NOW_MS()             nlh_https_now_ms()
#define NL_HTTPS_WAIT_WRITABLE(s, ms) nlh_https_wait_writable((s), (ms))
static inline int nlh_https_wait_readable(SOCKET s, int timeout_ms) {
    if (timeout_ms < 0) timeout_ms = 0;
    fd_set rf;
    FD_ZERO(&rf);
    FD_SET(s, &rf);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int pr = select(0, &rf, NULL, NULL, &tv);
    if (pr <= 0) return pr == 0 ? 0 : -1;
    return 1;
}
#define NL_HTTPS_WAIT_READABLE(s, ms) nlh_https_wait_readable((s), (ms))
static inline int nlh_https_set_io_timeout(SOCKET s, int timeout_ms) {
    DWORD tv = (DWORD)timeout_ms;
    int rcv = setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    int snd = setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));
    return (rcv == 0 && snd == 0) ? 0 : -1;
}
#define NLH_HTTPS_SET_IO_TIMEOUT(s, ms) nlh_https_set_io_timeout((s), (ms))

/* 内部库源码构建：调用原长名实现体不产生 deprecated 告警 */
#define NL_HTTP_INTERNAL_BUILD
#include "netleaf_http.h"
#include "http/netleaf_http_internal.h"
#include "common/nl_ws_frame.h"

/* 平台无关 TLS 传输适配 */
#include "http/netleaf_http_tls_common.inc.c"
