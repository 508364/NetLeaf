#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <strings.h>   /* strcasecmp（keep-alive 判定；Windows MinGW 提供） */

/*
 * Windows 平台 HTTP/1/2 适配层（纯 HTTP，无 TLS）。
 *
 * 设计：纯逻辑函数（解析/hpack/h2 帧/访问器）已抽到平台无关的
 * src/http/netleaf_http_common.c，本文件只保留平台相关部分：
 *   - 平台句柄/线程/锁宏（NL_HTTPS_SOCK / NL_HTTP_THREAD / NL_HTTP_MUTEX / 锁钩子）
 *   - 连接线程与 accept 生命周期（HTTP/1.1、HTTP/2 会话由
 *     netleaf_http_common.c 的共享循环执行）
 *
 * HTTPS/TLS 传输适配在 src/http/netleaf_http_tls_windows.c（独立 CMake 目标
 * netleaf_https，链接 netleaf_tls3/tls2）；通过 nl_http_server_attach_tls
 * 把 TLS 传输挂到本文件的服务端，协议会话仍在 core。
 * 原 H3 / QUIC 代码已随 QUIC/HTTP3 功能一并迁出主库（见 src/quic 扩展）。
 */

/* 平台句柄/线程/锁宏：须在本头 include 前定义，供公共结构体使用。
 * Winsock SOCKET 为 uint32_t，TLS API 用 int 传句柄，经宏做双向转换。 */
#define NL_HTTPS_SOCK     SOCKET
#define NL_HTTPS_CLOSOBJ(s) closesocket(s)
#define NL_HTTPS_INVALID  INVALID_SOCKET
#define NL_HTTPS_SOCK_VALID(s) ((s) != INVALID_SOCKET)
#define NL_HTTPS_TO_INT(s)     ((int)(s))
#define NL_HTTPS_FROM_INT(i)   ((SOCKET)(i))
#define NL_HTTP_THREAD    HANDLE
#define NL_HTTP_MUTEX     CRITICAL_SECTION
#define NL_HTTP_MUTEX_INIT(m)    InitializeCriticalSection(m)
#define NL_HTTP_MUTEX_DESTROY(m) DeleteCriticalSection(m)
#define NL_HTTP_MUTEX_LOCK(m)    EnterCriticalSection(m)
#define NL_HTTP_MUTEX_UNLOCK(m)  LeaveCriticalSection(m)

/* 内部库源码构建：调用原长名实现体不产生 deprecated 告警 */
#define NL_HTTP_INTERNAL_BUILD
#include "netleaf_http.h"
#include "netleaf_optimize.h"
#include "http/netleaf_http_internal.h"

void nl_log_info(const char* format, ...);   /* netleaf core（src/common/nl_logsys.c） */

/* 客户端句柄（HTTP-only 构建中不使用 TLS，保留占位结构） */
struct nl_http_client {
    int unused;
};

/* ============================================================
 * 连接线程：明文 socket / TLS 会话统一走 core 协议会话循环
 *
 * TLS 由 netleaf_https 扩展提供传输回调（tls2/3），本文件只负责 accept
 * 与线程生命周期；HTTP/1.1、HTTP/2 协议状态机在 netleaf_http_common。
 * ============================================================ */
typedef struct {
    SOCKET client_fd;
    nl_http_handler handler;
    void* user_data;
    nl_http_ws_on_message_fn ws_on_message;
    nl_http_ws_on_close_fn ws_on_close;
    void* ws_user_data;
    int offer_h2;
    const nl_http_tls_ops_t* tls_ops;
    void* tls_ctx;
    void* tls_conn;
} http_conn_args_t;

/* 明文传输回调：ctx 指向会话内保持有效的 SOCKET。 */
static long nlh_plain_recv_cb(void* ctx, char* buf, size_t len) {
    return (long)recv(*(SOCKET*)ctx, buf, (int)len, 0);
}

static int nlh_plain_write_cb(void* ctx, const char* data, size_t len) {
    SOCKET s = *(SOCKET*)ctx;
    size_t off = 0;
    while (off < len) {
        int n = send(s, data + off, (int)(len - off), 0);
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static long http_tls_recv_cb(void* ctx, char* buf, size_t len) {
    http_conn_args_t* a = (http_conn_args_t*)ctx;
    return a->tls_ops->recv(a->tls_conn, buf, len);
}

static int http_tls_write_cb(void* ctx, const char* data, size_t len) {
    http_conn_args_t* a = (http_conn_args_t*)ctx;
    return a->tls_ops->send(a->tls_conn, data, len);
}

static DWORD WINAPI http_conn_thread(LPVOID arg) {
    http_conn_args_t* a = (http_conn_args_t*)arg;
    int use_h2 = a->offer_h2;
    nl_http_stream_t st;

    if (a->tls_ops && a->tls_ops->accept) {
        const char* alpn = NULL;
        a->tls_conn = a->tls_ops->accept(a->tls_ctx, (intptr_t)a->client_fd,
                                         a->offer_h2, &alpn);
        if (!a->tls_conn) { closesocket(a->client_fd); free(a); return 0; }
        use_h2 = (alpn && strcmp(alpn, "h2") == 0);
        st.ctx = a;
        st.recv = http_tls_recv_cb;
        st.send = http_tls_write_cb;
    } else {
        st.ctx = &a->client_fd;
        st.recv = nlh_plain_recv_cb;
        st.send = nlh_plain_write_cb;
    }

    if (use_h2)
        (void)nl_http_run_h2_session(&st, a->handler, a->user_data,
                                     a->ws_on_message, a->ws_on_close,
                                     a->ws_user_data);
    else
        (void)nl_http_run_h1_session(&st, a->handler, a->user_data,
                                     a->ws_on_message, a->ws_on_close,
                                     a->ws_user_data);

    if (a->tls_conn && a->tls_ops) a->tls_ops->close(a->tls_conn);
    closesocket(a->client_fd);
    free(a);
    return 0;
}

static int http_spawn(nl_http_handler handler, void* user_data,
                      nl_http_ws_on_message_fn ws_on_message,
                      nl_http_ws_on_close_fn ws_on_close, void* ws_user_data,
                      int offer_h2, const nl_http_tls_ops_t* tls_ops,
                      void* tls_ctx, SOCKET client_fd) {
    http_conn_args_t* a = (http_conn_args_t*)calloc(1, sizeof(*a));
    if (!a) { closesocket(client_fd); return -1; }
    a->client_fd = client_fd;
    a->handler = handler;
    a->user_data = user_data;
    a->ws_on_message = ws_on_message;
    a->ws_on_close = ws_on_close;
    a->ws_user_data = ws_user_data;
    a->offer_h2 = offer_h2;
    a->tls_ops = tls_ops;
    a->tls_ctx = tls_ctx;
    HANDLE thread = CreateThread(NULL, 0, http_conn_thread, a, 0, NULL);
    if (!thread) {
        free(a);
        closesocket(client_fd);
        return -1;
    }
    CloseHandle(thread);
    return 0;
}

/* ============================================================
 * H1 / H2 服务端线程 + 生命周期（Win32）
 * ============================================================ */
static DWORD WINAPI server_thread(LPVOID arg) {
    nl_http_server_t* server = (nl_http_server_t*)arg;

    while (server->running) {
        struct sockaddr_in client_addr;
        int client_len = sizeof(client_addr);

        SOCKET client_fd = accept(server->fd, (struct sockaddr*)&client_addr, &client_len);

        if (client_fd != INVALID_SOCKET) {
            if (server->enable_http2 || server->tls_ops) {
                /* H2/TLS 需要：禁用 Nagle，避免帧/响应头被缓冲拖慢 */
                int _nd = 1;
                setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&_nd, sizeof(_nd));
            }
            (void)http_spawn(server->handler, server->user_data,
                             server->ws_on_message, server->ws_on_close,
                             server->ws_user_data,
                             server->enable_http2, server->tls_ops,
                             server->tls_ctx, client_fd);
        } else {
            // accept 失败（socket 耗尽/被中断）时短暂退避，避免 tight loop 空转 100% CPU
            Sleep(10);
        }
    }

    return 0;
}

static DWORD WINAPI http2_server_thread(LPVOID arg) {
    nl_http2_server_t* server = (nl_http2_server_t*)arg;

    while (server->running) {
        struct sockaddr_in client_addr;
        int client_len = sizeof(client_addr);

        SOCKET client_fd = accept(server->fd, (struct sockaddr*)&client_addr, &client_len);

        if (client_fd != INVALID_SOCKET) {
            /* H2 需要：禁用 Nagle，避免帧/响应头被 TCP 缓冲拖慢 */
            int _nd = 1;
            setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&_nd, sizeof(_nd));
            (void)http_spawn(server->handler, server->user_data,
                             NULL, NULL, NULL, 1, NULL, NULL, client_fd);
        } else {
            // accept 失败（socket 耗尽/被中断）时短暂退避，避免 tight loop 空转 100% CPU
            Sleep(10);
        }
    }

    return 0;
}

nl_http_server_t* nl_http_server_create(int port) {
    nl_http_server_t* server = calloc(1, sizeof(nl_http_server_t));
    if (!server) return NULL;

    server->fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server->fd == INVALID_SOCKET) {
        free(server);
        return NULL;
    }

    BOOL opt = TRUE;
    setsockopt(server->fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((u_short)port);

    if (bind(server->fd, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(server->fd);
        free(server);
        return NULL;
    }

    if (listen(server->fd, SOMAXCONN) == SOCKET_ERROR) {
        closesocket(server->fd);
        free(server);
        return NULL;
    }

    server->port = port;
    return server;
}

void nl_http_server_destroy(nl_http_server_t* server) {
    if (!server) return;
    nl_http_server_detach_tls(server);
    if (NL_HTTPS_SOCK_VALID(server->fd)) NL_HTTPS_CLOSOBJ(server->fd);
    free(server);
}

int nl_http_server_start(nl_http_server_t* server) {
    if (!server || server->running) return -1;
    server->running = 1;
    server->thread = CreateThread(NULL, 0, server_thread, server, 0, NULL);
    /* 启动时 INFO 打印监听端口（网络服务端口号展示）；线程创建成功才打 */
    if (server->thread) nl_log_info("HTTP server started on port %d", server->port);
    return server->thread ? 0 : -1;
}

void nl_http_server_stop(nl_http_server_t* server) {
    if (!server || !server->running) return;
    server->running = 0;
    if (NL_HTTPS_SOCK_VALID(server->fd)) {
        NL_HTTPS_CLOSOBJ(server->fd);
        server->fd = NL_HTTPS_INVALID;
    }
    if (server->thread) {
        WaitForSingleObject(server->thread, INFINITE);
        CloseHandle(server->thread);
    }
}

void nl_http_server_set_handler(nl_http_server_t* server, nl_http_handler handler, void* user_data) {
    if (!server) return;
    server->handler = handler;
    server->user_data = user_data;
}

int nl_http_server_attach_tls(nl_http_server_t* server,
                              const nl_http_tls_ops_t* ops, void* ctx) {
    if (!server || server->running) return -1;
    if (server->tls_ops && server->tls_ops->ctx_free && server->tls_ctx)
        server->tls_ops->ctx_free(server->tls_ctx);
    server->tls_ops = ops;
    server->tls_ctx = ops ? ctx : NULL;
    return 0;
}

void nl_http_server_detach_tls(nl_http_server_t* server) {
    if (!server) return;
    if (server->tls_ops && server->tls_ops->ctx_free && server->tls_ctx)
        server->tls_ops->ctx_free(server->tls_ctx);
    server->tls_ops = NULL;
    server->tls_ctx = NULL;
}

void nl_http_server_set_ws_handler(nl_http_server_t* server,
                                     nl_http_ws_on_message_fn on_message,
                                     nl_http_ws_on_close_fn on_close,
                                     void* user_data) {
    if (!server) return;
    server->ws_on_message = on_message;
    server->ws_on_close = on_close;
    server->ws_user_data = user_data;
}

void nl_http_server_enable_http2(nl_http_server_t* server, int enable) {
    if (server) server->enable_http2 = enable;
}

nl_http2_server_t* nl_http2_server_create(int port) {
    nl_http2_server_t* server = calloc(1, sizeof(nl_http2_server_t));
    if (!server) return NULL;

    server->fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server->fd == INVALID_SOCKET) {
        free(server);
        return NULL;
    }

    BOOL opt = TRUE;
    setsockopt(server->fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((u_short)port);

    if (bind(server->fd, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(server->fd);
        free(server);
        return NULL;
    }

    if (listen(server->fd, SOMAXCONN) == SOCKET_ERROR) {
        closesocket(server->fd);
        free(server);
        return NULL;
    }

    server->port = port;
    return server;
}

void nl_http2_server_destroy(nl_http2_server_t* server) {
    if (!server) return;
    if (NL_HTTPS_SOCK_VALID(server->fd)) NL_HTTPS_CLOSOBJ(server->fd);
    free(server);
}

int nl_http2_server_start(nl_http2_server_t* server) {
    if (!server || server->running) return -1;
    server->running = 1;
    server->thread = CreateThread(NULL, 0, http2_server_thread, server, 0, NULL);
    /* 启动时 INFO 打印监听端口（网络服务端口号展示）；线程创建成功才打 */
    if (server->thread) nl_log_info("HTTP/2 server started on port %d", server->port);
    return server->thread ? 0 : -1;
}

void nl_http2_server_stop(nl_http2_server_t* server) {
    if (!server || !server->running) return;
    server->running = 0;
    if (NL_HTTPS_SOCK_VALID(server->fd)) {
        NL_HTTPS_CLOSOBJ(server->fd);
        server->fd = NL_HTTPS_INVALID;
    }
    if (server->thread) {
        WaitForSingleObject(server->thread, INFINITE);
        CloseHandle(server->thread);
    }
}

void nl_http2_server_set_handler(nl_http2_server_t* server, nl_http_handler handler, void* user_data) {
    if (!server) return;
    server->handler = handler;
    server->user_data = user_data;
}

/* ============================================================
 * HTTPS（TLS）已拆到 src/http/netleaf_http_tls_windows.c，由独立
 * CMake 目标 netleaf_https 编译并链接 netleaf_tls3/tls2。
 * 本文件（netleaf_http 库）不再包含 TLS API。
 *
 * 原 H3 / QUIC 服务端已随 QUIC/HTTP3 代码一并迁出主库（见 src/quic 扩展）。
 * ============================================================ */
