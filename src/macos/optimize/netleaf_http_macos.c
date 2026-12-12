#define _POSIX_C_SOURCE 200809L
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
#include <strings.h>   /* strcasecmp（keep-alive 判定；消除 C99 隐式声明告警） */

/*
 * macOS 平台 HTTP/1/2/3 纯 HTTP 适配层（netleaf_http 库）。
 *
 * 设计：纯逻辑函数已抽到平台无关的 src/http/netleaf_http_common.c，
 * 本文件只保留平台相关部分（句柄/线程/锁宏、I/O 函数表、平台线程、
 * 生命周期、QUIC 连接 ID RNG）。公共层经 nl_http_io_t 回调
 * 写 h2 帧 / 发 UDP，不直接依赖 POSIX socket/pthread。
 *
 * HTTPS（TLS）已拆到 src/http/netleaf_http_tls_macos.c，由独立 CMake 目标
 * netleaf_https 编译并链接 netleaf_tls3/tls2。本文件（netleaf_http 库）
 * 不再包含 TLS API。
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

/* 仅本文件内可见（public 头只用 opaque 句柄） */
struct nl_http_server {
    NL_HTTPS_SOCK fd;
    int port;
    int running;
    int enable_http2;
    NL_HTTP_THREAD thread;
    nl_http_handler handler;
    void* user_data;
};

/* 纯 HTTP 库：无 TLS 客户端；HTTPS API 由 netleaf_https 库提供。
 * 保留占位结构以维持 nl_http_client_t 的 opaque 句柄定义。 */
struct nl_http_client {
    int unused;
};

/* ============================================================
 * I/O 函数表：TCP 写 h2 帧
 * ============================================================ */
static int io_write_h2_frame(struct nl_http_io* io, nl_http_handle_t handle,
                             const uint8_t* data, size_t len) {
    (void)io;
    /* 阻塞 socket 也可能部分写（POSIX 允许任意短写），循环发完整帧 */
    size_t off = 0;
    while (off < len) {
        ssize_t written = write(handle, data + off, len - off);
        if (written <= 0) return -1;
        off += (size_t)written;
    }
    return (int)len;
}

static struct nl_http_io nl_http_io = {
    .write_h2_frame = io_write_h2_frame,
};

/* ============================================================
 * H1 / H2 客户端线程
 * ============================================================ */
typedef struct {
    int client_fd;
    nl_http_handler handler;
    void* user_data;
} http2_client_args_t;

static void* http2_client_thread(void* arg) {
    http2_client_args_t* args = (http2_client_args_t*)arg;
    int client_fd = args->client_fd;
    nl_http_handler handler = args->handler;
    void* user_data = args->user_data;
    free(args);

    struct nl_http2_connection conn;
    h2_connection_init(&conn, client_fd);
    NL_HTTP_MUTEX_INIT(&conn.mutex);

    char buffer[BUFFER_SIZE];
    ssize_t bytes_read = read(client_fd, buffer, sizeof(buffer));

    if (bytes_read >= 24 && memcmp(buffer, h2_preface, H2_PREFACE_LEN) == 0) {
        conn.preface_sent = 1;
        h2_send_settings(&nl_http_io, client_fd, &conn);

        size_t remaining = bytes_read - H2_PREFACE_LEN;
        if (remaining > 0) {
            h2_process_frame(&nl_http_io, client_fd, &conn,
                             (uint8_t*)buffer + H2_PREFACE_LEN, remaining,
                             handler, user_data);
        }

        while (1) {
            bytes_read = read(client_fd, buffer, sizeof(buffer));
            if (bytes_read <= 0) break;

            size_t offset = 0;
            while (offset < (size_t)bytes_read) {
                if (offset + 9 > (size_t)bytes_read) break;

                struct nl_h2_frame_header header;
                h2_frame_header_read((uint8_t*)buffer + offset, &header);
                if (offset + 9 + header.length > (size_t)bytes_read) break;

                h2_process_frame(&nl_http_io, client_fd, &conn,
                                 (uint8_t*)buffer + offset, 9 + header.length,
                                 handler, user_data);
                offset += 9 + header.length;
            }
        }
    }

    close(client_fd);
    NL_HTTP_MUTEX_DESTROY(&conn.mutex);
    h2_connection_cleanup(&conn);
    return NULL;
}

/* 明文 H1 传输回调：ctx 指向会话内保持有效的 fd。 */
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

typedef struct {
    int client_fd;
    nl_http_server_t* server;
} http1_client_args_t;

static void* http1_client_thread(void* arg) {
    http1_client_args_t* args = (http1_client_args_t*)arg;
    int client_fd = args->client_fd;
    nl_http_server_t* server = args->server;
    free(args);

    /* 取长补短：旧路径（核心库 nl_handle_client）支持 keep-alive 连接复用，
     * 新路径原先"读完即 close"。此处改为 Connection 感知：默认 keep-alive，
     * 请求头显式指定 close 或为 HTTP/1.0 无 keep-alive 时关闭。 */
    int keep_alive = 1;
    while (keep_alive) {
        size_t total = 0;
        /* 读满整个请求（头部 + Content-Length body），与 TLS 会话保持一致 */
        int bc = -1;
        char* buffer = nl_http_read_request_full(nlh_plain_recv_cb, &client_fd,
                                                 nlh_plain_write_cb, &client_fd,
                                                 BUFFER_SIZE, NL_HTTP_MAX_REQUEST,
                                                 &total, &bc);
        if (!buffer || total == 0) { free(buffer); break; }

        /* A7/A8/A9：非法请求（dup-CL 冲突 / chunked / 坏 CL 值）→ 400 关闭。
         * bc 由 read_request_full 内部扫描直接给出，不再重复扫一遍（第214轮）。 */
        if (bc < 0) {
            static const char r400[] = "HTTP/1.1 400 Bad Request\r\n"
                                       "Connection: close\r\nContent-Length: 0\r\n\r\n";
            ssize_t w400 = write(client_fd, r400, sizeof(r400) - 1);
            (void)w400;
            free(buffer);
            break;
        }
        /* 请求体超上限（64MiB）：回 413 关连接，不把截断数据当完整请求（v3.1.0） */
        if (bc == 0) {
            static const char r413[] = "HTTP/1.1 413 Request Entity Too Large\r\n"
                                       "Connection: close\r\nContent-Length: 0\r\n\r\n";
            ssize_t w413 = write(client_fd, r413, sizeof(r413) - 1);
            (void)w413;
            free(buffer);
            break;
        }

        /* req/resp 头值已动态分配（结构体约 9KB）；保留堆分配（v3.1.0） */
        nl_http_request_t* req = (nl_http_request_t*)malloc(sizeof(*req));
        nl_http_response_t* resp = (nl_http_response_t*)malloc(sizeof(*resp));
        if (!req || !resp) { free(req); free(resp); free(buffer); break; }
        /* req 由 nl_http_parse_request 首行统一 memset（12.5KB），此处重复 */
        memset(resp, 0, sizeof(*resp));
        resp->status = 200;
        int parsed = 0;

        int parse_rc = nl_http_parse_request(req, buffer, total);
        if (parse_rc == 0) {
            parsed = 1;
            const char* conn = nl_http_request_get_header(req, "Connection");
            if (conn && strcasecmp(conn, "close") == 0) {
                keep_alive = 0;
            }
            if (req->version == NL_HTTP_VERSION_1_0) {
                const char* ka = nl_http_request_get_header(req, "Keep-Alive");
                if (!ka) keep_alive = 0;
            }

            if (server && server->handler) {
                server->handler(req, resp, server->user_data);
            } else {
                nl_http_response_set_body(resp, "<html><body><h1>Hello, NetLeaf HTTP/1.1!</h1></body></html>", 53);
            }
        } else if (parse_rc == -2) {
            /* 头字段超限：回 431 关连接，不再静默截断（v3.1.0） */
            keep_alive = 0;
            resp->status = 431;
            nl_http_response_set_header(resp, "Connection", "close");
            nl_http_response_set_body(resp, "", 0);
        } else if (parse_rc == -3) {
            /* URI 超过 NL_HTTP_MAX_PATH：回 414 Request-URI Too Long */
            keep_alive = 0;
            resp->status = 414;
            nl_http_response_set_header(resp, "Connection", "close");
            nl_http_response_set_body(resp, "", 0);
        } else {
            /* 请求行格式非法 / 字段超长：回 400。此前该分支缺失，
             * resp->status 停在初值 200，畸形请求会回 200 OK（第4b轮修复）。 */
            keep_alive = 0;
            resp->status = 400;
            nl_http_response_set_header(resp, "Connection", "close");
            nl_http_response_set_body(resp, "", 0);
        }

        char* response_data = NULL;
        size_t response_len = 0;
        if (keep_alive && parsed) nl_http_response_set_header(resp, "Connection", "keep-alive");
        nl_http_generate_response_http1(resp, &response_data, &response_len);

        if (response_data) {
            if (response_len > 0) write(client_fd, response_data, response_len);
            free(response_data);
        }

        /* 文件响应：头部已带 Content-Length，正文在此分块发出 */
        if (resp->file_path) {
            nl_http_stream_file_chunks(resp->file_path, resp->file_size,
                                       nlh_plain_write_cb, &client_fd);
            free(resp->file_path);
            resp->file_path = NULL;
        }
        if (resp->body) free(resp->body);
        nl_http_headers_free(resp->headers, resp->header_count);
        if (req->body) free(req->body);
        nl_http_headers_free(req->headers, req->header_count);
        free(req);
        free(resp);
        free(buffer);
    }

    close(client_fd);
    return NULL;
}

/* ============================================================
 * H1 / H2 服务端线程 + 生命周期
 * ============================================================ */
static void* server_thread(void* arg) {
    nl_http_server_t* server = (nl_http_server_t*)arg;

    while (server->running) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);

        int client_fd = accept(server->fd, (struct sockaddr*)&client_addr, &client_len);

        if (client_fd >= 0) {
            if (server->enable_http2) {
                /* H2 需要：禁用 Nagle，避免帧/响应头被 TCP 缓冲拖慢 */
                int _nd = 1;
                setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &_nd, sizeof(_nd));
                http2_client_args_t* args = malloc(sizeof(http2_client_args_t));
                args->client_fd = client_fd;
                args->handler = server->handler;
                args->user_data = server->user_data;
                pthread_t thread;
                pthread_create(&thread, NULL, http2_client_thread, args);
                pthread_detach(thread);
            } else {
                http1_client_args_t* args = malloc(sizeof(http1_client_args_t));
                args->client_fd = client_fd;
                args->server = server;
                pthread_t thread;
                pthread_create(&thread, NULL, http1_client_thread, args);
                pthread_detach(thread);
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
            http2_client_args_t* args = malloc(sizeof(http2_client_args_t));
            args->client_fd = client_fd;
            args->handler = server->handler;
            args->user_data = server->user_data;

            pthread_t thread;
            pthread_create(&thread, NULL, http2_client_thread, args);
            pthread_detach(thread);
        } else {
            // accept 失败（fd 耗尽 EMFILE/ENFILE、被信号打断）时短暂退避，
            // 避免 tight loop 空转导致 CPU 100%
            usleep(10000);
        }
    }

    return NULL;
}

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
    close(server->fd);
    pthread_join(server->thread, NULL);
}

void nl_http_server_set_handler(nl_http_server_t* server, nl_http_handler handler, void* user_data) {
    if (!server) return;
    server->handler = handler;
    server->user_data = user_data;
}

void nl_http_server_enable_http2(nl_http_server_t* server, int enable) {
    if (server) server->enable_http2 = enable;
}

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
    close(server->fd);
    pthread_join(server->thread, NULL);
}

void nl_http2_server_set_handler(nl_http2_server_t* server, nl_http_handler handler, void* user_data) {
    if (!server) return;
    server->handler = handler;
    server->user_data = user_data;
}

/* ============================================================
 * HTTPS（TLS）已拆到 src/http/netleaf_http_tls_macos.c，由独立 CMake 目标
 * netleaf_https 编译并链接 netleaf_tls3/tls2。本文件（netleaf_http 库）
 * 不再包含 TLS API。
 *
 * 原 H3 / QUIC 服务端已随 QUIC/HTTP3 代码一并迁出主库（见 src/quic 扩展）。
 * ============================================================ */
