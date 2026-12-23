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

/* 内部库源码构建：调用原长名实现体不产生 deprecated 告警 */
#define NL_HTTP_INTERNAL_BUILD
#include "netleaf_http.h"
#include "http/netleaf_http_internal.h"
#include "common/nl_ws_frame.h"

/* 平台无关 TLS 传输适配（tls2/3 握手、core HTTP 服务端 TLS 传输挂载、
 * HTTPS/WSS 同端口封装、TLS 客户端会话辅助） */
#include "http/netleaf_http_tls_common.inc.c"
