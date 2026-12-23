#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <signal.h>
#include <sys/random.h>
#include <strings.h>   /* strcasecmp（keep-alive 判定；消除 C99 隐式声明告警） */

/*
 * Linux 平台 HTTP/1/2 适配层（纯 HTTP，无 TLS）。
 *
 * 设计：纯逻辑函数已抽到平台无关的 src/http/netleaf_http_common.c，
 * 本文件只保留平台相关部分：
 *  - 平台句柄/线程/锁宏
 *  - 连接线程与 accept 生命周期（HTTP/1.1、HTTP/2 会话循环由
 *    netleaf_http_common.c 的共享实现执行）
 *
 * HTTPS/TLS 专属代码已拆到 src/http/netleaf_http_tls_linux.c，
 * 由独立 CMake 目标 netleaf_https 编译并链接 netleaf_tls3/tls2。
 * 原 H3 / QUIC 代码已随 QUIC/HTTP3 功能一并迁出主库（见 src/quic 扩展）。
 */

/* 平台句柄/线程/锁宏：须在本头 include 前定义，供公共结构体使用 */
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

/* 内部库源码构建：调用原长名实现体不产生 deprecated 告警 */
#define NL_HTTP_INTERNAL_BUILD
#include "netleaf_http.h"
#include "netleaf_optimize.h"
#include "http/netleaf_http_internal.h"

#include <netdb.h>
#include <sys/types.h>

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
    int client_fd;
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

/* 明文传输回调：ctx 指向会话内保持有效的 fd。 */
static long nlh_plain_recv_cb(void* ctx, char* buf, size_t len) {
    return (long)read(*(int*)ctx, buf, len);
}

static int nlh_plain_write_cb(void* ctx, const char* data, size_t len) {
    int fd = *(int*)ctx;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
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

static void* http_conn_thread(void* arg) {
    http_conn_args_t* a = (http_conn_args_t*)arg;
    int use_h2 = a->offer_h2;
    nl_http_stream_t st;

    if (a->tls_ops && a->tls_ops->accept) {
        const char* alpn = NULL;
        a->tls_conn = a->tls_ops->accept(a->tls_ctx, (intptr_t)a->client_fd,
                                         a->offer_h2, &alpn);
        if (!a->tls_conn) { close(a->client_fd); free(a); return NULL; }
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
    close(a->client_fd);
    free(a);
    return NULL;
}

static int http_spawn(nl_http_handler handler, void* user_data,
                      nl_http_ws_on_message_fn ws_on_message,
                      nl_http_ws_on_close_fn ws_on_close, void* ws_user_data,
                      int offer_h2, const nl_http_tls_ops_t* tls_ops,
                      void* tls_ctx, int client_fd) {
    http_conn_args_t* a = (http_conn_args_t*)calloc(1, sizeof(*a));
    if (!a) { close(client_fd); return -1; }
    a->client_fd = client_fd;
    a->handler = handler;
    a->user_data = user_data;
    a->ws_on_message = ws_on_message;
    a->ws_on_close = ws_on_close;
    a->ws_user_data = ws_user_data;
    a->offer_h2 = offer_h2;
    a->tls_ops = tls_ops;
    a->tls_ctx = tls_ctx;
    pthread_t thread;
    if (pthread_create(&thread, NULL, http_conn_thread, a) != 0) {
        free(a);
        close(client_fd);
        return -1;
    }
    pthread_detach(thread);
    return 0;
}

static void* server_thread(void* arg) {
    nl_http_server_t* server = (nl_http_server_t*)arg;

    while (server->running) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);

        int client_fd = accept(server->fd, (struct sockaddr*)&client_addr, &client_len);

        if (client_fd >= 0) {
            if (server->enable_http2 || server->tls_ops) {
                /* H2/TLS 需要：禁用 Nagle，避免帧/响应头被缓冲拖慢 */
                int _nd = 1;
                setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &_nd, sizeof(_nd));
            }
            if (http_spawn(server->handler, server->user_data,
                           server->ws_on_message, server->ws_on_close,
                           server->ws_user_data,
                           server->enable_http2, server->tls_ops,
                           server->tls_ctx, client_fd) != 0) {
                usleep(10000);
                continue;
            }
        } else {
            // accept 失败（fd 耗尽 EMFILE/ENFILE、被信号打断）时短暂退避，
            // 避免 tight loop 空转导致 CPU 100%
            usleep(10000);
        }
    }

    return NULL;
}

static void* http2_server_thread(void* arg) {
    nl_http2_server_t* server = (nl_http2_server_t*)arg;

    while (server->running) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);

        int client_fd = accept(server->fd, (struct sockaddr*)&client_addr, &client_len);

        if (client_fd >= 0) {
            /* H2 需要：禁用 Nagle，避免帧/响应头被 TCP 缓冲拖慢 */
            int _nd = 1;
            setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &_nd, sizeof(_nd));
            (void)http_spawn(server->handler, server->user_data,
                             NULL, NULL, NULL, 1, NULL, NULL, client_fd);
        } else {
            // accept 失败（fd 耗尽 EMFILE/ENFILE、被信号打断）时短暂退避，
            // 避免 tight loop 空转导致 CPU 100%
            usleep(10000);
        }
    }

    return NULL;
}

/* ============================================================
 * H1 生命周期
 * ============================================================ */
nl_http_server_t* nl_http_server_create(int port) {
    nl_http_server_t* server = calloc(1, sizeof(nl_http_server_t));
    if (!server) return NULL;

    server->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server->fd < 0) {
        free(server);
        return NULL;
    }

    int opt = 1;
    setsockopt(server->fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(server->fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(server->fd);
        free(server);
        return NULL;
    }

    if (listen(server->fd, SOMAXCONN) < 0) {
        close(server->fd);
        free(server);
        return NULL;
    }

    server->port = port;
    return server;
}

void nl_http_server_destroy(nl_http_server_t* server) {
    if (!server) return;
    nl_http_server_detach_tls(server);
    if (server->fd >= 0) close(server->fd);
    free(server);
}

int nl_http_server_start(nl_http_server_t* server) {
    if (!server || server->running) return -1;
    server->running = 1;
    int rc = pthread_create(&server->thread, NULL, server_thread, server);
    /* 启动时 INFO 打印监听端口（网络服务端口号展示） */
    if (rc == 0) nl_log_info("HTTP server started on port %d", server->port);
    return rc;
}

void nl_http_server_stop(nl_http_server_t* server) {
    if (!server || !server->running) return;
    server->running = 0;
    /* shutdown 唤醒阻塞在 accept 的线程（POSIX 上仅 close 不保证唤醒），
     * close 后立即置 -1：destroy 会再次 close 同一 fd 号，期间若新 socket
     * 复用了该号，第二次 close 会关掉无关连接。 */
    if (server->fd >= 0) {
        shutdown(server->fd, SHUT_RDWR);
        close(server->fd);
        server->fd = -1;
    }
    pthread_join(server->thread, NULL);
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

/* ============================================================
 * H2 生命周期
 * ============================================================ */
nl_http2_server_t* nl_http2_server_create(int port) {
    nl_http2_server_t* server = calloc(1, sizeof(nl_http2_server_t));
    if (!server) return NULL;

    server->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server->fd < 0) {
        free(server);
        return NULL;
    }

    int opt = 1;
    setsockopt(server->fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(server->fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(server->fd);
        free(server);
        return NULL;
    }

    if (listen(server->fd, SOMAXCONN) < 0) {
        close(server->fd);
        free(server);
        return NULL;
    }

    server->port = port;
    return server;
}

void nl_http2_server_destroy(nl_http2_server_t* server) {
    if (!server) return;
    if (server->fd >= 0) close(server->fd);
    free(server);
}

int nl_http2_server_start(nl_http2_server_t* server) {
    if (!server || server->running) return -1;
    server->running = 1;
    int rc = pthread_create(&server->thread, NULL, http2_server_thread, server);
    /* 启动时 INFO 打印监听端口（网络服务端口号展示） */
    if (rc == 0) nl_log_info("HTTP/2 server started on port %d", server->port);
    return rc;
}

void nl_http2_server_stop(nl_http2_server_t* server) {
    if (!server || !server->running) return;
    server->running = 0;
    /* shutdown 唤醒阻塞 accept；close 后立即置 -1 防双重关闭 */
    if (server->fd >= 0) {
        shutdown(server->fd, SHUT_RDWR);
        close(server->fd);
        server->fd = -1;
    }
    pthread_join(server->thread, NULL);
}

void nl_http2_server_set_handler(nl_http2_server_t* server, nl_http_handler handler, void* user_data) {
    if (!server) return;
    server->handler = handler;
    server->user_data = user_data;
}

/* ============================================================
 * HTTPS（TLS）已拆到 src/http/netleaf_http_tls_linux.c，由独立
 * CMake 目标 netleaf_https 编译并链接 netleaf_tls3/tls2。
 * 本文件（netleaf_http 库）不再包含 TLS API。
 *
 * 原 H3 / QUIC 服务端已随 QUIC/HTTP3 代码一并迁出主库（见 src/quic 扩展）。
 * ============================================================ */
