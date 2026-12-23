#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* accept4 / MSG_NOSIGNAL */
#endif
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
#include <fcntl.h>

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
#include "common/nl_reactor.h"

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

/* ============================================================
 * 事件驱动传输（明文 HTTP/1.1、h2c 与支持非阻塞传输的 TLS）
 *
 * 监听 fd 与每个连接都注册到 reactor：accept、读写与协议推进都在
 * owner 线程的 reactor 回调中完成，不再为每个连接创建线程。
 * 明文按 enable_http2 选 H1/H2 增量状态机；TLS 在 tls_ops 提供
 * start_nb/handshake_nb/recv_nb/send_nb 时也走本路径（握手完成后
 * 按 ALPN 选 H1/H2），否则回退到每连接线程的阻塞路径。
 * ============================================================ */
typedef struct nl_http_server_ev nl_http_server_ev_t;

typedef struct http_ev_conn {
    struct nl_http_server_ev* ev;
    int fd;
    int is_h2;
    nl_http_h1_conn_t* h1;
    nl_http_h2_conn_t* h2;
    void* tls_conn;        /* 非阻塞 TLS 会话（NULL = 明文） */
    int tls_handshaked;
    struct http_ev_conn* next;
} http_ev_conn_t;

struct nl_http_server_ev {
    nl_reactor_t* r;
    nl_http_server_t* server;
    http_ev_conn_t* conns;
};

static void ev_conn_close(nl_http_server_ev_t* ev, http_ev_conn_t* c) {
    if (!c) return;
    if (ev && ev->r) (void)nl_reactor_del(ev->r, (nl_reactor_fd_t)c->fd);
    if (ev) {
        http_ev_conn_t** pp = &ev->conns;
        while (*pp && *pp != c) pp = &(*pp)->next;
        if (*pp) *pp = c->next;
    }
    /* 先释放协议状态机（其中 WS on_close 在此触发），再销毁 TLS 会话与
     * 底层 socket：保证客户端收到回帧 / close_notify / EOF 时 on_close
     * 必已执行，消除回调计数与对端观察之间的竞争。 */
    if (c->h1) nl_http_h1_conn_free(c->h1);
    if (c->h2) nl_http_h2_conn_free(c->h2);
    if (c->tls_conn && ev && ev->server->tls_ops) {
        if (ev->server->tls_ops->close_nb)
            ev->server->tls_ops->close_nb(c->tls_conn);
        else if (ev->server->tls_ops->close)
            ev->server->tls_ops->close(c->tls_conn);
        c->tls_conn = NULL;
    }
    if (c->fd >= 0) close(c->fd);
    free(c);
}

static int ev_conn_feed(http_ev_conn_t* c, const char* data, size_t len) {
    return c->is_h2 ? nl_http_h2_conn_feed(c->h2, data, len)
                    : nl_http_h1_conn_feed(c->h1, data, len);
}

static const char* ev_conn_output(http_ev_conn_t* c, size_t* len) {
    return c->is_h2 ? nl_http_h2_conn_output(c->h2, len)
                    : nl_http_h1_conn_output(c->h1, len);
}

static void ev_conn_consume(http_ev_conn_t* c, size_t n) {
    if (c->is_h2) nl_http_h2_conn_consume(c->h2, n);
    else nl_http_h1_conn_consume(c->h1, n);
}

static int ev_conn_pending(http_ev_conn_t* c) {
    return c->is_h2 ? nl_http_h2_conn_pending_output(c->h2)
                    : nl_http_h1_conn_pending_output(c->h1);
}

static int ev_conn_should_close(http_ev_conn_t* c) {
    return c->is_h2 ? nl_http_h2_conn_should_close(c->h2)
                    : nl_http_h1_conn_should_close(c->h1);
}

/* 按监听配置 / ALPN 结果为连接建立 H1 或 H2 增量状态机 */
static int ev_conn_init_state(http_ev_conn_t* c, int is_h2) {
    nl_http_server_t* server = c->ev->server;
    if (is_h2) {
        if (nl_http_h2_conn_init(&c->h2, server->handler, server->user_data,
                                 server->ws_on_message, server->ws_on_close,
                                 server->ws_user_data) != 0)
            return -1;
        c->is_h2 = 1;
    } else {
        if (nl_http_h1_conn_init(&c->h1, server->handler, server->user_data,
                                 server->ws_on_message, server->ws_on_close,
                                 server->ws_user_data) != 0)
            return -1;
        c->is_h2 = 0;
    }
    return 0;
}

static void ev_conn_io_cb(nl_reactor_t* r, nl_reactor_fd_t fd, void* ud,
                          uint32_t events) {
    http_ev_conn_t* c = (http_ev_conn_t*)ud;
    nl_http_server_ev_t* ev = c->ev;
    nl_http_server_t* server = ev->server;
    const nl_http_tls_ops_t* tls = server->tls_ops;
    int peer_eof = 0;
    int want_write = 0;
    int want_read = 0;

    /* TLS 握手阶段：推进 handshake，按 WANT 挂读写关注；完成后按 ALPN 建状态机 */
    if (c->tls_conn && !c->tls_handshaked) {
        int hrc = tls->handshake_nb(c->tls_conn);
        if (hrc == NL_HTTP_TLS_WANT_READ) {
            (void)nl_reactor_mod(r, fd, NL_REACTOR_READ);
            return;
        }
        if (hrc == NL_HTTP_TLS_WANT_WRITE) {
            (void)nl_reactor_mod(r, fd, NL_REACTOR_WRITE);
            return;
        }
        if (hrc != 0) { ev_conn_close(ev, c); return; }
        c->tls_handshaked = 1;
        int is_h2 = server->enable_http2;
        if (is_h2 && tls->alpn_nb) {
            const char* alpn = tls->alpn_nb(c->tls_conn);
            is_h2 = (alpn && strcmp(alpn, "h2") == 0);
        }
        if (ev_conn_init_state(c, is_h2) != 0) {
            ev_conn_close(ev, c);
            return;
        }
        events = NL_REACTOR_READ;
    }

    if (events & (NL_REACTOR_READ | NL_REACTOR_ERROR)) {
        char buf[16384];
        for (;;) {
            if (c->tls_conn) {
                int want = 0;
                long n = tls->recv_nb(c->tls_conn, buf, sizeof(buf), &want);
                if (n > 0) {
                    int frc = ev_conn_feed(c, buf, (size_t)n);
                    if (frc < 0) { ev_conn_close(ev, c); return; }
                    if (frc == 1) break;
                } else if (n == 0) {
                    if (want == NL_HTTP_TLS_WANT_READ) break;
                    if (want == NL_HTTP_TLS_WANT_WRITE) { want_write = 1; break; }
                    peer_eof = 1;
                    break;
                } else {
                    peer_eof = 1;   /* 读错误/EOF：冲刷完输出后关闭 */
                    break;
                }
                continue;
            }
            ssize_t n = read((int)fd, buf, sizeof(buf));
            if (n > 0) {
                int frc = ev_conn_feed(c, buf, (size_t)n);
                if (frc < 0) { ev_conn_close(ev, c); return; }
                if (frc == 1) break;   /* 等输出写完再关，停止继续读 */
            } else if (n == 0) {
                peer_eof = 1;
                break;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                peer_eof = 1;
                break;
            }
        }
    }

    if ((events & NL_REACTOR_WRITE) ||
        ev_conn_pending(c)) {
        for (;;) {
            size_t len = 0;
            const char* p = ev_conn_output(c, &len);
            if (!p || len == 0) break;
            if (c->tls_conn) {
                int want = 0;
                long w = tls->send_nb(c->tls_conn, p, len, &want);
                if (w > 0) {
                    ev_conn_consume(c, (size_t)w);
                    continue;
                }
                if (w == 0) {
                    if (want == NL_HTTP_TLS_WANT_WRITE) want_write = 1;
                    else if (want == NL_HTTP_TLS_WANT_READ) want_read = 1;
                    break;
                }
                ev_conn_close(ev, c);
                return;
            }
            ssize_t w = send((int)fd, p, len, MSG_NOSIGNAL);
            if (w > 0) {
                ev_conn_consume(c, (size_t)w);
                continue;
            }
            if (w < 0 && errno == EINTR) continue;
            if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            ev_conn_close(ev, c);
            return;
        }
    }

    int pending = ev_conn_pending(c);
    int closing = ev_conn_should_close(c) || peer_eof;
    if (closing && !pending) { ev_conn_close(ev, c); return; }

    uint32_t mask;
    if (closing) {
        mask = NL_REACTOR_WRITE;
    } else {
        mask = NL_REACTOR_READ;
        if (!want_read && (pending || want_write))
            mask |= NL_REACTOR_WRITE;
    }
    if (nl_reactor_mod(r, fd, mask) != NL_REACTOR_OK) ev_conn_close(ev, c);
}

static void ev_accept_cb(nl_reactor_t* r, nl_reactor_fd_t fd, void* ud,
                         uint32_t events) {
    nl_http_server_ev_t* ev = (nl_http_server_ev_t*)ud;
    nl_http_server_t* server = ev->server;
    (void)r;
    (void)events;
    for (;;) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int cfd = accept4((int)fd, (struct sockaddr*)&client_addr, &client_len,
                          SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            /* 资源耗尽等错误：短暂退避，避免水平触发监听 fd 导致空转。 */
            usleep(10000);
            break;
        }
        if (server->enable_http2 || server->tls_ops) {
            int nd = 1;
            setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
        }
        http_ev_conn_t* c = (http_ev_conn_t*)calloc(1, sizeof(*c));
        if (!c) {
            close(cfd);
            continue;
        }
        c->ev = ev;
        c->fd = cfd;
        if (server->tls_ops) {
            void* tconn = NULL;
            if (server->tls_ops->start_nb(server->tls_ctx,
                                          (intptr_t)cfd, server->enable_http2,
                                          &tconn) != 0 || !tconn) {
                free(c);
                close(cfd);
                continue;
            }
            c->tls_conn = tconn;
        } else if (ev_conn_init_state(c, server->enable_http2) != 0) {
            free(c);
            close(cfd);
            continue;
        }
        if (nl_reactor_add(ev->r, (nl_reactor_fd_t)cfd, NL_REACTOR_READ,
                           ev_conn_io_cb, c) != NL_REACTOR_OK) {
            ev_conn_close(ev, c);
            continue;
        }
        c->next = ev->conns;
        ev->conns = c;
    }
}

static void* http_ev_thread(void* arg) {
    nl_http_server_t* server = (nl_http_server_t*)arg;
    nl_http_server_ev_t* ev = (nl_http_server_ev_t*)server->ev_state;
    for (;;) {
        int rc = nl_reactor_run_once(ev->r, -1);
        if (rc != NL_REACTOR_OK) break;
    }
    while (ev->conns) ev_conn_close(ev, ev->conns);
    nl_reactor_destroy(ev->r);
    ev->r = NULL;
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
    nl_http_server_detach_tls(server);
    if (server->fd >= 0) close(server->fd);
    free(server);
}

/* TLS 事件路径为 opt-in：默认仍走每连接线程路径，保持同步 handler 的
 * 阻塞语义兼容；设置 NETLEAF_HTTP_EVENT_TLS=1 后 TLS 服务端也走 reactor。
 * 注意事件路径下 handler 在 owner 线程执行，慢 handler 会阻塞其他连接。 */
static int ev_tls_enabled(void) {
    const char* v = getenv("NETLEAF_HTTP_EVENT_TLS");
    return v && v[0] && v[0] != '0';
}

int nl_http_server_start(nl_http_server_t* server) {
    if (!server || server->running) return -1;
    int can_event = !server->tls_ops ||
                    (server->tls_ops->start_nb && server->tls_ops->handshake_nb &&
                     ev_tls_enabled());
    if (can_event && server->fd >= 0) {
        nl_http_server_ev_t* ev =
            (nl_http_server_ev_t*)calloc(1, sizeof(*ev));
        if (!ev) return -1;
        ev->server = server;
        if (nl_reactor_create(&ev->r, 256) != NL_REACTOR_OK) {
            free(ev);
            return -1;
        }
        /* 事件循环中必须非阻塞：否则接受一个连接后循环里的下一次
         * accept4 会卡住整个 owner 线程。 */
        int fl = fcntl(server->fd, F_GETFL, 0);
        if (fl >= 0) (void)fcntl(server->fd, F_SETFL, fl | O_NONBLOCK);
        if (nl_reactor_add(ev->r, (nl_reactor_fd_t)server->fd,
                           NL_REACTOR_READ, ev_accept_cb, ev) != NL_REACTOR_OK) {
            nl_reactor_destroy(ev->r);
            free(ev);
            return -1;
        }
        server->ev_state = ev;
        server->running = 1;
        int rc = pthread_create(&server->thread, NULL, http_ev_thread, server);
        if (rc != 0) {
            server->running = 0;
            server->ev_state = NULL;
            nl_reactor_destroy(ev->r);
            free(ev);
            return rc;
        }
        nl_log_info("HTTP server started on port %d", server->port);
        return 0;
    }
    server->running = 1;
    int rc = pthread_create(&server->thread, NULL, server_thread, server);
    /* 启动时 INFO 打印监听端口（网络服务端口号展示） */
    if (rc == 0) nl_log_info("HTTP server started on port %d", server->port);
    return rc;
}

void nl_http_server_stop(nl_http_server_t* server) {
    if (!server || !server->running) return;
    server->running = 0;
    if (server->ev_state) {
        nl_http_server_ev_t* ev = (nl_http_server_ev_t*)server->ev_state;
        if (ev->r) nl_reactor_stop(ev->r);
        pthread_join(server->thread, NULL);
        if (server->fd >= 0) {
            close(server->fd);
            server->fd = -1;
        }
        free(ev);
        server->ev_state = NULL;
        return;
    }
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
