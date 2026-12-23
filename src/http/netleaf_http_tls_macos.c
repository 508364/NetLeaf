#define _POSIX_C_SOURCE 200809L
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
 * macOS 平台 HTTPS（TLS）传输适配层。
 *
 * 职责边界（修正后）：HTTP/1.1、HTTP/2、WS 协议状态机与 HTTP 服务端
 * 生命周期全部在 core；tls2/tls3 负责 TLS 原语；本文件只提供平台宏并
 * 包含平台无关的 TLS 传输适配实现（netleaf_http_tls_common.inc.c）。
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
#define NL_HTTPS_TO_INT(s)       (s)
#define NL_HTTPS_STRDUP(s)       strdup(s)
#define NL_HTTPS_SEND(s, b, l)   ((int)send((s), (b), (l), 0))
#define NL_HTTPS_RECV(s, b, l)   ((int)recv((s), (b), (l), 0))

/* 内部库源码构建：调用原长名实现体不产生 deprecated 告警 */
#define NL_HTTP_INTERNAL_BUILD
#include "netleaf_http.h"
#include "http/netleaf_http_internal.h"
#include "common/nl_ws_frame.h"

/* 平台无关 TLS 传输适配 */
#include "http/netleaf_http_tls_common.inc.c"
