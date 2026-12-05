#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wctype.h>

/*
 * Windows 平台 HTTPS（TLS）适配层。
 *
 * 设计（第207轮去重后）：纯逻辑段（客户端收发/请求、TLS 后端宏、
 * H1/H2 会话、连接处理体、注册器、短名转发）已抽到
 * src/http/netleaf_http_tls_common.inc.c（文本 include，三平台共用），
 * 本文件只保留平台专属部分：
 *   - 系统 include 与平台宏（SOCKET/线程/锁/send/recv/strdup）
 *   - 连接线程入口（DWORD WINAPI 签名）与 accept 循环
 *   - nlh_tls_server_create / start / stop（socket 与线程生命周期）
 *
 * CMake 层：netleaf_https 目标仅编译本文件（不链接 netleaf_http），
 * 依赖 nl_http_server_t（由 netleaf_http 提供）与 netleaf_tls3/tls2。
 */

/* TLS 后端别名（NL_HTTPS_USE_TLS3 切换 tls3 / tls2） */
#include "http/nl_http_tls_backend.h"

/* SOCKET -> int 供 TLS API（底层 mbedtls 用 int 句柄） */
#define NL_HTTPS_TO_INT(s)     ((int)(s))

/* 平台句柄/线程/锁宏：须在 include internal.h 前定义（同 netleaf_http_windows.c） */
#define NL_HTTPS_SOCK     SOCKET
#define NL_HTTPS_CLOSOBJ(s) closesocket(s)
#define NL_HTTPS_INVALID  INVALID_SOCKET
#define NL_HTTPS_SOCK_VALID(s) ((s) != INVALID_SOCKET)
#define NL_HTTP_THREAD    HANDLE
#define NL_HTTP_MUTEX     CRITICAL_SECTION
#define NL_HTTP_MUTEX_INIT(m)    InitializeCriticalSection(m)
#define NL_HTTP_MUTEX_DESTROY(m) DeleteCriticalSection(m)
#define NL_HTTP_MUTEX_LOCK(m)    EnterCriticalSection(m)
#define NL_HTTP_MUTEX_UNLOCK(m)  LeaveCriticalSection(m)

/* 收发/字符串宏（供公共实现抹平平台差异；send/recv 长度参数为 int） */
#define NL_HTTPS_STRDUP(s)       _strdup(s)
#define NL_HTTPS_SEND(s, b, l)   send((s), (b), (int)(l), 0)
#define NL_HTTPS_RECV(s, b, l)   recv((s), (b), (int)(l), 0)

/* 内部库源码构建：调用原长名实现体不产生 deprecated 告警 */
#define NL_HTTP_INTERNAL_BUILD
#include "netleaf_http.h"
#include "http/netleaf_http_internal.h"
/* 第206轮 WSS：101 构造与帧解析/构造的公共纯逻辑（internal 符号，
 * 本目标 CMake 自编一份 nl_ws_frame.c，不经 core 导出） */
#include "common/nl_ws_frame.h"
#include "http/nl_http_tls_ws.h"

/* 平台无关实现（三平台共用文本 include） */
#include "http/netleaf_http_tls_common.inc.c"

/* ---- 连接线程入口（DWORD WINAPI 签名；处理体在公共文件） ---- */
static DWORD WINAPI nlh_tls_conn_thread(LPVOID arg) {
    (void)nl_log_set_source_ext("https");   /* 本线程日志行首输出 [https] */
    nlh_tls_conn_args_t* args = (nlh_tls_conn_args_t*)arg;
    NL_HTTPS_SOCK sock = args->sock;
    nlh_tls_server_t* srv = args->srv;
    free(args);

    nlh_tls_conn_process(srv, sock);
    return 0;
}

static DWORD WINAPI nlh_tls_server_thread(LPVOID arg) {
    (void)nl_log_set_source_ext("https");   /* 本线程日志行首输出 [https] */
    nlh_tls_server_t* srv = (nlh_tls_server_t*)arg;

    while (srv->running) {
        struct sockaddr_in client_addr;
        int client_len = sizeof(client_addr);
        SOCKET client_sock = accept(srv->fd, (struct sockaddr*)&client_addr, &client_len);
        if (client_sock != INVALID_SOCKET) {
            /* H2 需要：新连接禁用 Nagle，否则小帧/响应头会被 TCP 缓冲拖慢 */
            int _nd = 1;
            setsockopt(client_sock, IPPROTO_TCP, TCP_NODELAY, (const char*)&_nd, sizeof(_nd));
            nlh_tls_conn_args_t* args = malloc(sizeof(nlh_tls_conn_args_t));
            if (!args) { closesocket(client_sock); continue; }
            args->sock = client_sock;
            args->srv = srv;
            HANDLE th = CreateThread(NULL, 0, nlh_tls_conn_thread, args, 0, NULL);
            if (th) {
                CloseHandle(th);
            } else {
                free(args);
                closesocket(client_sock);
            }
        }
    }
    return 0;
}

nlh_tls_server_t* nlh_tls_server_create(int port, const nl_http_tls_server_cfg_t* cfg) {
    if (!NL_HTTPS_TLS_is_available()) return NULL;
    if (!cfg || !cfg->cert_file || !cfg->key_file) return NULL;

    nlh_tls_server_t* srv = calloc(1, sizeof(nlh_tls_server_t));
    if (!srv) return NULL;

    srv->fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv->fd == INVALID_SOCKET) { free(srv); return NULL; }

    BOOL opt = TRUE;
    setsockopt(srv->fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((u_short)port);

    if (bind(srv->fd, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(srv->fd); free(srv); return NULL;
    }
    if (listen(srv->fd, SOMAXCONN) == SOCKET_ERROR) {
        closesocket(srv->fd); free(srv); return NULL;
    }

    srv->port = port;
    srv->enable_http2 = 1;
    srv->cert_file = _strdup(cfg->cert_file);
    srv->key_file  = _strdup(cfg->key_file);
    srv->key_pass  = cfg->key_pass ? _strdup(cfg->key_pass) : NULL;
    srv->client_auth = cfg->client_auth;
    if (!srv->cert_file || !srv->key_file) {
        nlh_tls_server_destroy(srv);
        return NULL;
    }
    return srv;
}

int nlh_tls_server_start(nlh_tls_server_t* srv) {
    if (!srv || srv->running) return -1;
    srv->running = 1;
    srv->thread = CreateThread(NULL, 0, nlh_tls_server_thread, srv, 0, NULL);
    if (!srv->thread) {
        srv->running = 0;
        return -1;
    }
    return 0;
}

void nlh_tls_server_stop(nlh_tls_server_t* srv) {
    if (!srv || !srv->running) return;
    srv->running = 0;
    NL_HTTPS_CLOSOBJ(srv->fd);
    srv->fd = INVALID_SOCKET;
    WaitForSingleObject(srv->thread, INFINITE);
    CloseHandle(srv->thread);
    srv->thread = NULL;
}
