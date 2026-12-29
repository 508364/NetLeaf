/*
 * netleaf_http_event_common.inc.c - HTTP 服务端事件驱动传输（平台无关文本 include）
 *
 * 职责：把明文 HTTP/1.1、h2c 与（opt-in 的非阻塞 TLS）服务端的 accept/读写/
 * 协议推进全部放入 reactor owner 线程，不再为每个连接创建线程，并实现
 * nl_http_server_create/destroy/start/stop 与各 setter/attach 生命周期函数。
 *
 * 纳入契约（平台文件 include 本文件前必须满足）：
 *   1. 已 include "netleaf_http.h"、"netleaf_optimize.h"、"http/netleaf_http_internal.h"、
 *      "common/nl_reactor.h"；
 *   2. 已定义 `static void* server_thread(void* arg)`（事件路径不可用时的
 *      每连接线程回退入口）；
 *   3. 已定义下列平台宏（POSIX 由平台文件以 fcntl/select 语义提供；Windows 由
 *      平台文件以 winsock/ioctlsocket/CreateThread 语义提供）：
 *        NLH_EV_PLAIN_DEFAULT_ON     明文事件路径是否默认开启（1/0）
 *        NLH_EV_FD_T                 连接/监听 fd 类型（POSIX int / Windows SOCKET）
 *        NLH_EV_FD_INVALID / NLH_EV_FD_VALID(fd)
 *        NLH_EV_ACCEPT_NB(fd, addr, addrlen)  非阻塞 accept（失败返回 NLH_EV_FD_INVALID）
 *        NLH_EV_ACCEPT_LEN_T         accept 地址长度类型（socklen_t / int）
 *        NLH_EV_READ(fd, buf, len)   读（>0 字节、0 EOF、<0 错误）
 *        NLH_EV_SEND(fd, buf, len)   无 SIGPIPE 的 send
 *        NLH_EV_WOULDBLOCK() / NLH_EV_INTR()  最近一次 IO 是否 EAGAIN / EINTR
 *        NLH_EV_CLOSE(fd) / NLH_EV_SHUTDOWN(fd) / NLH_EV_SET_NONBLOCK(fd)
 *        NLH_EV_SETSOCKOPT(fd, lvl, opt, ptr, len) / NLH_EV_SLEEP_MS(ms)
 *        NLH_EV_THREAD_FN(name) / NLH_EV_THREAD_RET / NLH_EV_THREAD_START(srv, fn) /
 *        NLH_EV_THREAD_JOIN(srv)     事件/回退线程原语（pthread / CreateThread）
 *   4. 平台文件可定义 NETLEAF_HTTP_EVENT / NETLEAF_HTTP_EVENT_TLS 环境变量
 *      作为事件路径的 opt-in 开关（见 ev_plain_opt_in / ev_tls_enabled）。
 */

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
    NLH_EV_FD_T fd;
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
    if (NLH_EV_FD_VALID(c->fd)) NLH_EV_CLOSE(c->fd);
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
            long long n = (long long)NLH_EV_READ(fd, buf, sizeof(buf));
            if (n > 0) {
                int frc = ev_conn_feed(c, buf, (size_t)n);
                if (frc < 0) { ev_conn_close(ev, c); return; }
                if (frc == 1) break;   /* 等输出写完再关，停止继续读 */
            } else if (n == 0) {
                peer_eof = 1;
                break;
            } else {
                if (NLH_EV_INTR()) continue;
                if (NLH_EV_WOULDBLOCK()) break;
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
            long long w = (long long)NLH_EV_SEND(fd, p, len);
            if (w > 0) {
                ev_conn_consume(c, (size_t)w);
                continue;
            }
            if (w < 0 && NLH_EV_INTR()) continue;
            if (w < 0 && NLH_EV_WOULDBLOCK()) break;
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
        NLH_EV_ACCEPT_LEN_T client_len = (NLH_EV_ACCEPT_LEN_T)sizeof(client_addr);
        NLH_EV_FD_T cfd = NLH_EV_ACCEPT_NB(fd, (struct sockaddr*)&client_addr, &client_len);
        if (!NLH_EV_FD_VALID(cfd)) {
            if (NLH_EV_INTR()) continue;
            if (NLH_EV_WOULDBLOCK()) break;
            /* 资源耗尽等错误：短暂退避，避免水平触发监听 fd 导致空转。 */
            NLH_EV_SLEEP_MS(10000);
            break;
        }
        if (server->enable_http2 || server->tls_ops) {
            int nd = 1;
            NLH_EV_SETSOCKOPT(cfd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
        }
        http_ev_conn_t* c = (http_ev_conn_t*)calloc(1, sizeof(*c));
        if (!c) {
            NLH_EV_CLOSE(cfd);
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
                NLH_EV_CLOSE(cfd);
                continue;
            }
            c->tls_conn = tconn;
        } else if (ev_conn_init_state(c, server->enable_http2) != 0) {
            free(c);
            NLH_EV_CLOSE(cfd);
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

NLH_EV_THREAD_FN(http_ev_thread) {
    nl_http_server_t* server = (nl_http_server_t*)arg;
    nl_http_server_ev_t* ev = (nl_http_server_ev_t*)server->ev_state;
    for (;;) {
        int rc = nl_reactor_run_once(ev->r, -1);
        if (rc != NL_REACTOR_OK) break;
    }
    while (ev->conns) ev_conn_close(ev, ev->conns);
    nl_reactor_destroy(ev->r);
    ev->r = NULL;
    NLH_EV_THREAD_RET;
}

nl_http_server_t* nl_http_server_create(int port) {
    nl_http_server_t* server = calloc(1, sizeof(nl_http_server_t));
    if (!server) return NULL;

    server->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (!NLH_EV_FD_VALID(server->fd)) {
        free(server);
        return NULL;
    }

    int opt = 1;
    NLH_EV_SETSOCKOPT(server->fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(server->fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        NLH_EV_CLOSE(server->fd);
        free(server);
        return NULL;
    }

    if (listen(server->fd, SOMAXCONN) < 0) {
        NLH_EV_CLOSE(server->fd);
        free(server);
        return NULL;
    }

    server->port = port;
    return server;
}

void nl_http_server_destroy(nl_http_server_t* server) {
    if (!server) return;
    nl_http_server_detach_tls(server);
    if (NLH_EV_FD_VALID(server->fd)) NLH_EV_CLOSE(server->fd);
    free(server);
}

/* TLS 事件路径为 opt-in：默认仍走每连接线程路径，保持同步 handler 的
 * 阻塞语义兼容；设置 NETLEAF_HTTP_EVENT_TLS=1 后 TLS 服务端也走 reactor。
 * 注意事件路径下 handler 在 owner 线程执行，慢 handler 会阻塞其他连接。 */
static int ev_tls_enabled(void) {
    const char* v = getenv("NETLEAF_HTTP_EVENT_TLS");
    return v && v[0] && v[0] != '0';
}

/* 明文事件路径在部分平台（reactor 后端未实机验证）默认关闭：设置
 * NETLEAF_HTTP_EVENT=1 启用；Linux 默认开启（NLH_EV_PLAIN_DEFAULT_ON=1）。 */
static int ev_plain_opt_in(void) {
    const char* v = getenv("NETLEAF_HTTP_EVENT");
    return v && v[0] && v[0] != '0';
}

int nl_http_server_start(nl_http_server_t* server) {
    if (!server || __atomic_load_n(&server->running, __ATOMIC_RELAXED)) return -1;
    NLH_EV_IGNORE_SIGPIPE();   /* 对端断开时写回不触发 SIGPIPE（POSIX 忽略；Windows 空操作） */
    int plain_enabled = NLH_EV_PLAIN_DEFAULT_ON || ev_plain_opt_in();
    int can_event = server->tls_ops
                        ? (server->tls_ops->start_nb && server->tls_ops->handshake_nb &&
                           ev_tls_enabled())
                        : plain_enabled;
    if (can_event && NLH_EV_FD_VALID(server->fd)) {
        nl_http_server_ev_t* ev =
            (nl_http_server_ev_t*)calloc(1, sizeof(*ev));
        if (!ev) return -1;
        ev->server = server;
        if (nl_reactor_create(&ev->r, 256) != NL_REACTOR_OK) {
            free(ev);
            return -1;
        }
        /* 事件循环中必须非阻塞：否则接受一个连接后循环里的下一次
         * accept 会卡住整个 owner 线程。 */
        (void)NLH_EV_SET_NONBLOCK(server->fd);
        if (nl_reactor_add(ev->r, (nl_reactor_fd_t)server->fd,
                           NL_REACTOR_READ, ev_accept_cb, ev) != NL_REACTOR_OK) {
            nl_reactor_destroy(ev->r);
            free(ev);
            return -1;
        }
        server->ev_state = ev;
        __atomic_store_n(&server->running, 1, __ATOMIC_RELAXED);
        int rc = NLH_EV_THREAD_START(server, http_ev_thread);
        if (rc != 0) {
            __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);
            server->ev_state = NULL;
            nl_reactor_destroy(ev->r);
            free(ev);
            return rc;
        }
        nl_log_info("HTTP server started on port %d", server->port);
        return 0;
    }
    __atomic_store_n(&server->running, 1, __ATOMIC_RELAXED);
    int rc = NLH_EV_THREAD_START(server, server_thread);
    /* 启动时 INFO 打印监听端口（网络服务端口号展示） */
    if (rc == 0) nl_log_info("HTTP server started on port %d", server->port);
    return rc;
}

void nl_http_server_stop(nl_http_server_t* server) {
    if (!server || !__atomic_load_n(&server->running, __ATOMIC_RELAXED)) return;
    __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);
    if (server->ev_state) {
        nl_http_server_ev_t* ev = (nl_http_server_ev_t*)server->ev_state;
        if (ev->r) nl_reactor_stop(ev->r);
        NLH_EV_THREAD_JOIN(server);
        if (NLH_EV_FD_VALID(server->fd)) {
            NLH_EV_CLOSE(server->fd);
            server->fd = NLH_EV_FD_INVALID;
        }
        free(ev);
        server->ev_state = NULL;
        return;
    }
    /* shutdown 唤醒阻塞在 accept 的线程（POSIX 上仅 close 不保证唤醒），
     * close 后立即置 -1：destroy 会再次 close 同一 fd 号，期间若新 socket
     * 复用了该号，第二次 close 会关掉无关连接。 */
    if (NLH_EV_FD_VALID(server->fd)) {
        NLH_EV_SHUTDOWN(server->fd);
        NLH_EV_CLOSE(server->fd);
        server->fd = NLH_EV_FD_INVALID;
    }
    NLH_EV_THREAD_JOIN(server);
}

void nl_http_server_set_handler(nl_http_server_t* server, nl_http_handler handler, void* user_data) {
    if (!server) return;
    server->handler = handler;
    server->user_data = user_data;
}

int nl_http_server_attach_tls(nl_http_server_t* server,
                              const nl_http_tls_ops_t* ops, void* ctx) {
    if (!server || __atomic_load_n(&server->running, __ATOMIC_RELAXED)) return -1;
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
