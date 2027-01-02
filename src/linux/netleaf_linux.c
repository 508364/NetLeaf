#define _GNU_SOURCE
#include <sys/epoll.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/sendfile.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <strings.h>   /* 第205轮 CONNECT：strcasecmp（白名单 host 不区分大小写比较） */
#include <stdlib.h>
#include <stdio.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <time.h>
#include <ctype.h>
#include <limits.h>

#include "../include/netleaf.h"
#include "../include/nl_util.h"
#include "../common/nl_proxy_core.h"
#include "../common/nl_legacy_pending.h"
#include "../common/nl_uri.h"
#include "../common/nl_filesrv.h"
#include "../common/nl_px_pool.h"
#include "../common/nl_px_io.h"
#include "../common/nl_px_h2.h"
#include "../common/nl_px_local.h"
#include "../common/nl_px_tls_owner.h"
#include "../common/nl_mpmc_ring.h"   /* 无锁迁移批次环 */
#include "../common/nl_ws_frame.h"   /* 第206轮：WS 进引擎（101 构造 / 帧解析构造） */
#include "../common/nl_log_lang.h"    /* NL_LOGMSG_*：本地化日志词条 code */
#include "nl_rest.h"                  /* REST 路由（nl_server / web 引擎共用） */

#define MAX_EVENTS 1024
#define BUFFER_SIZE 8192
#define MAX_CLIENTS 65535
#define DEFAULT_CONCURRENCY 4
/* 高压场景：Web 服务（含反向代理）worker 池默认值。比裸 socket 服务的
 * DEFAULT_CONCURRENCY(4) 更高，让代理/静态并发不被 4 线程封顶。
 * 受 MAX_CONCURRENCY(workers 数组容量) 约束，超出自动截断。 */
#define WEB_WORKER_DEFAULT 16
#define MAX_CONCURRENCY 64
#define MAX_WORKER_QUEUE 1024
/* 监听口与客户端套接字默认内核收发缓冲（会被 accept 出的连接继承）：
 * 64KB 对常规 HTTP 与低延迟收发足够；大吞吐/高 BDP 场景可用
 * nl_server_set_option / nl_client_set_option 显式调大。 */
#ifndef NL_DEFAULT_SOCK_BUF
#define NL_DEFAULT_SOCK_BUF 65536
#endif
/* 高可用：legacy 路径连接数上限。原本无 cap，每个 accept 的 fd 都直接进
 * epoll，连接洪泛下会持续耗 fd 直至 RLIMIT_NOFILE，epoll_ctl/accept
 * 相继失败形成资源耗尽。可用 -D 覆盖。 */
#ifndef NL_SERVER_MAX_CONNECTIONS
#define NL_SERVER_MAX_CONNECTIONS 4096
#endif

/* ---- 第188轮：Web 引擎实例自动伸缩（auto 模式，engine_threads_cfg<=0）----
 * 高负载自动增实例、持续空闲自动减实例，区间 [NL_ENGINE_MIN_INSTANCES,
 * min(逻辑核数, NL_ENGINE_MAX_INSTANCES)]；显式 nl_web_set_engine_threads(n)
 * 仍为固定实例数，不参与伸缩。 */
#define NL_ENGINE_MIN_INSTANCES      1      // 下限（engine 0 永不退役）
#define NL_ENGINE_MAX_INSTANCES      32     // 自动模式实例数硬上限
#define NL_ENGINE_SCALE_SAMPLE_MS    100    // 负载采样周期（监督线程睡眠粒度）
#define NL_ENGINE_SCALE_COOLDOWN_MS  3000   // 两次缩容动作最小间隔（防抖）
#define NL_ENGINE_SCALE_DOWN_TICKS   100    // 100ms 采样点 ×100 = 连续空闲 10s 才缩容
#define NL_ENGINE_SCALE_UP_PER_CONN  16     // 每实例平均活跃连接 ≥16 → 扩容
#define NL_ENGINE_SCALE_DOWN_PER_CONN 2     // 每实例平均活跃连接 ≤2 → 计入缩容
#define NL_ENGINE_DRAIN_MS           10000  // 退役实例排空超时兜底

typedef struct {
    int  fd;
    char peer[64];
} nl_worker_item_t;

struct nl_server {
    int fd;
    int epoll_fd;
    int port;
    nl_protocol_t protocol;
    nl_request_handler handler;
    nl_udp_message_handler udp_handler;
    nl_udp_message_handler_v2 udp_handler_v2;
    void* user_data;
    int running;
    pthread_t thread_id;
    struct epoll_event events[MAX_EVENTS];
    int concurrency;
    int num_workers;
    /* 高可用：legacy 路径活跃连接数（观测用，不参与准入判断）。
     * accept→注册成功后 ++，所有关闭路径配对 --。 */
    int active_count;
    pthread_t* workers;
    nl_worker_item_t* queue;
    int queue_head;
    int queue_tail;
    int queue_count;
    int queue_max;
    pthread_mutex_t queue_lock;
    pthread_cond_t queue_not_empty;
    pthread_cond_t queue_not_full;
    int queue_init;
    int pool_used;
    /* worker 池必须经 nl_server_start_workers() 显式启用；
     * 未启用时 TCP/HTTP/WS 由 epoll 监听线程就地处理。 */
    int worker_pool_enabled;
    /* REST 路由器（nl_server_set_rest 挂载，调用方持有所有权）；
     * 非空时请求优先走 REST 分发，无匹配回退 handler。 */
    nl_rest_router_t* rest;
    /* 访问控制（nl_server_set_access 挂载，调用方持有所有权）；
     * 非空时进入 handler/REST 前统一判定（IP 黑白名单 + 凭据）。 */
    nl_access_t* access;
};

struct nl_client {
    int fd;
    nl_protocol_t protocol;
    struct sockaddr_in addr;
    int connected;
    char buffer[BUFFER_SIZE];
    size_t buffer_len;
};

struct nl_config {
    char data[4096];
    int count;
    pthread_mutex_t mutex;
};

struct nl_buffer {
    char* data;
    size_t capacity;
    size_t length;
    pthread_mutex_t mutex;
};

struct nl_event_loop {
    int epoll_fd;
    int running;
    pthread_t thread_id;
};

/* 日志系统已下沉到 src/common/nl_logsys.c（第193轮）：
 * 级别状态、格式化输出（毫秒时间戳+线程ID）、callback 分发、
 * debug 模式、文件落盘/轮转统一由平台无关实现提供，
 * 本文件的业务日志调用点直接使用 nl_log*()。 */

static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int set_reuseaddr(int fd) {
    int opt = 1;
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
}

static int set_reuseport(int fd) {
#ifdef SO_REUSEPORT
    int opt = 1;
    return setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#else
    (void)fd;
    return 0;
#endif
}

static int set_tcp_nodelay(int fd, int enable) {
    int opt = enable ? 1 : 0;
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
}

/* 第108轮（P0-1 护栏）：客户端发送超时。非阻塞 fd 不受影响（EAGAIN 立即
 * 返回），仅"临时切阻塞发送"路径生效（101/CONNECT/首包 EAGAIN 补发、
 * legacy write_full）——对端完全停滞时单次 send 最多阻塞该时长，防止
 * 引擎/worker 线程被彻底卡死（外部压测 P0：慢客户端可卡死全服务 3.3s）。
 * 正常慢速传输不受影响（缓冲有进展即返回，不触发超时）。 */
#ifndef NL_SEND_TIMEOUT_MS
#define NL_SEND_TIMEOUT_MS 10000
#endif
static int set_send_timeout(int fd, int ms) {
#ifdef SO_SNDTIMEO
    struct timeval tv;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    return setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#else
    (void)fd; (void)ms;
    return 0;
#endif
}

static int set_tcp_keepalive(int fd, int enable, int idle, int interval, int count) {
    int opt = enable ? 1 : 0;
    if (setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &opt, sizeof(opt)) == -1) {
        return -1;
    }
    if (enable) {
        if (idle > 0) {
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        }
        if (interval > 0) {
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
        }
        if (count > 0) {
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
        }
    }
    return 0;
}

static int set_buffer_sizes(int fd, int sndbuf, int rcvbuf) {
    if (sndbuf > 0) {
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    }
    if (rcvbuf > 0) {
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    }
    return 0;
}

static int set_broadcast(int fd, int enable) {
    int opt = enable ? 1 : 0;
    return setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &opt, sizeof(opt));
}

/* 线程默认栈在多数 Linux 发行版是 8MB 虚拟地址空间；NetLeaf 各类线程
 * （监听/worker/引擎/TLS 隧道/文件服务）实际栈用量都在数十 KB 量级。
 * 统一用 pthread_attr 指定较小栈，降低虚拟内存占用；attr 初始化或
 * setstacksize 失败时回退默认属性，保证可用性。 */
#ifndef NL_THREAD_STACK_BYTES
#define NL_THREAD_STACK_BYTES (512 * 1024)
#endif
static int nl_thread_create(pthread_t* th, void* (*fn)(void*), void* arg) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) == 0) {
        if (pthread_attr_setstacksize(&attr, NL_THREAD_STACK_BYTES) == 0) {
            int rc = pthread_create(th, &attr, fn, arg);
            pthread_attr_destroy(&attr);
            return rc;
        }
        pthread_attr_destroy(&attr);
    }
    return pthread_create(th, NULL, fn, arg);
}

/* legacy 请求解析与 keep-alive 判定已收敛 src/common/nl_proxy_core（三平台
 * 一份实现；返回码 NL_PARSE_* 宏由该头提供），本地副本删除，调用点经别名
 * 零改动接回。 */
#define parse_http_request         nl_px_parse_request_full
#define legacy_req_keepalive_buf   nl_px_legacy_req_keepalive_buf
#define legacy_resp_declares_close nl_px_legacy_resp_declares_close

static int legacy_req_keepalive(nl_buffer_t* req) {
    return legacy_req_keepalive_buf(req->data, nl_buffer_size(req));
}

/* ---- A4：legacy 单线程路径静默连接空闲踢除（30s，与 worker 路径 poll 超时一致）----
 * 静默连接（建立后不发任何数据）原先永久挂在 epfd 中，无任何超时回收。 */
/* 空闲表容量上限必须 >= 准入上限（4096）。原实现按上限静态分配线程局部
 * 数组：每条约 88 字节 × 4096 ≈ 350KB/线程，绝大多数进程活跃连接远少于
 * 上限，纯浪费。改为按需 malloc 扩容：初始 LEGACY_IDLE_INIT 条（约 3.5KB），
 * 连接增长时翻倍至上限，线程退出释放。 */
#define LEGACY_IDLE_INIT  40
#define LEGACY_IDLE_LIMIT NL_SERVER_MAX_CONNECTIONS
#define LEGACY_IDLE_MS    30000
/* seen：本连接已成功处理过至少一个完整请求 —— 关闭时区分"空连接"（seen=0，
 * 对端连上即断，零日志盲区）与正常 keep-alive 结束（seen=1，不打日志）。 */
typedef struct {
    int fd_p1;
    int64_t ms;
    int seen;
    int peer_valid;
    char peer[64];
} legacy_idle_ent_t;
typedef struct {
    legacy_idle_ent_t* ent;
    int cap;
    int heap;      /* 1=ent 指向堆上动态表；0=指向初始静态槽 */
} legacy_idle_tab_t;
/* 初始槽放线程局部静态区（40×88B≈3.5KB），超过后再 malloc，兼顾
 * 每线程内存与“少数连接不禁用 malloc arena”的虚拟地址开销。 */
static __thread legacy_idle_ent_t g_legacy_idle_small[LEGACY_IDLE_INIT];
static __thread legacy_idle_tab_t g_legacy_idle = { NULL, 0, 0 };

/* 确保空闲表至少 need 个槽位：2 倍增长，不超过准入上限。 */
static int legacy_idle_reserve(int need) {
    if (g_legacy_idle.ent == NULL) {
        g_legacy_idle.ent = g_legacy_idle_small;
        g_legacy_idle.cap = LEGACY_IDLE_INIT;
        g_legacy_idle.heap = 0;
        memset(g_legacy_idle_small, 0, sizeof(g_legacy_idle_small));
    }
    if (need <= g_legacy_idle.cap) return 1;
    int cap = g_legacy_idle.cap;
    while (cap < need && cap < NL_SERVER_MAX_CONNECTIONS) cap *= 2;
    if (cap > NL_SERVER_MAX_CONNECTIONS) cap = NL_SERVER_MAX_CONNECTIONS;
    if (cap < need) return 0;
    legacy_idle_ent_t* nb = (legacy_idle_ent_t*)realloc(
        g_legacy_idle.heap ? g_legacy_idle.ent : NULL,
        (size_t)cap * sizeof(*nb));
    if (!nb) return 0;
    if (!g_legacy_idle.heap) {
        memcpy(nb, g_legacy_idle_small,
               sizeof(g_legacy_idle_small));
    }
    memset(nb + g_legacy_idle.cap, 0,
           (size_t)(cap - g_legacy_idle.cap) * sizeof(*nb));
    g_legacy_idle.ent = nb;
    g_legacy_idle.cap = cap;
    g_legacy_idle.heap = 1;
    return 1;
}

static void legacy_idle_release(void) {
    if (g_legacy_idle.heap) free(g_legacy_idle.ent);
    g_legacy_idle.ent = NULL;
    g_legacy_idle.cap = 0;
    g_legacy_idle.heap = 0;
}

static int64_t legacy_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static void legacy_idle_touch(int fd, const char* peer) {
    int64_t now = legacy_now_ms();
    int empty = -1;
    if (g_legacy_idle.cap == 0 && !legacy_idle_reserve(LEGACY_IDLE_INIT)) return;
    for (int i = 0; i < g_legacy_idle.cap; i++) {
        if (g_legacy_idle.ent[i].fd_p1 == fd + 1) {
            g_legacy_idle.ent[i].ms = now;
            if (peer && peer[0]) {
                snprintf(g_legacy_idle.ent[i].peer, sizeof(g_legacy_idle.ent[i].peer), "%s", peer);
                g_legacy_idle.ent[i].peer_valid = 1;
            }
            return;
        }
        if (empty < 0 && g_legacy_idle.ent[i].fd_p1 == 0) empty = i;
    }
    if (empty < 0) {
        int old_cap = g_legacy_idle.cap;   /* 扩容后新槽位从旧 cap 起可用 */
        if (!legacy_idle_reserve(old_cap + 1)) return;
        empty = old_cap;
    }
    g_legacy_idle.ent[empty].fd_p1 = fd + 1;
    g_legacy_idle.ent[empty].ms = now;
    g_legacy_idle.ent[empty].seen = 0;
    g_legacy_idle.ent[empty].peer_valid = 0;
    g_legacy_idle.ent[empty].peer[0] = '\0';
    if (peer && peer[0]) {
        snprintf(g_legacy_idle.ent[empty].peer, sizeof(g_legacy_idle.ent[empty].peer), "%s", peer);
        g_legacy_idle.ent[empty].peer_valid = 1;
    }
}
static int legacy_idle_peer(int fd, char* buf, size_t cap) {
    if (!buf || cap == 0) return 0;
    for (int i = 0; i < g_legacy_idle.cap; i++)
        if (g_legacy_idle.ent[i].fd_p1 == fd + 1) {
            if (!g_legacy_idle.ent[i].peer_valid) return 0;
            snprintf(buf, cap, "%s", g_legacy_idle.ent[i].peer);
            return 1;
        }
    return 0;
}
static void legacy_idle_mark_seen(int fd) {
    for (int i = 0; i < g_legacy_idle.cap; i++)
        if (g_legacy_idle.ent[i].fd_p1 == fd + 1) { g_legacy_idle.ent[i].seen = 1; return; }
}
static int legacy_idle_seen(int fd) {
    for (int i = 0; i < g_legacy_idle.cap; i++)
        if (g_legacy_idle.ent[i].fd_p1 == fd + 1) return g_legacy_idle.ent[i].seen;
    return 0;
}
static void legacy_idle_del(int fd) {
    for (int i = 0; i < g_legacy_idle.cap; i++)
        if (g_legacy_idle.ent[i].fd_p1 == fd + 1) { g_legacy_idle.ent[i].fd_p1 = 0; return; }
}
/* 每轮 epoll_wait（100ms）后调用：踢掉超时未活动的静默连接 */
static void legacy_idle_sweep(nl_server_t* server, nl_pending_t **pending) {
    int64_t now = legacy_now_ms();
    for (int i = 0; i < g_legacy_idle.cap; i++) {
        int cfd = g_legacy_idle.ent[i].fd_p1;
        if (cfd > 0 && now - g_legacy_idle.ent[i].ms > LEGACY_IDLE_MS) {
            nl_buffer_destroy(nl_pending_take(pending, cfd - 1));
            close(cfd - 1);
            if (server->active_count) server->active_count--;   /* 观测计数配对递减 */
            g_legacy_idle.ent[i].fd_p1 = 0;
        }
    }
}

static void* listener_thread(void* arg) {
    nl_server_t* server = (nl_server_t*)arg;
    // 第205轮性能：legacy 单线程路径的请求缓冲线程本地复用（仅 EPOLLIN 分支用）。
    nl_buffer_t* legacy_req = NULL;
    nl_pending_t *pending = NULL;

#if !defined(_WIN32)
    // A1：half-open 对端首帧 write 即触发 SIGPIPE 杀死进程，全局忽略
    signal(SIGPIPE, SIG_IGN);
#endif

    /* 高可用：监听循环的致命错误不应直接判死刑。
     * 原实现任何非 EINTR 错误都 break——高负载内存压力下的 ENOMEM、
     * 资源紧张下的 EBUSY/EAGAIN 都会让监听线程静默退出，而
     * server->running 仍为 1：accept 停止、超时扫描停摆，
     * 服务看似存活实则已死（半死状态，最难排查）。 */
    int epoll_consecutive_err = 0;
    while (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
        /* A4：空闲踢除必须在 epoll_wait **之前**。原实现放在 epoll_wait 之后、
         * 处理本轮 events 之前，于是 sweep 关闭的 fd 可能同时还在本批 events 里：
         * 随后事件分支会对已关闭的 fd 再递减一次 active_count、再 close 一次；
         * 若该 fd 号在同轮 accept 中已被新连接复用，还会 read/close 到新连接上。
         * 放在 wait 之前，被踢的 fd 已从 epoll 摘除，不会再进入本批 events。 */
        legacy_idle_sweep(server, &pending);

        int nfds = epoll_wait(server->epoll_fd, server->events, MAX_EVENTS, 100);
        if (nfds == -1) {
            if (errno == EINTR) continue;
            /* 瞬时错误：退避 10ms 后重试，不终止服务 */
            if (errno == ENOMEM || errno == EAGAIN || errno == EWOULDBLOCK ||
                errno == EBUSY || errno == ENOBUFS) {
                struct timespec backoff = {0, 10 * 1000 * 1000};
                nanosleep(&backoff, NULL);
                if (++epoll_consecutive_err % 100 == 0) {
                    nl_log_localized(NL_LOG_WARN, NL_LOGMSG_EPOLL_SRV_TRANSIENT,
                                     "Linux: epoll_wait() transient failure (%d consecutive): %s — service keeps running",
                                     epoll_consecutive_err, strerror(errno));
                }
                continue;
            }
            /* 真·致命（EBADF/EINVAL 等）：连续失败到阈值才放弃，
             * 期间仍重试，避免单次瞬态异常打死服务 */
            nl_log_localized(NL_LOG_ERROR, NL_LOGMSG_EPOLL_SRV_FAILED,
                             "Linux: epoll_wait() failed: %s (consecutive #%d)",
                             strerror(errno), epoll_consecutive_err + 1);
            if (++epoll_consecutive_err < 50) continue;
            nl_log_localized(NL_LOG_ERROR, NL_LOGMSG_LISTENER_FATAL,
                             "Linux: listener thread %d consecutive fatal errors, stopping service",
                             epoll_consecutive_err);
            __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);   /* 置 0 让上层感知，避免半死状态 */
            break;
        }
        epoll_consecutive_err = 0;

        for (int i = 0; i < nfds; i++) {
            int fd = server->events[i].data.fd;
            
            if (fd == server->fd) {
                if (server->protocol == NL_PROTO_UDP) {
                    // 没设 handler 的 UDP server 直接跳过本轮事件；epoll_wait 会自然睡眠。
                    if (!server->udp_handler && !server->udp_handler_v2) continue;
                    char buf[BUFFER_SIZE];
                    struct sockaddr_in addr;
                    socklen_t addr_len = sizeof(addr);
                    // BUG-ARCH-003: EPOLLET edge-triggered 下必须把非阻塞 socket
                    // 上排队的 datagram 全部收完，否则积压包会被静默丢弃。
                    // 循环 recvfrom 直到 EAGAIN/EWOULDBLOCK（无更多数据）。
                    for (;;) {
                        addr_len = sizeof(addr);
                        ssize_t len = recvfrom(fd, buf, BUFFER_SIZE, 0,
                                              (struct sockaddr*)&addr, &addr_len);
                        if (len < 0) {
                            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                            if (errno == EINTR) continue;
                            nl_log(NL_LOG_ERROR, "Linux: UDP recvfrom failed: %s", strerror(errno));
                            break;
                        }
                        /* 零长 UDP 报文是合法数据报：原实现 break 会退出排空循环，
                         * EPOLLET 下同批后续报文滞留到下一个包到达才被读（无则丢）。 */
                        if (len == 0) continue;
                        int peer_port = ntohs(addr.sin_port);
                        if (server->udp_handler_v2) {
                            /* inet_ntop 每包约上百纳秒，仅 v2 handler 需要
                             * 对端字符串时才做——v1 handler 下原本白算（第4b轮） */
                            char addr_str[INET_ADDRSTRLEN];
                            inet_ntop(AF_INET, &addr.sin_addr, addr_str, sizeof(addr_str));
                            server->udp_handler_v2(buf, (size_t)len,
                                                   addr_str, peer_port,
                                                   server->user_data);
                        } else {
                            server->udp_handler(buf, (size_t)len, server->user_data);
                        }
                    }
                } else if (server->pool_used) {
                    // Dispatch to worker pool
                    while (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
                        struct sockaddr_in client_addr;
                        socklen_t client_len = sizeof(client_addr);
                        /* accept4 显式取得阻塞 fd，Linux 上无需再 fcntl
                         * 设置阻塞模式（省 2 次系统调用；glibc/musl 均提供）。 */
                        int client_fd = accept4(fd, (struct sockaddr*)&client_addr, &client_len, 0);
                        if (client_fd == -1) {
                            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNABORTED) {
                                break;
                            }
                            if (errno != EINTR) {
                                nl_log(NL_LOG_ERROR, "Linux: accept() failed: %s", strerror(errno));
                            }
                            break;
                        }
                        nl_worker_item_t item;
                        item.fd = client_fd;
                        nl_filesrv_sockaddr_str((const struct sockaddr*)&client_addr,
                                                item.peer, sizeof(item.peer));
                        // 第205轮性能：accept 后新连接默认启用 Nagle，小响应包会
                        // 与未发完的请求 ACK 粘连引入约 40ms 延迟；nl_server 通用
                        // 路径统一关闭 Nagle（与 Windows AcceptEx 完成处语义对齐）。
                        set_tcp_nodelay(client_fd, 1);
                        /* 准入上限同样适用于 worker 池路径（原实现只在 legacy 单线程
                         * 路径判断，启用 worker_pool 时上限完全失效）。入队前拒绝，
                         * 不占队列槽、不入池，靠 TCP backlog 自然背压。 */
                        if (server->active_count >= NL_SERVER_MAX_CONNECTIONS) {
                            /* TSan 同类修复（5j）：static 是每进程一份，多 server
                             * accept 线程并发自增构成竞争；改原子自增，节流语义不变 */
                            static unsigned long reject_log_pool = 0;
                            unsigned long rl = __atomic_add_fetch(&reject_log_pool, 1, __ATOMIC_RELAXED);
                            if ((rl % 1000) == 1) {
                                nl_log_localized(NL_LOG_WARN, NL_LOGMSG_CONN_LIMIT,
                                                 "Linux: connection limit %d reached, rejecting new connections (total %lu)",
                                                 NL_SERVER_MAX_CONNECTIONS, rl);
                            }
                            close(client_fd);
                            continue;
                        }
                        pthread_mutex_lock(&server->queue_lock);
                        while (server->queue_count == server->queue_max && __atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
                            pthread_cond_wait(&server->queue_not_full, &server->queue_lock);
                        }
                        if (!__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
                            pthread_mutex_unlock(&server->queue_lock);
                            close(client_fd);
                            break;
                        }
                        server->active_count++;   /* 与 worker 结束时的递减配对 */
                        server->queue[server->queue_tail] = item;
                        server->queue_tail = (server->queue_tail + 1) % server->queue_max;
                        server->queue_count++;
                        pthread_cond_signal(&server->queue_not_empty);
                        pthread_mutex_unlock(&server->queue_lock);
                    }
                } else {
                    // Legacy single-thread path
                    // listen fd 是 EPOLLET：必须循环 accept 排空 backlog，
                    // 只 accept 一次的话已排队的连接不会再触发边沿事件，
                    // 一连接一请求压测下大量连接卡死在 backlog（成功数极低）。
                    for (;;) {
                        struct sockaddr_in client_addr;
                        socklen_t client_len = sizeof(client_addr);
                        /* accept4 一次拿到非阻塞 fd（省 2 次 fcntl） */
                        int client_fd = accept4(fd, (struct sockaddr*)&client_addr, &client_len, SOCK_NONBLOCK);
                        if (client_fd == -1) {
                            if (errno != EAGAIN && errno != EWOULDBLOCK &&
                                errno != ECONNABORTED && errno != EINTR) {
                                nl_log(NL_LOG_ERROR, "Linux: accept() failed: %s", strerror(errno));
                            }
                            break;
                        }
                        // 第205轮性能：legacy 单线程路径同样关闭 Nagle（同 worker 池路径）。
                        set_tcp_nodelay(client_fd, 1);
                        char peer[64];
                        nl_filesrv_sockaddr_str((const struct sockaddr*)&client_addr,
                                                peer, sizeof(peer));
                        /* 达到上限：立即拒绝，不占 fd、不入事件队列，
                         * 靠 TCP backlog 自然背压（第4b轮） */
                        if (server->active_count >= NL_SERVER_MAX_CONNECTIONS) {
                            /* 同上：多 server legacy accept 线程并发自增，改原子 */
                            static unsigned long reject_log = 0;
                            unsigned long rl = __atomic_add_fetch(&reject_log, 1, __ATOMIC_RELAXED);
                            if ((rl % 1000) == 1) {
                                nl_log_localized(NL_LOG_WARN, NL_LOGMSG_CONN_LIMIT,
                                                 "Linux: connection limit %d reached, rejecting new connections (total %lu)",
                                                 NL_SERVER_MAX_CONNECTIONS, rl);
                            }
                            close(client_fd);
                            continue;
                        }
                        struct epoll_event ev;
                        /* 客户端 fd 改水平触发 —— 每事件只 read 一次（请求通常一包到达），
                         * 省掉边触发下"读到 EAGAIN"的额外一次 syscall；内核仍有数据时水平触发
                         * 会立即再报事件，半包语义不变。监听 fd 仍为边触发（排空 backlog）。 */
                        ev.events = EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR;
                        ev.data.fd = client_fd;
                        /* 高负载下 fd/事件资源耗尽时 epoll_ctl 会失败。
                         * 原实现忽略返回值：该 fd 既不进 epoll 也不会被读，
                         * 永远挂在那直到对端超时——连接悬挂 + fd 泄漏。 */
                        if (epoll_ctl(server->epoll_fd, EPOLL_CTL_ADD, client_fd, &ev) == -1) {
                            nl_log_localized(NL_LOG_WARN, NL_LOGMSG_EPOLL_CTL_ADD,
                                             "Linux: epoll_ctl(ADD) failed, rejecting connection: %s", strerror(errno));
                            close(client_fd);
                            continue;
                        }
                        server->active_count++;   /* 仅观测：不参与准入判断 */
                        /* A4：登记空闲时间戳；新连接到来时清掉复用缓冲的上一连接残留 */
                        legacy_idle_touch(client_fd, peer);
                        if (legacy_req) nl_buffer_clear(legacy_req);
                    }
                }
            } else {
                // Legacy single-thread path: handle data events
                if (server->events[i].events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) {
                    /* 对端已 FIN：其发送的数据必在接收缓冲，先读干再分类打日志
                     * （半开/非法/收齐未响应 vs 空连接 vs 正常 keep-alive 结束）。 */
                    char tbuf[BUFFER_SIZE];
                    ssize_t rn;
                    size_t fresh = 0;
                    while (fresh < sizeof(tbuf) &&
                           (rn = read(fd, tbuf + fresh, sizeof(tbuf) - fresh)) > 0) fresh += (size_t)rn;
                    nl_buffer_t *partial = nl_pending_take(&pending, fd);
                    size_t total = fresh + (partial ? nl_buffer_size(partial) : 0);
                    nl_buffer_destroy(partial);
                    int seen = legacy_idle_seen(fd);
                    if (fresh > 0) {
                        char hpath[1024] = {0};
                        nl_http_method_t hmethod = NL_METHOD_GET;
                        const char* hbody = NULL;
                        size_t hbody_size = 0;
                        int hprc = parse_http_request(tbuf, &fresh, sizeof(tbuf), hpath, sizeof(hpath),
                                                       &hmethod, &hbody, &hbody_size);
                        char peer[64];
                        if (hprc == NL_PARSE_BAD) {
                            char preview[65];
                            size_t pv = fresh < 64 ? fresh : 64;
                            for (size_t pi = 0; pi < pv; pi++) {
                                unsigned char c = (unsigned char)tbuf[pi];
                                preview[pi] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
                            }
                            preview[pv] = '\0';
                            nl_log_localized(NL_LOG_WARN, NL_LOGMSG_BAD_PEER_CLOSED,
                                             "Bad request(%zuB, peer closed before 400): %.64s <- %s",
                                             fresh, preview, nl_filesrv_peer_str(fd, peer, sizeof(peer)));
                        } else if (hprc == NL_PARSE_INCOMPLETE_HDR || hprc == NL_PARSE_INCOMPLETE_BODY) {
                            nl_filesrv_log_half_open(fd, total);
                        } else {
                            nl_log_localized(NL_LOG_INFO, NL_LOGMSG_PEER_CLOSED_UNANSWERED,
                                             "%s %s (peer closed before response) <- %s",
                                             nl_px_method_name((int)hmethod), hpath,
                                             nl_filesrv_peer_str(fd, peer, sizeof(peer)));
                        }
                    } else if (total > 0 && !seen) {
                        /* 更早 EPOLLIN 已缓存半截、本轮 FIN 无新数据 */
                        nl_filesrv_log_half_open(fd, total);
                    } else if (!seen) {
                        nl_filesrv_log_empty(fd);
                    }
                    legacy_idle_del(fd); if (server->active_count) server->active_count--;  /* 观测计数配对递减 */
                    close(fd);
                    if (legacy_req) nl_buffer_clear(legacy_req);
                    continue;
                }

                if (server->handler && (server->events[i].events & EPOLLIN)) {
                    nl_buffer_t *partial = nl_pending_take(&pending, fd);
                    if (partial) {
                        nl_buffer_destroy(legacy_req);
                        legacy_req = partial;
                    }
                    if (!legacy_req) legacy_req = nl_buffer_create(BUFFER_SIZE);
                    nl_buffer_t* req = legacy_req;
                    if (!req) {
                        legacy_idle_del(fd);
                        if (server->active_count) server->active_count--;
                        close(fd);
                        continue;
                    }

                    char buf[BUFFER_SIZE];
                    int done = 0;
                    int peer_closed = 0;   /* 对端 FIN：缓冲里可能已有完整请求，先处理再关 */
                    int fd_alive = 1;      /* 读出错路径会自行关闭 fd，置 0 阻断后续处理 */
                    while (!done && req->length < req->capacity) {
                        ssize_t n = read(fd, buf, req->capacity - req->length);
                        if (n > 0) {
                            done = 1;   /* 水平触发：一次 read 后先解析，余量由下一次事件驱动 */
                            nl_buffer_write(req, buf, (size_t)n);
                            legacy_idle_touch(fd, NULL);   /* A4：收到数据刷新空闲时间戳 */
                        } else if (n == 0) {
                            /* 对端关闭写侧。原实现立即清缓冲+close，若请求此时已收齐
                             * 就永远不会被响应。改为只标记，跳出读循环后由下方解析
                             * 决定：完整则先回响应，半截才丢弃。 */
                            peer_closed = 1;
                            done = 1;
                        } else if (n < 0) {
                            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                                done = 1;
                            } else {
                                legacy_idle_del(fd); if (server->active_count) server->active_count--;  /* 观测计数配对递减 */
                                if (req) nl_buffer_clear(req);
                                close(fd);
                                fd_alive = 0;
                                done = 1;
                            }
                        }
                    }

                    if (fd_alive && nl_buffer_size(req) > 0) {
                        char path[1024] = {0};
                        nl_http_method_t method = NL_METHOD_GET;
                        const char* body = NULL;
                        size_t body_size = 0;

                        int prc = parse_http_request(req->data, &req->length, req->capacity,
                                                     path, sizeof(path), &method, &body, &body_size);
                        if (prc == NL_PARSE_INCOMPLETE_HDR || prc == NL_PARSE_INCOMPLETE_BODY) {
                            /* 未收齐：保留缓冲等下一次 EPOLLIN 追加，静默由 idle 扫描兜底（A4）。
                             * 但对端已 FIN，不会再有数据 → 半截请求只能丢弃并回收 fd。 */
                            if (peer_closed || nl_pending_save(&pending, fd, &legacy_req)) {
                                /* 半开连接警报：收到部分请求后对端 FIN，请求无法完成 */
                                nl_filesrv_log_half_open(fd, nl_buffer_size(req));
                                legacy_idle_del(fd); if (server->active_count) server->active_count--;
                                nl_buffer_clear(req);
                                close(fd);
                            }
                        } else if (prc == NL_PARSE_BAD) {
                            /* 非法请求（A7/A8/A9）：400 后关闭，不再当 GET 照常 200。
                             * 垃圾请求警报由共享层统一出口打（状态码 + 预览 + 对端）。 */
                            nl_filesrv_log_bad_request(fd, req->data, nl_buffer_size(req));
                            const char* bad =
                                "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n"
                                "Connection: close\r\n\r\n";
                            if (write(fd, bad, strlen(bad)) < 0) { /* best-effort */ }
                            legacy_idle_del(fd); if (server->active_count) server->active_count--;  /* 观测计数配对递减 */
                            nl_buffer_clear(req);
                            close(fd);
                        } else {
                        char* response = NULL;
                        size_t response_len = 0;
                        int acc_denied = 0;

                        /* 全局访问控制（nl_server_set_access）：进 handler 前拦截；
                         * 未挂载时指针判空，零开销走原路径 */
                        if (server->access) {
                            char pip[64], axh[192];
                            pip[0] = '\0';
                            if (nl_access_needs_peer(server->access))
                                nl_access_peer_ip((intptr_t)fd, pip, sizeof(pip));
                            int ast = nl_access_check(server->access, pip,
                                                      req->data, nl_buffer_size(req),
                                                      axh, sizeof(axh));
                            if (ast) {
                                nl_access_deny_response(ast, axh, &response, &response_len);
                                acc_denied = 1;
                            }
                        }
                        if (!acc_denied) {
                        if (server->rest &&
                            nl_rest_serve_from(server->rest, req->data, nl_buffer_size(req),
                                          (intptr_t)fd,
                                          &response, &response_len) == NL_REST_DONE) {
                            /* REST 分发已生成完整响应（日志/发送/keepalive 走下方公共路径） */
                        } else {
                            server->handler(path, method, body, body_size, &response, &response_len, server->user_data);
                        }
                        }

                        /* 正常请求访问日志：复用 accept4 缓存的对端地址（连接级
                         * 一次格式化），避免每请求一次 getpeername。 */
                        char log_peer[64];
                        const char* cached_peer = legacy_idle_peer(fd, log_peer,
                                                                   sizeof(log_peer))
                                                  ? log_peer : NULL;
                        nl_filesrv_log_request_peer(fd, cached_peer, (int)method,
                                                    path, response, response_len);

                        // BUG-002: 契约要求 *response 必须堆分配（malloc/calloc/realloc）。
                        // 服务端在此处 free(response)：若 handler 传字符串字面量/静态数组
                        // 会触发 free(): invalid pointer。无响应时 handler 须置 *response = NULL。
                        int close_conn = 1;
                        if (response && response_len > 0) {
                            if (write(fd, response, response_len) < 0) { /* best-effort */ }
                            /* legacy keep-alive：请求为 HTTP/1.1 且无 Connection: close、
                             * 响应也未声明 close → 复用连接（原实现固定响应后关闭）。
                             * 对端已 FIN 时无法复用，必须关。 */
                            close_conn = peer_closed ||
                                         !legacy_req_keepalive(req) ||
                                         legacy_resp_declares_close(response, response_len);
                            free(response);
                        }

                        if (close_conn) {
                            legacy_idle_del(fd); if (server->active_count) server->active_count--;  /* 观测计数配对递减 */
                            nl_buffer_clear(req);
                            close(fd);
                        } else {
                            legacy_idle_mark_seen(fd);   /* 已服务过请求：关闭时不再当空连接警报 */
                            nl_buffer_clear(req);   /* 复用：本请求已消费，等下一请求 */
                        }
                        }
                    }
                    else if (fd_alive && peer_closed) {
                        /* 对端 FIN 且缓冲为空：回收 fd（原实现此分支只清缓冲，
                         * 连接会一直挂在 epoll 里直到 idle 扫描超时）。
                         * 未服务过请求即关 → 空连接警报；正常 keep-alive 结束静默。 */
                        if (!legacy_idle_seen(fd)) {
                            nl_filesrv_log_empty(fd);
                        }
                        legacy_idle_del(fd); if (server->active_count) server->active_count--;
                        nl_buffer_clear(req);
                        close(fd);
                    }
                    else {
                        nl_buffer_clear(req);   // 无数据事件：归还线程本地缓冲
                    }
                }
            }
        }
    }

    nl_pending_clear(&pending);
    nl_buffer_destroy(legacy_req);  // 第205轮性能：线程本地复用缓冲退出时释放
    legacy_idle_release();          // 按需扩容的空闲表随线程释放
    return NULL;
}

static void worker_handle_connection(nl_server_t* server, int fd, const char* peer,
                                     nl_buffer_t* req) {
    // 第205轮性能：请求缓冲由 worker_thread 线程级复用（每线程一个），
    // 连接入口清空等价于旧的每连接 nl_buffer_create —— 消除每连接
    // calloc(结构体)+malloc(BUFFER_SIZE)+mutex_init 的开销。
    // 语义不变：容量同为 BUFFER_SIZE，nl_buffer_write 满即截断的行为一致。
    if (!req) {
        if (server->active_count) server->active_count--;   /* 与入队时的递增配对 */
        close(fd);
        return;
    }
    nl_buffer_clear(req);

    char buf[BUFFER_SIZE];
    // Read requests until the peer closes (supports HTTP keep-alive).
    // poll() with a timeout avoids blocking forever on an idle socket.
    int idle_ms = 30000;
    int served = 0;   /* 已服务过至少一个完整请求（退出时空连接警报判定） */
    while (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
        int have_data = 0;
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        int pr = poll(&pfd, 1, idle_ms);
        if (pr == -1) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            have_data = (nl_buffer_size(req) > 0);
        } else if (pfd.revents & (POLLIN | POLLRDNORM)) {
            have_data = 1;
        }

        if (have_data) {
            ssize_t n = read(fd, buf, req->capacity - req->length);
            if (n > 0) {
                nl_buffer_write(req, buf, (size_t)n);
            } else if (n == 0) {
                break;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                break;
            }
        }

        // When data is buffered, parse and respond (keep-alive continues).
        if (nl_buffer_size(req) > 0 && server->handler) {
            char path[1024] = {0};
            nl_http_method_t method = NL_METHOD_GET;
            const char* body = NULL;
            size_t body_size = 0;

            int prc = parse_http_request(req->data, &req->length, req->capacity,
                                         path, sizeof(path), &method, &body, &body_size);
            if (prc == NL_PARSE_INCOMPLETE_HDR || prc == NL_PARSE_INCOMPLETE_BODY) {
                /* 未收齐：保留缓冲继续等（下轮 poll；30s 超时兜底，A4/A7/A8） */
            } else if (prc == NL_PARSE_BAD) {
                /* 非法请求（A7/A8/A9）：400 后关闭，不再当 GET 照常 200。
                 * 垃圾请求警报由共享层统一出口打（状态码 + 预览 + 对端）。 */
                nl_filesrv_log_bad_request(fd, req->data, nl_buffer_size(req));
                const char* bad =
                    "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n"
                    "Connection: close\r\n\r\n";
                size_t blen = strlen(bad);
                ssize_t total = 0;
                while (total < (ssize_t)blen) {
                    ssize_t w = write(fd, bad + total, blen - total);
                    if (w <= 0) break;
                    total += w;
                }
                nl_buffer_clear(req);   /* 400 已处置：清缓冲防退出时重复报"半开" */
                served = 1;            /* 已处置过请求：不再报"空连接" */
                break;
            } else {
            char* response = NULL;
            size_t response_len = 0;
            int acc_denied = 0;

            /* 全局访问控制（nl_server_set_access）：进 handler 前拦截；
             * 未挂载时指针判空，零开销走原路径 */
            if (server->access) {
                char pip[64], axh[192];
                pip[0] = '\0';
                if (nl_access_needs_peer(server->access))
                    nl_access_peer_ip((intptr_t)fd, pip, sizeof(pip));
                int ast = nl_access_check(server->access, pip,
                                          req->data, nl_buffer_size(req),
                                          axh, sizeof(axh));
                if (ast) {
                    nl_access_deny_response(ast, axh, &response, &response_len);
                    acc_denied = 1;
                }
            }
            if (!acc_denied) {
            if (server->rest &&
                nl_rest_serve_from(server->rest, req->data, nl_buffer_size(req),
                              (intptr_t)fd,
                              &response, &response_len) == NL_REST_DONE) {
                /* REST 分发已生成完整响应 */
            } else {
                server->handler(path, method, body, body_size, &response, &response_len, server->user_data);
            }
            }

            /* 正常请求访问日志：复用 accept4 缓存的对端地址。 */
            nl_filesrv_log_request_peer(fd, peer, (int)method, path,
                                        response, response_len);

            // BUG-002: *response 必须堆分配；服务端 free(response) 前不做字面量/静态缓冲校验。
            if (response && response_len > 0) {
                ssize_t total = 0;
                while (total < (ssize_t)response_len) {
                    ssize_t w = write(fd, response + total, response_len - total);
                    if (w <= 0) break;
                    total += w;
                }
                free(response);
            }
            served = 1;
            nl_buffer_clear(req);
            }
        }

        // Stop looping when the peer closed or we idled out.
        if (!have_data || pr == 0) break;
    }

    /* 关闭原因日志：退出时缓冲仍有数据 = 请求没收齐（对端 FIN/30s 超时）
     * → 半开警报；缓冲空且从未服务过请求 → 空连接警报；正常结束静默。 */
    if (nl_buffer_size(req) > 0) {
        nl_filesrv_log_half_open(fd, nl_buffer_size(req));
    } else if (!served) {
        nl_filesrv_log_empty(fd);
    }

    if (server->active_count) server->active_count--;   /* 与入队时的递增配对 */
    close(fd);
    // 第205轮性能：req 归 worker_thread 所有，跨连接复用，此处不再 destroy。
}

static void* worker_thread(void* arg) {
    nl_server_t* server = (nl_server_t*)arg;

#if !defined(_WIN32)
    // A1：half-open 对端首帧 write 即触发 SIGPIPE 杀死进程，全局忽略
    signal(SIGPIPE, SIG_IGN);
#endif

    // 第205轮性能：请求缓冲线程本地复用 —— 每个 worker 线程仅创建一次，
    // 传入 worker_handle_connection 后跨连接复用（入口 nl_buffer_clear），
    // 消除旧实现每连接一次 nl_buffer_create/destroy（calloc+malloc+mutex init）。
    nl_buffer_t* req = nl_buffer_create(BUFFER_SIZE);

    while (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
        nl_worker_item_t item;
        pthread_mutex_lock(&server->queue_lock);
        while (server->queue_count == 0 && __atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
            pthread_cond_wait(&server->queue_not_empty, &server->queue_lock);
        }
        if (!__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
            pthread_mutex_unlock(&server->queue_lock);
            break;
        }
        item = server->queue[server->queue_head];
        server->queue_head = (server->queue_head + 1) % server->queue_max;
        server->queue_count--;
        pthread_cond_signal(&server->queue_not_full);
        pthread_mutex_unlock(&server->queue_lock);

        worker_handle_connection(server, item.fd, item.peer, req);
    }

    nl_buffer_destroy(req);
    return NULL;
}

static void stop_worker_pool(nl_server_t* server) {
    if (!server->pool_used) return;
    pthread_mutex_lock(&server->queue_lock);
    __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);
    for (int i = 0; i < server->queue_count; i++) {
        int fd = server->queue[server->queue_head].fd;
        server->queue_head = (server->queue_head + 1) % server->queue_max;
        if (fd > 0) {
            if (server->active_count) server->active_count--;   /* 入队时已递增，此处配对 */
            close(fd);
        }
    }
    server->queue_count = 0;
    pthread_cond_broadcast(&server->queue_not_empty);
    pthread_cond_broadcast(&server->queue_not_full);
    pthread_mutex_unlock(&server->queue_lock);
    for (int i = 0; i < server->num_workers; i++) {
        pthread_join(server->workers[i], NULL);
    }
    pthread_cond_destroy(&server->queue_not_empty);
    pthread_cond_destroy(&server->queue_not_full);
    pthread_mutex_destroy(&server->queue_lock);
    free(server->queue);
    free(server->workers);
    server->queue = NULL;
    server->workers = NULL;
    server->num_workers = 0;
    server->pool_used = 0;
}

static void cleanup_start_failure(nl_server_t* server) {
    stop_worker_pool(server);
}

int nl_server_start(nl_server_t* server) {
    if (!server) return NL_EINVAL;
    
    int pool_created = 0;
    
    if (server->protocol == NL_PROTO_TCP || server->protocol == NL_PROTO_HTTP || 
        server->protocol == NL_PROTO_WEBSOCKET) {
        if (listen(server->fd, SOMAXCONN) == -1) {
            nl_log(NL_LOG_ERROR, "Linux: listen() failed: %s", strerror(errno));
            return NL_ERROR;
        }
        
        int use_pool = (server->worker_pool_enabled && server->protocol != NL_PROTO_UDP) ? 1 : 0;
        int target = (server->concurrency >= 1 && server->concurrency <= MAX_CONCURRENCY)
                     ? server->concurrency : DEFAULT_CONCURRENCY;
        if (use_pool && !server->pool_used) {
            server->num_workers = target;
            server->queue_max = MAX_WORKER_QUEUE;
            server->queue_head = 0;
            server->queue_tail = 0;
            server->queue_count = 0;
            server->queue = calloc((size_t)server->queue_max, sizeof(nl_worker_item_t));
            server->workers = calloc((size_t)server->num_workers, sizeof(pthread_t));
            if (!server->queue || !server->workers) {
                free(server->queue);
                free(server->workers);
                server->queue = NULL;
                server->workers = NULL;
                server->num_workers = 0;
                nl_log(NL_LOG_ERROR, "Linux: failed to allocate worker pool");
                return NL_ERROR;
            }
            pthread_mutex_init(&server->queue_lock, NULL);
            pthread_cond_init(&server->queue_not_empty, NULL);
            pthread_cond_init(&server->queue_not_full, NULL);
            server->pool_used = 1;
            pool_created = 1;
            __atomic_store_n(&server->running, 1, __ATOMIC_RELAXED);
            for (int i = 0; i < server->num_workers; i++) {
                if (nl_thread_create(&server->workers[i], worker_thread, server) != 0) {
                    cleanup_start_failure(server);
                    nl_log(NL_LOG_ERROR, "Linux: failed to create worker thread %d", i);
                    return NL_ERROR;
                }
            }
        }
    }
    
    struct epoll_event ev;
    ev.events = EPOLLIN | EPOLLET;
    ev.data.fd = server->fd;
    
    if (epoll_ctl(server->epoll_fd, EPOLL_CTL_ADD, server->fd, &ev) == -1) {
        nl_log(NL_LOG_ERROR, "Linux: epoll_ctl() failed: %s", strerror(errno));
        if (pool_created) stop_worker_pool(server);
        return NL_ERROR;
    }
    
    // P0 修复：running 必须无条件置位。UDP 等无 worker pool 的协议
    // pool_created 恒为 0，若包在 if 内，listener_thread 的 while(server->running)
    // 会立即退出，事件循环永远进不去（UDP 收包 0）。与 Windows 版行为对齐。
    __atomic_store_n(&server->running, 1, __ATOMIC_RELAXED);
    if (nl_thread_create(&server->thread_id, listener_thread, server) != 0) {
        __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);
        if (pool_created) stop_worker_pool(server);
        return NL_ERROR;
    }
    
    nl_log(NL_LOG_INFO, "Linux: Server started (epoll), fd=%d, workers=%d",
              server->fd, server->pool_used ? server->num_workers : 0);
    return NL_OK;
}

void nl_server_stop(nl_server_t* server) {
    if (!server) return;
    __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);
    stop_worker_pool(server);

    /* 根治停止竞态：先 join 监听线程，再关 listen fd。旧顺序先 close(fd)
     * 后 join——监听线程可能正阻塞在 accept()（或刚从 epoll_wait 醒来），
     * 拿已关闭的 fd 调 accept 返回 EBADF，被当 ERROR 弹出：正常关机
     * 看起来像出错。running=0 后监听线程最多一个 epoll_wait 超时（100ms）
     * 即退出循环，join 有界。 */
    if (server->thread_id) {
        pthread_join(server->thread_id, NULL);
        server->thread_id = 0;
    }
    if (server->fd != -1) {
        close(server->fd);
        server->fd = -1;
    }
    nl_log(NL_LOG_INFO, "Linux: Server stopped");
}

int nl_server_set_concurrency(nl_server_t* server, int threads) {
    if (!server) return NL_EINVAL;
    if (threads <= 0 || threads > MAX_CONCURRENCY) return NL_EINVAL;
    server->concurrency = threads;
    return NL_OK;
}

int nl_server_start_workers(nl_server_t* server) {
    if (!server) return NL_EINVAL;
    if (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) return NL_ERROR;
    server->worker_pool_enabled = 1;
    return NL_OK;
}

nl_server_t* nl_server_create(nl_protocol_t protocol, int port) {
    nl_server_t* server = calloc(1, sizeof(nl_server_t));
    if (!server) return NULL;
    
    server->protocol = protocol;
    server->port = port;
    server->concurrency = 0;
    server->num_workers = 0;
    server->pool_used = 0;
    server->epoll_fd = epoll_create1(0);
    
    if (server->epoll_fd == -1) {
        free(server);
        return NULL;
    }
    
    if (protocol == NL_PROTO_TCP || protocol == NL_PROTO_HTTP || protocol == NL_PROTO_WEBSOCKET) {
        server->fd = socket(AF_INET, SOCK_STREAM, 0);
    } else {
        server->fd = socket(AF_INET, SOCK_DGRAM, 0);
    }
    
    if (server->fd == -1) {
        close(server->epoll_fd);
        free(server);
        return NULL;
    }
    
    set_reuseaddr(server->fd);
    set_nonblocking(server->fd);
    
    if (protocol == NL_PROTO_TCP || protocol == NL_PROTO_HTTP || protocol == NL_PROTO_WEBSOCKET) {
        set_tcp_nodelay(server->fd, 1);
        set_tcp_keepalive(server->fd, 1, 7200, 75, 9);
    }
    
    set_buffer_sizes(server->fd, NL_DEFAULT_SOCK_BUF, NL_DEFAULT_SOCK_BUF);
    
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);
    
    if (bind(server->fd, (struct sockaddr*)&addr, sizeof(addr)) == -1) {
        close(server->fd);
        close(server->epoll_fd);
        free(server);
        return NULL;
    }
    
    nl_log(NL_LOG_INFO, "Linux: Server created on port %d (epoll)", port);
    return server;
}

void nl_server_destroy(nl_server_t* server) {
    if (!server) return;
    /* Signal the listener thread to stop BEFORE touching its fds, otherwise
     * it blocks on epoll_wait() and we leak the thread + UAF on free(server). */
    __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);
    if (server->pool_used) stop_worker_pool(server);
    if (server->fd != -1) close(server->fd);
    if (server->epoll_fd != -1) close(server->epoll_fd);
    /* Join the listener thread so it cannot run after free(server) below.
     * stop() 已 join 过时 thread_id 已被清零，避免重复 join 已失效的线程句柄。 */
    if (server->thread_id) pthread_join(server->thread_id, NULL);
    free(server);
}

void nl_server_set_rest(nl_server_t* server, nl_rest_router_t* router) {
    if (server) server->rest = router;   /* 不接管所有权：调用方负责销毁 */
}

void nl_server_set_access(nl_server_t* server, nl_access_t* acc) {
    if (server) server->access = acc;    /* 不接管所有权：调用方负责销毁 */
}

void nl_server_set_handler(nl_server_t* server, nl_request_handler handler, void* user_data) {
    if (!server) return;
    server->handler = handler;
    server->user_data = user_data;
}

void nl_server_set_udp_handler(nl_server_t* server, nl_udp_message_handler handler, void* user_data) {
    if (!server) return;
    server->udp_handler = handler;
    server->user_data = user_data;
}

void nl_server_set_udp_handler_v2(nl_server_t* server, nl_udp_message_handler_v2 handler, void* user_data) {
    if (!server) return;
    server->udp_handler_v2 = handler;
    server->user_data = user_data;
}

int nl_server_set_option(nl_server_t* server, nl_socket_option_t option, int value) {
    if (!server || server->fd == -1) return NL_EINVAL;
    
    int result = 0;
    
    switch (option) {
        case NL_OPT_TCP_NODELAY:
            result = set_tcp_nodelay(server->fd, value);
            break;
        case NL_OPT_TCP_KEEPALIVE:
            result = set_tcp_keepalive(server->fd, value, 0, 0, 0);
            break;
        case NL_OPT_SO_SNDBUF:
            result = setsockopt(server->fd, SOL_SOCKET, SO_SNDBUF, &value, sizeof(value));
            break;
        case NL_OPT_SO_RCVBUF:
            result = setsockopt(server->fd, SOL_SOCKET, SO_RCVBUF, &value, sizeof(value));
            break;
        case NL_OPT_SO_REUSEADDR:
            result = set_reuseaddr(server->fd);
            break;
        case NL_OPT_SO_REUSEPORT:
            result = set_reuseport(server->fd);
            break;
        case NL_OPT_SO_BROADCAST:
            result = set_broadcast(server->fd, value);
            break;
        case NL_OPT_CONCURRENCY:
            result = (nl_server_set_concurrency(server, value) == NL_OK) ? 0 : -1;
            break;
        default:
            return NL_ENOTSUPPORTED;
    }
    
    return (result == 0) ? NL_OK : NL_ERROR;
}

int nl_server_get_option(nl_server_t* server, nl_socket_option_t option, int* value) {
    if (!server || server->fd == -1 || !value) return NL_EINVAL;
    
    socklen_t len = sizeof(*value);
    
    switch (option) {
        case NL_OPT_TCP_NODELAY:
            if (getsockopt(server->fd, IPPROTO_TCP, TCP_NODELAY, value, &len) == -1) {
                return NL_ERROR;
            }
            break;
        case NL_OPT_SO_SNDBUF:
            if (getsockopt(server->fd, SOL_SOCKET, SO_SNDBUF, value, &len) == -1) {
                return NL_ERROR;
            }
            break;
        case NL_OPT_SO_RCVBUF:
            if (getsockopt(server->fd, SOL_SOCKET, SO_RCVBUF, value, &len) == -1) {
                return NL_ERROR;
            }
            break;
        case NL_OPT_CONCURRENCY:
            *value = (server->concurrency >= 1 && server->concurrency <= MAX_CONCURRENCY)
                     ? server->concurrency : DEFAULT_CONCURRENCY;
            break;
        default:
            return NL_ENOTSUPPORTED;
    }
    
    return NL_OK;
}

int nl_server_get_fd(nl_server_t* server) {
    return (server && server->fd != -1) ? server->fd : -1;
}

nl_client_t* nl_client_create(nl_protocol_t protocol) {
    nl_client_t* client = calloc(1, sizeof(nl_client_t));
    if (!client) return NULL;
    
    client->protocol = protocol;
    
    if (protocol == NL_PROTO_TCP || protocol == NL_PROTO_HTTP || protocol == NL_PROTO_WEBSOCKET) {
        client->fd = socket(AF_INET, SOCK_STREAM, 0);
    } else {
        client->fd = socket(AF_INET, SOCK_DGRAM, 0);
    }
    
    if (client->fd == -1) {
        free(client);
        return NULL;
    }
    
    if (protocol == NL_PROTO_TCP || protocol == NL_PROTO_HTTP || protocol == NL_PROTO_WEBSOCKET) {
        set_tcp_nodelay(client->fd, 1);
    }
    
    set_buffer_sizes(client->fd, NL_DEFAULT_SOCK_BUF, NL_DEFAULT_SOCK_BUF);
    nl_log(NL_LOG_DEBUG, "Linux: Client created (socket=%d)", client->fd);
    return client;
}

void nl_client_destroy(nl_client_t* client) {
    if (!client) return;
    if (client->fd != -1) close(client->fd);
    free(client);
}

/* 客户端连接：getaddrinfo 解析（域名/IPv4）+ 限时（5 秒）非阻塞 connect。
 * 成功恢复原阻塞标志（后续 nl_client_send/recv 语义不变）；失败返回 NL_ECONNECT。 */
int nl_client_connect(nl_client_t* client, const char* host, int port) {
    if (!client || !host) return NL_EINVAL;

    memset(&client->addr, 0, sizeof(client->addr));
    client->addr.sin_family = AF_INET;
    client->addr.sin_port = htons((uint16_t)port);

    char portbuf[16];
    snprintf(portbuf, sizeof(portbuf), "%d", port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    if (getaddrinfo(host, portbuf, &hints, &res) != 0 || !res) {
        nl_log(NL_LOG_ERROR, "Linux: resolve %s failed", host);
        return NL_ECONNECT;
    }
    memcpy(&client->addr, res->ai_addr, sizeof(client->addr));
    freeaddrinfo(res);

    int ok = 0;
    int fl = fcntl(client->fd, F_GETFL, 0);
    if (fl >= 0) fcntl(client->fd, F_SETFL, fl | O_NONBLOCK);
    if (connect(client->fd, (struct sockaddr*)&client->addr, sizeof(client->addr)) == 0) {
        ok = 1;
    } else if (errno == EINPROGRESS) {
        struct pollfd pfd;
        pfd.fd = client->fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int pr;
        do { pr = poll(&pfd, 1, 5000); } while (pr < 0 && errno == EINTR);
        if (pr > 0) {
            int err = 0;
            socklen_t el = sizeof(err);
            if (getsockopt(client->fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0)
                ok = 1;
        }
    }
    if (fl >= 0) fcntl(client->fd, F_SETFL, fl);   /* 恢复原阻塞标志 */
    if (!ok) {
        nl_log(NL_LOG_ERROR, "Linux: connect() to %s:%d failed/timeout", host, port);
        return NL_ECONNECT;
    }

    client->connected = 1;
    nl_log(NL_LOG_INFO, "Linux: Client connected to %s:%d", host, port);
    return NL_OK;
}

void nl_client_disconnect(nl_client_t* client) {
    if (!client) return;
    if (client->fd != -1) {
        close(client->fd);
        client->fd = -1;
    }
    client->connected = 0;
}

int nl_client_send(nl_client_t* client, const void* data, size_t len) {
    if (!client || !data) return NL_EINVAL;
    
    ssize_t sent = send(client->fd, data, len, 0);
    if (sent == -1) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return NL_EAGAIN;
        return NL_ERROR;
    }
    
    return (int)sent;
}

int nl_client_recv(nl_client_t* client, void* buf, size_t len) {
    if (!client || !buf) return NL_EINVAL;
    
    ssize_t received = recv(client->fd, buf, len, 0);
    if (received == -1) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return NL_EAGAIN;
        return NL_ERROR;
    }
    if (received == 0) return NL_ECLOSED;
    
    return (int)received;
}

int nl_client_send_to(nl_client_t* client, const char* host, int port, const void* data, size_t len) {
    if (!client || !host || !data) return NL_EINVAL;
    
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    
    if (inet_pton(AF_INET, host, &addr.sin_addr) <= 0) {
        struct hostent* he = gethostbyname(host);
        if (!he) return NL_ECONNECT;
        memcpy(&addr.sin_addr, he->h_addr_list[0], he->h_length);
    }
    
    ssize_t sent = sendto(client->fd, data, len, 0, (struct sockaddr*)&addr, sizeof(addr));
    if (sent == -1) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return NL_EAGAIN;
        return NL_ERROR;
    }
    
    return (int)sent;
}

int nl_client_recv_from(nl_client_t* client, void* buf, size_t len, char* from_addr, size_t addr_len, int* from_port) {
    if (!client || !buf) return NL_EINVAL;
    
    struct sockaddr_in addr;
    socklen_t addr_len_struct = sizeof(addr);
    
    ssize_t received = recvfrom(client->fd, buf, len, 0, (struct sockaddr*)&addr, &addr_len_struct);
    if (received == -1) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return NL_EAGAIN;
        return NL_ERROR;
    }
    
    if (from_addr) {
        inet_ntop(AF_INET, &addr.sin_addr, from_addr, addr_len);
    }
    if (from_port) {
        *from_port = ntohs(addr.sin_port);
    }
    
    return (int)received;
}

int nl_client_set_option(nl_client_t* client, nl_socket_option_t option, int value) {
    if (!client || client->fd == -1) return NL_EINVAL;
    
    int result = 0;
    
    switch (option) {
        case NL_OPT_TCP_NODELAY:
            result = set_tcp_nodelay(client->fd, value);
            break;
        case NL_OPT_SO_SNDBUF:
            result = setsockopt(client->fd, SOL_SOCKET, SO_SNDBUF, &value, sizeof(value));
            break;
        case NL_OPT_SO_RCVBUF:
            result = setsockopt(client->fd, SOL_SOCKET, SO_RCVBUF, &value, sizeof(value));
            break;
        case NL_OPT_SO_REUSEADDR:
            result = set_reuseaddr(client->fd);
            break;
        case NL_OPT_SO_REUSEPORT:
            result = set_reuseport(client->fd);
            break;
        case NL_OPT_SO_BROADCAST:
            result = set_broadcast(client->fd, value);
            break;
        case NL_OPT_RCVTIMEO_MS: {
            /* 6f：慢对端不再无限占用调用线程；0 恢复阻塞默认 */
            struct timeval tv;
            int ms = value > 0 ? value : 0;
            tv.tv_sec = ms / 1000;
            tv.tv_usec = (ms % 1000) * 1000;
            result = setsockopt(client->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            break;
        }
        case NL_OPT_SNDTIMEO_MS: {
            struct timeval tv;
            int ms = value > 0 ? value : 0;
            tv.tv_sec = ms / 1000;
            tv.tv_usec = (ms % 1000) * 1000;
            result = setsockopt(client->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            break;
        }
        default:
            return NL_ENOTSUPPORTED;
    }
    
    return (result == 0) ? NL_OK : NL_ERROR;
}

int nl_client_get_option(nl_client_t* client, nl_socket_option_t option, int* value) {
    if (!client || client->fd == -1 || !value) return NL_EINVAL;
    
    socklen_t len = sizeof(*value);
    
    switch (option) {
        case NL_OPT_TCP_NODELAY:
            if (getsockopt(client->fd, IPPROTO_TCP, TCP_NODELAY, value, &len) == -1) {
                return NL_ERROR;
            }
            break;
        case NL_OPT_SO_SNDBUF:
            if (getsockopt(client->fd, SOL_SOCKET, SO_SNDBUF, value, &len) == -1) {
                return NL_ERROR;
            }
            break;
        case NL_OPT_SO_RCVBUF:
            if (getsockopt(client->fd, SOL_SOCKET, SO_RCVBUF, value, &len) == -1) {
                return NL_ERROR;
            }
            break;
        default:
            return NL_ENOTSUPPORTED;
    }
    
    return NL_OK;
}

int nl_client_get_fd(nl_client_t* client) {
    return (client && client->fd != -1) ? client->fd : -1;
}

nl_config_t* nl_config_create(void) {
    nl_config_t* config = calloc(1, sizeof(nl_config_t));
    if (!config) return NULL;
    pthread_mutex_init(&config->mutex, NULL);
    return config;
}

void nl_config_destroy(nl_config_t* config) {
    if (!config) return;
    pthread_mutex_destroy(&config->mutex);
    free(config);
}

int nl_config_load(nl_config_t* config, const char* path) {
    if (!config || !path) return NL_EINVAL;
    
    FILE* fp = fopen(path, "r");
    if (!fp) return NL_ERROR;
    
    pthread_mutex_lock(&config->mutex);
    config->count = 0;
    
    char line[256];
    while (fgets(line, sizeof(line), fp) && config->count < 100) {
        char* eq = strchr(line, '=');
        if (eq) {
            *eq = '\0';
            strncpy(config->data + config->count * 128, line, 64);
            strncpy(config->data + config->count * 128 + 64, eq + 1, 64);
            config->count++;
        }
    }
    
    pthread_mutex_unlock(&config->mutex);
    fclose(fp);
    
    nl_log(NL_LOG_INFO, "Linux: Config loaded from %s", path);
    return NL_OK;
}

int nl_config_save(nl_config_t* config, const char* path) {
    if (!config || !path) return NL_EINVAL;
    
    FILE* fp = fopen(path, "w");
    if (!fp) return NL_ERROR;
    
    pthread_mutex_lock(&config->mutex);
    
    for (int i = 0; i < config->count; i++) {
        fprintf(fp, "%s=%s\n", 
                config->data + i * 128,
                config->data + i * 128 + 64);
    }
    
    pthread_mutex_unlock(&config->mutex);
    fclose(fp);
    
    return NL_OK;
}

const char* nl_config_get(nl_config_t* config, const char* key) {
    if (!config || !key) return NULL;
    
    pthread_mutex_lock(&config->mutex);
    
    for (int i = 0; i < config->count; i++) {
        if (strcmp(config->data + i * 128, key) == 0) {
            pthread_mutex_unlock(&config->mutex);
            return config->data + i * 128 + 64;
        }
    }
    
    pthread_mutex_unlock(&config->mutex);
    return NULL;
}

void nl_config_set(nl_config_t* config, const char* key, const char* value) {
    if (!config || !key || !value) return;
    
    pthread_mutex_lock(&config->mutex);
    
    for (int i = 0; i < config->count; i++) {
        if (strcmp(config->data + i * 128, key) == 0) {
            // 用 snprintf 保证 NUL 终止并清空槽位残留（旧 token/密码不会被带出）
            snprintf(config->data + i * 128 + 64, 64, "%s", value);
            pthread_mutex_unlock(&config->mutex);
            return;
        }
    }
    
    if (config->count < 100) {
        snprintf(config->data + config->count * 128, 64, "%s", key);
        snprintf(config->data + config->count * 128 + 64, 64, "%s", value);
        config->count++;
    }
    
    pthread_mutex_unlock(&config->mutex);
}

nl_buffer_t* nl_buffer_create(size_t capacity) {
    nl_buffer_t* buffer = calloc(1, sizeof(nl_buffer_t));
    if (!buffer) return NULL;
    
    buffer->data = malloc(capacity);
    if (!buffer->data) {
        free(buffer);
        return NULL;
    }
    
    buffer->capacity = capacity;
    pthread_mutex_init(&buffer->mutex, NULL);
    return buffer;
}

void nl_buffer_destroy(nl_buffer_t* buffer) {
    if (!buffer) return;
    if (buffer->data) free(buffer->data);
    pthread_mutex_destroy(&buffer->mutex);
    free(buffer);
}

void nl_buffer_clear(nl_buffer_t* buffer) {
    if (!buffer) return;
    pthread_mutex_lock(&buffer->mutex);
    buffer->length = 0;
    pthread_mutex_unlock(&buffer->mutex);
}

size_t nl_buffer_write(nl_buffer_t* buffer, const void* data, size_t len) {
    if (!buffer || !data) return 0;
    
    pthread_mutex_lock(&buffer->mutex);
    
    if (buffer->length + len > buffer->capacity) {
        len = buffer->capacity - buffer->length;
    }
    
    if (len > 0) {
        memcpy(buffer->data + buffer->length, data, len);
        buffer->length += len;
    }
    
    pthread_mutex_unlock(&buffer->mutex);
    return len;
}

size_t nl_buffer_read(nl_buffer_t* buffer, void* data, size_t len) {
    if (!buffer || !data) return 0;
    
    pthread_mutex_lock(&buffer->mutex);
    
    if (len > buffer->length) {
        len = buffer->length;
    }
    
    if (len > 0) {
        memcpy(data, buffer->data, len);
        memmove(buffer->data, buffer->data + len, buffer->length - len);
        buffer->length -= len;
    }
    
    pthread_mutex_unlock(&buffer->mutex);
    return len;
}

size_t nl_buffer_size(nl_buffer_t* buffer) {
    if (!buffer) return 0;
    pthread_mutex_lock(&buffer->mutex);
    size_t size = buffer->length;
    pthread_mutex_unlock(&buffer->mutex);
    return size;
}

/* nl_log_set_level / nl_log_set_callback 已下沉到 src/common/nl_logsys.c */

const char* nl_version_string(void) {
    return NETLEAF_VERSION;
}

int nl_version_major(void) {
    return NETLEAF_VERSION_MAJOR;
}

int nl_version_minor(void) {
    return NETLEAF_VERSION_MINOR;
}

int nl_version_patch(void) {
    return NETLEAF_VERSION_PATCH;
}

// ================================================
// 高级服务器API - Linux实现
// ================================================

struct nl_file_server {
    char directory[4096];
    char index_file[256];
    int port;
    int sock;
    pthread_t thread;
    int running;
    int enable_easter_egg;
};

struct nl_route {
    char path[256];
    nl_http_method_t method;
    nl_http_handler_t handler;
    void* user_data;
    struct nl_route* next;
};

struct nl_router {
    struct nl_route* routes;
    char static_dir[4096];
    pthread_mutex_t mutex;
};

/* 第192轮：以下文件服务辅助已下沉 src/common/nl_filesrv.c（三平台一份实现）。
 * 保留旧名字的宏别名，全部调用点零改动。 */
#define get_file_extension nl_filesrv_ext
#define get_mime_type      nl_filesrv_mime
#define read_file          nl_filesrv_read
#define send_http_response nl_filesrv_send_response
#define send_http_error    nl_filesrv_send_error
#define send_418_response  nl_filesrv_send_teapot
#define is_april_fools_day nl_filesrv_is_teapot_day

static void* file_server_thread(void* arg) {
    nl_file_server_t* server = (nl_file_server_t*)arg;
    
    while (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        
        int client = accept(server->sock, (struct sockaddr*)&client_addr, &client_len);
        
        if (client < 0) {
            if (errno == EINTR) continue;
            // Use poll instead of busy-wait usleep
            struct pollfd pfd = { .fd = server->sock, .events = POLLIN };
            poll(&pfd, 1, 100);
            continue;
        }

        /* A4 同构：文件服务的阻塞 recv 原先无超时，静默连接会永久卡死整个
         * 单线程文件服务循环（router_server_thread 已加，此处漏加）。 */
        struct timeval frtv;
        frtv.tv_sec = 5;
        frtv.tv_usec = 0;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &frtv, sizeof(frtv));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &frtv, sizeof(frtv));

        char buffer[8192];
        ssize_t received = recv(client, buffer, sizeof(buffer) - 1, 0);
        
        if (received <= 0) {
            close(client);
            continue;
        }
        
        buffer[received] = '\0';
        
        char method[16], path[4096], protocol[32];
        size_t rl_len = strcspn(buffer, "\r\n");
        if (nl_px_parse_request_line(buffer, rl_len, method, sizeof(method),
                                     path, sizeof(path), protocol, sizeof(protocol)) != 0) {
            send_http_error(client, 400, "Bad Request");
            close(client);
            continue;
        }
        
        /* 第192轮：RFC 3986 端点规范化（剥 query/fragment、percent-decode、
         * dot-segment 归一）。非法端点 400，越根 403。 */
        char norm_path[4096];
        int uri_rc = nl_uri_normalize(path, norm_path, sizeof(norm_path));
        if (uri_rc != NL_URI_OK) {
            int esc = (uri_rc == NL_URI_ESCAPES);
            send_http_error(client, esc ? 403 : 400,
                            esc ? "Forbidden" : "Bad Request");
            close(client);
            continue;
        }

        if (server->enable_easter_egg && is_april_fools_day()) {
            const char* tea_path = "/tea";
            if (strncmp(norm_path, tea_path, strlen(tea_path)) == 0) {
                send_418_response(client);
                close(client);
                continue;
            }
        }

        /* 物理文件隔离：请求路径 → 磁盘的拼接统一经 nl_uri_resolve_file */
        char filepath[8192];
        int fr = nl_uri_resolve_file(server->directory, norm_path,
                                     filepath, sizeof(filepath));
        if (fr != NL_URI_OK) {
            int deny403 = (fr == NL_URI_ESCAPES || fr == NL_URI_EROOT);
            send_http_error(client, deny403 ? 403 : 400,
                            deny403 ? "Forbidden" : "Bad Request");
            close(client);
            continue;
        }

        // Check if it's a directory
        struct stat path_stat;
        if (stat(filepath, &path_stat) == 0 && S_ISDIR(path_stat.st_mode)) {
            char index_path[8192];
            /* 有界拼接：filepath/index_file 均可达缓冲上限，snprintf 会触发
             * -Wformat-truncation；改手写拼接并在放不下时直接判 404 */
            size_t fl = strlen(filepath), il = strlen(server->index_file);
            int fit = (fl + 1 + il + 1 <= sizeof(index_path));
            if (fit) {
                memcpy(index_path, filepath, fl); index_path[fl] = '/';
                memcpy(index_path + fl + 1, server->index_file, il + 1);
            }
            /* index_file 来自配置，拼接后仍做一次根目录隔离二次校验 */
            if (fit && stat(index_path, &path_stat) == 0 &&
                nl_uri_is_under(server->directory, index_path)) {
                strncpy(filepath, index_path, sizeof(filepath));
            } else {
                send_http_error(client, 404, "Not Found");
                close(client);
                continue;
            }
        }
        
        size_t file_size;
        char* file_content = read_file(filepath, &file_size);
        
        if (!file_content) {
            send_http_error(client, 404, "Not Found");
            close(client);
            continue;
        }
        
        char ext[32];
        get_file_extension(filepath, ext, sizeof(ext));
        const char* mime_type = get_mime_type(ext);
        
        send_http_response(client, mime_type, file_content, file_size);
        
        free(file_content);
        close(client);
    }
    
    return NULL;
}

nl_file_server_t* nl_file_server_create(const char* directory, int port) {
    if (!directory) return NULL;
    
    nl_file_server_t* server = (nl_file_server_t*)calloc(1, sizeof(nl_file_server_t));
    if (!server) return NULL;
    
    char full_dir[4096];
    if (realpath(directory, full_dir)) {
        strncpy(server->directory, full_dir, sizeof(server->directory));
    } else {
        strncpy(server->directory, directory, sizeof(server->directory));
    }
    server->directory[sizeof(server->directory) - 1] = '\0';
    
    strncpy(server->index_file, "index.html", sizeof(server->index_file));
    server->port = port;
    __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);
    
    return server;
}

void nl_file_server_destroy(nl_file_server_t* server) {
    if (!server) return;
    
    if (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
        nl_file_server_stop(server);
    }
    
    free(server);
}

int nl_file_server_start(nl_file_server_t* server) {
    if (!server) return -1;
    if (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) return 0;
    
    server->sock = socket(AF_INET, SOCK_STREAM, 0);
    if (server->sock < 0) {
        return -1;
    }
    
    int opt = 1;
    setsockopt(server->sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((unsigned short)server->port);
    
    if (bind(server->sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(server->sock);
        return -1;
    }
    
    if (listen(server->sock, SOMAXCONN) < 0) {
        close(server->sock);
        return -1;
    }
    
    __atomic_store_n(&server->running, 1, __ATOMIC_RELAXED);
    nl_thread_create(&server->thread, file_server_thread, server);
    return 0;
}

void nl_file_server_stop(nl_file_server_t* server) {
    if (!server || !__atomic_load_n(&server->running, __ATOMIC_RELAXED)) return;
    
    __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);
    
    pthread_join(server->thread, NULL);
    
    if (server->sock >= 0) {
        close(server->sock);
        server->sock = -1;
    }
}

void nl_file_server_set_index(nl_file_server_t* server, const char* index_file) {
    if (!server || !index_file) return;
    strncpy(server->index_file, index_file, sizeof(server->index_file) - 1);
    server->index_file[sizeof(server->index_file) - 1] = '\0';
}

void nl_file_server_set_easter_egg(nl_file_server_t* server, int enable) {
    if (!server) return;
    server->enable_easter_egg = enable;
}

static nl_file_server_t* g_simple_server = NULL;

int nl_serve_files(const char* directory, int port) {
    if (g_simple_server) {
        nl_file_server_stop(g_simple_server);
        nl_file_server_destroy(g_simple_server);
    }
    
    g_simple_server = nl_file_server_create(directory, port);
    if (!g_simple_server) return -1;
    
    return nl_file_server_start(g_simple_server);
}

// ================================================
// Router API - Linux实现
// ================================================

nl_router_t* nl_router_create(void) {
    nl_router_t* router = (nl_router_t*)calloc(1, sizeof(nl_router_t));
    if (!router) return NULL;
    
    pthread_mutex_init(&router->mutex, NULL);
    return router;
}

void nl_router_destroy(nl_router_t* router) {
    if (!router) return;
    
    pthread_mutex_lock(&router->mutex);
    struct nl_route* route = router->routes;
    while (route) {
        struct nl_route* next = route->next;
        free(route);
        route = next;
    }
    router->routes = NULL;
    pthread_mutex_unlock(&router->mutex);
    
    pthread_mutex_destroy(&router->mutex);
    free(router);
}

void nl_router_add_route(nl_router_t* router, const char* path, nl_http_method_t method, nl_http_handler_t handler, void* user_data) {
    if (!router || !path || !handler) return;
    
    struct nl_route* route = (struct nl_route*)calloc(1, sizeof(struct nl_route));
    if (!route) return;
    
    strncpy(route->path, path, sizeof(route->path) - 1);
    route->path[sizeof(route->path) - 1] = '\0';
    route->method = method;
    route->handler = handler;
    route->user_data = user_data;
    
    pthread_mutex_lock(&router->mutex);
    route->next = router->routes;
    router->routes = route;
    pthread_mutex_unlock(&router->mutex);
}

void nl_router_set_static_dir(nl_router_t* router, const char* directory) {
    if (!router) return;
    
    pthread_mutex_lock(&router->mutex);
    if (directory) {
        char full_dir[4096];
        if (realpath(directory, full_dir)) {
            strncpy(router->static_dir, full_dir, sizeof(router->static_dir));
        } else {
            strncpy(router->static_dir, directory, sizeof(router->static_dir));
        }
        router->static_dir[sizeof(router->static_dir) - 1] = '\0';
    } else {
        router->static_dir[0] = '\0';
    }
    pthread_mutex_unlock(&router->mutex);
}

static struct nl_route* router_find_route(nl_router_t* router, const char* path, nl_http_method_t method) {
    pthread_mutex_lock(&router->mutex);
    struct nl_route* route = router->routes;
    while (route) {
        if (route->method == method && strcmp(route->path, path) == 0) {
            pthread_mutex_unlock(&router->mutex);
            return route;
        }
        route = route->next;
    }
    pthread_mutex_unlock(&router->mutex);
    return NULL;
}

typedef struct {
    nl_router_t* router;
    int port;
    int sock;
    pthread_t thread;
    int running;
} router_server_t;

static void* router_server_thread(void* arg) {
    router_server_t* rs = (router_server_t*)arg;

    signal(SIGPIPE, SIG_IGN);   /* A1 同构：half-open 对端首帧 write 不再杀死进程 */

    while (__atomic_load_n(&rs->running, __ATOMIC_RELAXED)) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        
        int client = accept(rs->sock, (struct sockaddr*)&client_addr, &client_len);

        if (client < 0) {
            if (errno == EINTR) continue;
            // Use poll instead of busy-wait usleep
            struct pollfd pfd = { .fd = rs->sock, .events = POLLIN };
            poll(&pfd, 1, 100);
            continue;
        }

        /* A4：阻塞 recv 前设读写超时（沿用本文件既有 5s 约定），静默连接不再
         * 永久挂死本单线程 router 循环——原 recv 无超时，一个连上却不发数据
         * 的连接会卡死整个服务循环，后续连接全部得不到处理。超时后
         * received<=0，走既有 close 分支踢除该连接。 */
        struct timeval rtv;
        rtv.tv_sec = 5;
        rtv.tv_usec = 0;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &rtv, sizeof(rtv));

        char buffer[8192];
        ssize_t received = recv(client, buffer, sizeof(buffer) - 1, 0);
        
        if (received <= 0) {
            close(client);
            continue;
        }
        
        buffer[received] = '\0';
        
        char method_str[16], path[4096], protocol[32];
        size_t rl_len = strcspn(buffer, "\r\n");
        if (nl_px_parse_request_line(buffer, rl_len, method_str, sizeof(method_str),
                                     path, sizeof(path), protocol, sizeof(protocol)) != 0) {
            send_http_error(client, 400, "Bad Request");
            close(client);
            continue;
        }
        
        /* 第192轮：RFC 3986 端点规范化；路由匹配/静态回退用 norm_path，
         * handler 仍收原始 path（既有 handler 会自行从 path 截取 query）。 */
        char norm_path[4096];
        int uri_rc = nl_uri_normalize(path, norm_path, sizeof(norm_path));
        if (uri_rc != NL_URI_OK) {
            int esc = (uri_rc == NL_URI_ESCAPES);
            send_http_error(client, esc ? 403 : 400,
                            esc ? "Forbidden" : "Bad Request");
            close(client);
            continue;
        }

        /* 第206轮去重：method 解析统一走 nl_px_parse_method（三平台同一份） */
        nl_http_method_t method = (nl_http_method_t)nl_px_parse_method(method_str);
        
        char* body_start = strstr(buffer, "\r\n\r\n");
        const char* body = NULL;
        size_t body_size = 0;
        
        if (body_start) {
            body = body_start + 4;
            body_size = (size_t)(received - (body - buffer));
        }
        
        struct nl_route* route = router_find_route(rs->router, norm_path, method);
        if (route) {
            char* response = NULL;
            size_t response_size = 0;
            route->handler(path, method, body, body_size, &response, &response_size, route->user_data);
            
            // BUG-002: *response 必须堆分配（malloc/calloc/realloc）；
            // 字面量/静态缓冲传到这里 free() 会崩。无响应须置 *response = NULL。
            if (response) {
                send_http_response(client, "application/json", response, response_size);
                free(response);
            } else {
                send_http_error(client, 500, "Internal Server Error");
            }
        } else if (rs->router->static_dir[0] != '\0') {
            /* 第192轮：静态目录回退统一走物理文件隔离解析器 */
            char filepath[8192];
            int fr = nl_uri_resolve_file(rs->router->static_dir, norm_path,
                                         filepath, sizeof(filepath));

            if (fr == NL_URI_OK) {
                struct stat path_stat;
                if (stat(filepath, &path_stat) == 0 && S_ISDIR(path_stat.st_mode)) {
                    char index_path[8192];
                    /* 有界拼接（防 -Wformat-truncation）：放不下则不拼，维持原 stat 失败路径 */
                    size_t fl = strlen(filepath);
                    if (fl + sizeof("/index.html") <= sizeof(index_path)) {
                        memcpy(index_path, filepath, fl);
                        memcpy(index_path + fl, "/index.html", sizeof("/index.html"));
                        if (stat(index_path, &path_stat) == 0 &&
                            nl_uri_is_under(rs->router->static_dir, index_path)) {
                            strncpy(filepath, index_path, sizeof(filepath));
                        }
                    }
                }
                
                size_t file_size;
                char* file_content = read_file(filepath, &file_size);
                
                if (file_content) {
                    char ext[32];
                    get_file_extension(filepath, ext, sizeof(ext));
                    const char* mime_type = get_mime_type(ext);
                    send_http_response(client, mime_type, file_content, file_size);
                    free(file_content);
                    close(client);
                    continue;
                }
            }
            if (fr != NL_URI_OK) {
                int deny403 = (fr == NL_URI_ESCAPES || fr == NL_URI_EROOT);
                send_http_error(client, deny403 ? 403 : 400,
                                deny403 ? "Forbidden" : "Bad Request");
            } else {
                send_http_error(client, 404, "Not Found");
            }
        } else {
            send_http_error(client, 404, "Not Found");
        }
        
        close(client);
    }
    
    return NULL;
}

static router_server_t* g_router_server = NULL;

int nl_router_serve(nl_router_t* router, int port) {
    if (!router) return -1;
    
    if (g_router_server) {
        __atomic_store_n(&g_router_server->running, 0, __ATOMIC_RELAXED);
        if (g_router_server->thread) {
            pthread_join(g_router_server->thread, NULL);
        }
        if (g_router_server->sock >= 0) {
            close(g_router_server->sock);
        }
        free(g_router_server);
    }
    
    router_server_t* rs = (router_server_t*)calloc(1, sizeof(router_server_t));
    if (!rs) return -1;
    
    rs->router = router;
    rs->port = port;
    rs->sock = socket(AF_INET, SOCK_STREAM, 0);
    
    if (rs->sock < 0) {
        free(rs);
        return -1;
    }
    
    int opt = 1;
    setsockopt(rs->sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((unsigned short)port);
    
    if (bind(rs->sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(rs->sock);
        free(rs);
        return -1;
    }
    
    if (listen(rs->sock, SOMAXCONN) < 0) {
        close(rs->sock);
        free(rs);
        return -1;
    }
    
    __atomic_store_n(&rs->running, 1, __ATOMIC_RELAXED);
    nl_thread_create(&rs->thread, router_server_thread, rs);
    
    g_router_server = rs;
    return 0;
}

static nl_http_handler_t g_default_handler = NULL;
static void* g_default_handler_data = NULL;

static void default_server_handler(const char* path, nl_http_method_t method,
                                  const char* body, size_t body_size,
                                  char** response, size_t* response_size,
                                  void* user_data) {
    (void)user_data;
    if (g_default_handler) {
        g_default_handler(path, method, body, body_size, response, response_size, g_default_handler_data);
    } else {
        const char* default_resp = "{\"message\":\"NetLeaf v2.4.0\"}";
        *response_size = strlen(default_resp);
        *response = (char*)malloc(*response_size + 1);
        if (*response) {
            strcpy(*response, default_resp);
        } else {
            *response_size = 0;
        }
    }
}

int nl_serve(int port, nl_http_handler_t default_handler, void* user_data) {
    g_default_handler = default_handler;
    g_default_handler_data = user_data;
    
    nl_router_t* router = nl_router_create();
    if (!router) return -1;
    
    nl_router_add_route(router, "/", NL_METHOD_GET, default_server_handler, NULL);
    
    return nl_router_serve(router, port);
}

// =========================================
// Inline HTML/Vue Modern Web Server - Linux
// =========================================

// Route type enumeration
typedef enum {
    NL_ROUTE_TYPE_CONTENT = 0,    // Static content (html/vue/json)
    NL_ROUTE_TYPE_FILE = 1,       // File-based (hot reload)
    NL_ROUTE_TYPE_REDIRECT = 2,   // HTTP 302 redirect
    NL_ROUTE_TYPE_PROXY = 3,      // Reverse proxy (upstream http/https/tcp)
    NL_ROUTE_TYPE_DIR = 4,        // 第203轮：目录/文件端点（端点即根）
    NL_ROUTE_TYPE_WS = 5          // 第206轮：WebSocket 端点（HTTP/WS 同端口升级）
} nl_route_type_t;

// 上游协议类型（反代使用）
typedef enum {
    NL_PROXY_HTTP = 0,           // 明文 HTTP 上游
    NL_PROXY_HTTPS = 1,          // TLS 上游
    NL_PROXY_TCP = 2             // 原始 TCP 字节透传
} nl_proxy_protocol_t;

typedef struct nl_web_route {
    char path[256];
    char* content;
    size_t content_size;
    char content_type[64];
    nl_route_type_t type;         // Route type
    char file_path[512];          // File path for hot reload
    /* FILE 路由内容缓存（mtime 判定 + 引用计数，契约见 nl_filesrv.h；
     * 仅 type==NL_ROUTE_TYPE_FILE 使用，其余类型恒 NULL） */
    struct nl_file_cache* fcache;
    char redirect_url[512];       // Redirect URL for 302
    char upstream[512];           // 反代上游地址 host:port（不带 scheme）
    nl_proxy_protocol_t protocol; // 反代上游协议
    unsigned char is_prefix;      // 第195轮：1=目录（前缀）路由（nginx location 语义）
    char up_uri[256];             // 第195轮：上游 URI 部分（如 "/v1/"，空=路径原样透传）
    /* 第206轮：WS 端点回调（type==NL_ROUTE_TYPE_WS 时有效，其余类型恒 NULL） */
    nl_web_ws_on_message ws_on_message;
    nl_web_ws_on_close   ws_on_close;
    void*                ws_user_data;
    struct nl_web_route* next;
} nl_web_route_t;

// ============ 上游 keep-alive 连接池（公共层 nl_px_pool，单线程引擎持有）============
// 分桶、探活、回收策略统一在 src/common/nl_px_pool.c；这里只提供平台动作。
// 当前毫秒（单调时钟，用于空闲回收）
static int64_t pr_pool_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
// 关闭池中 fd（平台差异集中于此）
static void pr_pool_close_fd(intptr_t fd) { if (fd >= 0) close((int)fd); }
// 探测空闲上游连接是否仍存活：poll 无事件=健康；有可读/挂起事件=对端已关或有残留数据，丢弃
static int pr_pool_probe_alive(intptr_t fd) {
    if (fd < 0) return 0;
    struct pollfd pfd;
    pfd.fd = (int)fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int r = poll(&pfd, 1, 0);
    if (r < 0) return 0;
    return (r == 0);   // 0=无事件（健康）
}
static const nl_px_pool_ops g_pr_pool_ops = {
    pr_pool_now_ms, pr_pool_probe_alive, pr_pool_close_fd
};

/* ------------------------------------------------------------------
 * P1: nl_web_engine_t 子结构（第107轮设计）
 * 把现有 pr_* 数组 + epfd 封装为独立引擎实例，
 * server 持有 engines[N]，单实例先跑通，后续扩展为 SO_REUSEPORT 多实例。
 * ------------------------------------------------------------------ */
typedef nl_px_tls_owner_t pr_tls_owner_t;
typedef struct {
    int      epfd;              // epoll fd（-1=未启用）
    int      sock;              // 本实例监听 socket
    int      idx;               // 本实例在 server->engines[] 中的槽位号（伸缩/日志用）
    int      cap;               // ring 容量（按核数动态定，上限 4096）
    int      count;             // 当前活动 proxy 连接数
    int      free_top;          // 回收栈顶（O(1) 取 free slot）
    int*     free;             // 回收栈（int 数组，存空闲 idx）
    // per-slot 数组（与 ring 对齐）
    int*     pr_fd_client;     // [idx] -> 客户端 fd
    int*     pr_fd_upstream;   // [idx] -> 上游 fd（0=未连接）
    int*     pr_route_idx;     // [idx] -> 该连接对应 route 在 server->routes 的下标
    void**   pr_route_ptr;     // [idx] -> 该连接命中的 route 指针（P5 热路径锁竞争优化：accept 时缓存，后续不再拿 s->mutex 遍历路由表）
    char (*pr_peer_ip)[48];    // [idx] -> 客户端 IP 字符串（accept4 顺带取地址格式化，proxy XFF 免每请求 getpeername）
    uint8_t* pr_state;         // [idx] -> 状态位（bit0 方向 / bit3 EOF / bit7 活跃）
    char**   pr_hbuf;          // [idx] -> 每连接 8KB 首包缓冲
    char**   pr_acc;           // [idx] -> INFO 档访问日志行 "路径 方法"（活跃请求 malloc，flush 即 free）
    int*     pr_acc_st;        // [idx] -> 该请求状态码（0=未产生；错误码经 send_error TLS 桥）
    char**   pr_hbuf_out;      // [idx] -> 每连接 8KB 上游请求构造缓冲
    char**   pr_up_buf;        // [idx] -> 每连接 64KB 上游响应→客户端方向缓冲
    int*     pr_hdr_len;       // [idx] -> 当前连接已收到的请求头累计字节数
    int*     pr_remain;        // [idx] -> 该方向已收待发的剩余字节数
    // 上游 keep-alive 连接池（公共层实现，单线程引擎持有，无需锁）
    nl_px_pool* up_pool;
    // 响应 framing 解析（每上游连接一份状态，旁路判定响应是否完整可复用）
    nl_px_upstate* pr_up;     // [idx] -> framing 状态（解析状态/CL/chunk/HEAD）
    char**    pr_up_key;      // [idx] -> 池 key（归还时使用，slot 归还即释放）
    // ---- P2: 全异步输出（替代"临时切阻塞"）----
    uint8_t*  pr_role;        // [idx] -> ROLE_LOCAL / ROLE_PROXY
    uint8_t*  pr_phase;       // [idx] -> 状态机阶段（见 PR_PHASE_*）
    char**    pr_outbuf;      // [idx] -> 本地响应输出缓冲（头+body 当前块）
    int*      pr_out_len;     // [idx] -> outbuf 有效长度
    int*      pr_out_off;     // [idx] -> 已发出偏移
    void**    pr_body_src;    // [idx] -> 当前读取位置（BODY_FILE 时指向 FILE*，BODY_SENDFILE 时为 fd）
    int64_t*  pr_body_remain; // [idx] -> body 剩余字节数
    uint8_t*  pr_body_kind;   // [idx] -> BODY_MEM / BODY_FILE / BODY_SENDFILE / BODY_NONE
    int64_t*  pr_body_offset; // [idx] -> BODY_SENDFILE 时的文件偏移
    // 第204轮：连接状态机 —— 请求 body 待消费余量（DRAIN_REQ 阶段递减，0=无 body）
    int64_t*  pr_req_drain;
    // P4: chunked 编码（未知长度动态内容边生成边发）
    uint8_t*  pr_use_chunked; // [idx] -> 是否 chunked 分块发送（每块 %x\r\n 前缀 + 末尾 0\r\n\r\n）
    // P7: 空闲超时（slowloris 防护）
    int64_t*  pr_last_active_ms; // [idx] -> 最后活跃时间（ms，clock_gettime(CLOCK_MONOTONIC)）
    // HTTPS 上游 TLS 隧道：线程完成回收 + 唤醒管道（单线程引擎不能被隧道线程直接改 ring）
    int*      pr_tls_done;      // [idx] -> 隧道线程已结束，等待引擎回收槽位
    pr_tls_owner_t** pr_tls_hdl;// [idx] -> 活动 TLS/H2 隧道所有权句柄（可随槽位迁移）
    void**    pr_tls_nb;        // [idx] -> 引擎事件循环中尚未完成握手的 TLS 会话（PR_PHASE_TLS_HS）
    // 6i：TLS 中继事件化（NETLEAF_WEB_TLS_EVENT=1）。pend = 客户端→上游待写余量
    // （conn_write WANT 时暂存，至多一个在途块）；会话本体复用 pr_tls_nb 持有。
    char**    pr_tls_pend;      // [idx] -> 待写缓冲（懒分配 16KB）
    int*      pr_tls_pend_len;  // [idx] -> 待写有效长度
    int*      pr_tls_pend_off;  // [idx] -> 已写偏移
    // 7b：h2 上游事件中继会话（NETLEAF_WEB_TLS_EVENT=1 且 ALPN=h2）。
    // 非 NULL 时该槽走 h2 步进出路径（pr_tls_h2_step），否则走字节中继。
    nl_px_h2u_ev_t** pr_tls_h2ev;  // [idx] -> h2 事件化会话
    int       wake_pipe[2];     // [0]=读端（注册 epoll），[1]=隧道线程写端
    volatile int pr_tls_threads; // 存活隧道线程数（拆卸时等待归零）
    // 第133轮：域名异步解析线程（getaddrinfo 移出引擎线程）
    pthread_t pr_dns_thr;              // 解析线程句柄
    int       pr_dns_thr_started;      // 1=线程已创建
    int       pr_dns_mu_init;          // 1=mu/cv 已初始化
    volatile int pr_dns_stop;          // 1=通知解析线程退出（置位/读取均在 mu 内）
    pthread_mutex_t pr_dns_mu;         // 保护解析队列与完成队列
    pthread_cond_t  pr_dns_cv;         // 队列非空唤醒
    struct pr_dns_job* pr_dns_q_head;  // 待解析队列头
    struct pr_dns_job* pr_dns_q_tail;  // 待解析队列尾
    struct pr_dns_job* pr_dns_done_head; // 已完成队列头（解析线程写，引擎线程收）
    struct pr_dns_job* pr_dns_done_tail; // 已完成队列尾
    struct pr_dns_job** pr_dns_req;    // [idx] -> 该槽位在途解析任务（引擎线程独占）
    // 第188轮：运行时伸缩状态。scale_state 受 server->engine_lock 保护写入，
    // retire/exited 由引擎线程与伸缩线程跨线程访问，均用原子操作。
    volatile int scale_state;  // 0=空闲槽 1=运行中 2=退役排空中
    volatile int retire;       // 1=请求停止 accept 并排空剩余连接后退出
    volatile int exited;       // 1=引擎线程已返回（等待 join）
    volatile int overload;     // ring 满触发次数（扩容信号，评估时清零）
    // 第190轮：ring 满背压。ring 满时把 listen 从 epoll 摘除，让连接留在内核
    // backlog 排队（而不是 accept 后直接 close 造成无响应 RST）；有槽位归还时
    // 由 pr_free_slot 重新挂回，避免电平触发 listen 事件忙等。
    int ring_full;             // 1=listen 已摘除（仅引擎线程读写）
    unsigned long accept_total; // 累计 accept 数（scaler 新连接速率信号；仅监听线程写）
    /* ---- 第104轮阶段二：线程内连接迁移（fd 转移，TODO 阶段二）----
     * scaler 扩容后通知连接最多的实例（mig_to）把空闲连接导出到新实例；
     * 目标实例经无锁批次环 mig_ring 消费导入：源引擎（可多个）在各自安全点
     * 把一批导出项封成一个 pr_mig_batch 入环，目标引擎在安全点/唤醒自检时
     * 出环导入（nl_mpmc_ring，无自旋锁；每批账目随 batch 携带）。 */
    volatile int mig_to;        // scaler→源引擎：迁移目标实例槽号（-1=无；原子）
    nl_mpmc_ring_t mig_ring;    // 待导入批次环（元素 pr_mig_batch_t*）
    int mig_ring_inited;        // 1=环已初始化（初始化失败时迁移禁用）
    // 回指针
    nl_web_server_t* server;
} nl_web_engine_t;

/* 迁移交接项：客户端 fd + 槽位状态快照（源导出 → 目标导入，单次使用）。
 * 字段清单与 pr_engine_accept_all 初始化段逐字段同源（TODO 阶段二步骤1）；
 * hbuf 内容所有权随项转移（源置 NULL 不再 free，目标接管）。
 * 首项携带本批元数据（pending/skipped/起始时刻），目标侧消费完据此打
 * migration done 日志 —— 账目：pending == moved + skipped + failed。 */
typedef struct pr_mig_item {
    int  cfd;                  // 客户端 fd（源已 EPOLL_CTL_DEL、未 close）
    int  src_slot;             // 源实例槽号（日志/诊断）
    int  src_eng;              // 源引擎号（失败日志必含源/目标标识，红线要求）
    int  pending;              // 本批尝试导出总数（首项有效）
    int  skipped;              // 本批导出被拒数（首项有效，源侧循环结束回填）
    int  src_failed;           // 源侧内部失败数（首项有效，同上回填——账目
                               // pending == moved + skipped + failed 的组成部分）
    int64_t t0_ms;             // 迁移开始时刻（首项有效，单调钟）
    int  meta;                 // 历史字段（批次元数据已迁至 pr_mig_batch_t，保留占位）
    /* ---- 槽位状态（与 accept 初始化同源）---- */
    char     peer_ip[48];
    uint8_t  state;            // PR_ST_* 位（含 SEEN，完整拷贝）
    int      hdr_len, remain;
    uint8_t  role, phase;
    int      out_len, out_off;
    int64_t  last_active_ms;
    int      route_idx;
    nl_web_route_t* route_ptr;  // server 级路由表共享，跨实例直用（步骤2复核）
    nl_px_upstate up;           // 上游 framing 状态（空闲=reset 后快照）
    char*    hbuf;             // 8KB 首包缓冲（所有权转移）
    /* ---- TLS/H2 隧道迁移扩展字段（is_tls=1 时有意义） ---- */
    int  is_tls;               // 1=TLS/H2 隧道槽（线程独占 fd，迁移只需转移槽位与句柄）
    int  ufd;                  // 上游 fd（TLS 隧道用；普通连接为 0）
    pr_tls_owner_t* tls_owner; // 隧道线程完成通知所有权句柄（目标引擎接管）
    char*    hbuf_out;
    char*    up_buf;
    char*    up_key;
    char*    outbuf;
    void*    body_src;
    int64_t  body_remain;
    int64_t  body_offset;
    uint8_t  body_kind;
    uint8_t  use_chunked;
    int64_t  req_drain;
    char*    acc;
    int      acc_st;
    struct pr_mig_item* next;
} pr_mig_item_t;

/* 迁移批次：把一批导出项作为一个无锁环元素入目标引擎。
 * 元数据与批次绑定（不依赖链表首项），目标侧一轮消费整批再打迁移完成日志
 * （账目：pending == moved + skipped + failed，与旧实现一致）。 */
typedef struct pr_mig_batch {
    struct pr_mig_item* head;   // 本批导出项链表
    int  pending, skipped, src_failed;
    int64_t t0_ms;
} pr_mig_batch_t;

struct nl_web_server {
    int port;
    int sock;
    int af;                 // 监听地址族（AF_INET6 双栈 / AF_INET）
    int listen_mode;        // -1 = 未设置（读环境变量）；NL_PX_LISTEN_* 见 nl_px_local.h
    int active_mode, bind_family, has_mac;
    unsigned char bind_ip[16], bind_mac[6];
    struct sockaddr_storage listen_addr; /* 启动时快照，扩容不重新选择网卡 */
    pthread_t thread;
    int running;
    nl_web_route_t* routes;
    pthread_rwlock_t mutex;   /* 读写锁：热路径（路由查找/字段复制）读锁并发，
                               * 路由增删与生命周期 API 写锁排他（第94轮） */
    /* 第95轮：宿主响应回调 + 响应头白名单（仅影响回调内容，不改发送） */
    nl_host_response_cb host_resp_cb;
    void* host_resp_user;
    char* hdr_filter[32];                /* 白名单头名（小写存储），hdr_filter_n=0 时不过滤 */
    int hdr_filter_n;
    char encoding[32];
    struct nl_web_server* next;
    int auto_encoding_enabled;
    char fallback_encoding[32];
    int error_suggestions_enabled;
    char error_page_templates[8][256];
    // 工作池：accept 线程 + 动态 worker 线程池（堆分配，容量可运行时调整）
    pthread_t* workers;       // 动态分配，容量由 worker_capacity 决定
    int worker_capacity;      // workers 数组当前分配容量
    int worker_count;         // 实际已启动/在跑的 worker 数
    int worker_active;
    // 路由 hash 表（加速 O(n) -> O(1) 查找）
    nl_web_route_t** route_hash;
    int route_hash_size;
    int route_hash_count;
    // REST 动态路由（nl_web_add_route_handler 懒创建，服务端持有并销毁）
    nl_rest_router_t* rest;
    // 忙碌 worker 数（原子，worker_maybe_grow 全忙判定用）
    volatile long active_workers;
    // 数据驱动反向代理引擎（epoll 多路复用 + ring buffer 状态表）：
    // P1: 抽取为 nl_web_engine_t 子结构，server 持有 engines[N]
    // P6: SO_REUSEPORT 多实例（N 线程各自独占一条 ring，内核按四元组哈希分派连接）
    nl_web_engine_t* engines;   // 引擎实例数组（P6：[N]，N=engine_count）
    int engine_count;           // 引擎槽数组容量（伸缩后仍为槽位总数，不回缩）
    int* engine_slots;          // [engine_idx] -> 当前活动连接数（统计用）
    pthread_t* engine_threads;  // P6: [engine_count] 引擎线程句柄（多实例时各线程 join）
    int engine_threads_ready;   // P6: 已就绪线程数（用于优雅关闭前等待）
    // 第188轮：运行时自动伸缩（仅 auto 模式启用）
    int engine_max;             // 伸缩上限 = 槽位数组容量（auto: 逻辑核数，1..32）
    int engine_autoscale;       // 1=按负载在 [1, engine_max] 间自动增减实例
    pthread_mutex_t engine_lock;// 保护 engines[] 槽位状态与线程句柄的增减
    pthread_t scaler_thread;    // 伸缩监督线程（engine_autoscale 时存在）
    int scaler_alive;           // 1=监督线程已启动（stop 时先 join 它）
    // P6/P7 配置
    int engine_threads_cfg;     // P6: 引擎实例数（0=自动=逻辑核数间伸缩；>0=固定实例数）
    int max_conns_cfg;          // P6: 总连接预算（0=自动=ncpu*64；按 N 均分到每实例 ring cap）
    int idle_timeout_ms;        // P7: 空闲超时（ms），防 slowloris；0=默认 30s
    int force_legacy_pool;      // P5: 回退 legacy worker 池开关（1=旧行为，默认 0=引擎）
    nl_redirect_type_t redirect_type; // 重定向默认类型（301/302），set/get_redirect_type 控制
    // 第205轮 CONNECT：目标白名单（固定 16 条，不 malloc；host 精确匹配不区分
    // 大小写，port=0 任意端口；空名单 = 拒绝所有 CONNECT，默认安全）
    char connect_allow_host[16][256];
    int  connect_allow_port[16];
    int  connect_allow_cnt;
};

// 数据驱动 ring 容量：按"逻辑核数 × 64"动态定，1 核=64、8 核=512、16 核=1024，
// 高压上限 4096（单线程 epoll 驱动 4k 连接无压力），避免小机器 ring 过大浪费内存。
static int nl_web_proxy_ring_capacity(void) {
    /* 容量公式已收敛到公共层 nl_px_ring_capacity_from_cpus（三平台同源） */
    return nl_px_ring_capacity_from_cpus((int)sysconf(_SC_NPROCESSORS_ONLN));
}

static struct nl_web_server* g_web_servers = NULL;
static pthread_mutex_t g_web_servers_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_auto_cleanup_enabled = 0;

// 路由 hash 表辅助：FNV-1a 哈希
static const int NL_ROUTE_HASH_SIZE = 128;

static unsigned nl_route_hash(const char* path) {
    /* 第192轮：FNV-1a 实现已下沉 src/common/nl_util.c（三平台一份实现） */
    return nl_hash_fnv1a(path) % NL_ROUTE_HASH_SIZE;
}

static void nl_route_hash_init(nl_web_server_t* server) {
    if (server->route_hash) return;
    server->route_hash_size = NL_ROUTE_HASH_SIZE;
    server->route_hash_count = 0;
    server->route_hash = (nl_web_route_t**)calloc(NL_ROUTE_HASH_SIZE, sizeof(nl_web_route_t*));
}

// 重建 hash 表（清空后重新遍历主链表插入；route_hash[bucket] 存指向 route 的指针）
// 采用线性探测：同桶碰撞时探测下一个桶位。桶存 route* 指针，不修改 route->next。
static void nl_route_hash_insert_simple(nl_web_server_t* server, nl_web_route_t* route) {
    if (!server->route_hash) return;
    int start = (int)nl_route_hash(route->path);
    for (int i = 0; i < server->route_hash_size; i++) {
        int idx = (start + i) % server->route_hash_size;
        if (server->route_hash[idx] == NULL) {
            server->route_hash[idx] = route;
            server->route_hash_count++;
            return;
        }
        if (strcmp(server->route_hash[idx]->path, route->path) == 0) {
            // 已存在，替换
            server->route_hash[idx] = route;
            return;
        }
    }
    // 桶已满，降级为不插入
}

static nl_web_route_t* nl_route_hash_lookup_simple(nl_web_server_t* server, const char* path) {
    if (!server->route_hash) return NULL;
    int start = (int)nl_route_hash(path);
    for (int i = 0; i < server->route_hash_size; i++) {
        int idx = (start + i) % server->route_hash_size;
        nl_web_route_t* r = server->route_hash[idx];
        if (r == NULL) return NULL;
        if (strcmp(r->path, path) == 0) return r;
    }
    return NULL;
}

// 重建 hash 表：清空后遍历主链表逐个重新插入（需在持有 server->mutex 时调用）
static void nl_route_hash_rebuild(nl_web_server_t* server) {
    if (!server->route_hash) nl_route_hash_init(server);
    for (int i = 0; i < server->route_hash_size; i++) server->route_hash[i] = NULL;
    server->route_hash_count = 0;
    for (nl_web_route_t* r = server->routes; r; r = r->next) {
        nl_route_hash_insert_simple(server, r);
    }
}

// Modern responsive CSS base
static const char* nl_responsive_css = 
    "<style>\n"
    "  * { margin:0; padding:0; box-sizing:border-box; }\n"
    "  body { font-family:system-ui,-apple-system,Segoe UI,Roboto,Arial,sans-serif; background:linear-gradient(135deg,#667eea 0%,#764ba2 100%); min-height:100vh; padding:20px; }\n"
    "  .container { max-width:800px; margin:0 auto; background:#fff; border-radius:16px; box-shadow:0 20px 60px rgba(0,0,0,0.3); padding:40px; animation:fadeIn 0.5s ease-out; }\n"
    "  @keyframes fadeIn { from{opacity:0; transform:translateY(-20px);} to{opacity:1; transform:translateY(0);} }\n"
    "  h1 { color:#2d3748; font-size:2.5rem; margin-bottom:24px; }\n"
    "  .btn { background:linear-gradient(135deg,#667eea 0%,#764ba2 100%); color:white; border:none; padding:14px 28px; font-size:1rem; border-radius:8px; cursor:pointer; transition:transform 0.2s, box-shadow 0.2s; margin:8px; }\n"
    "  .btn:hover { transform:translateY(-2px); box-shadow:0 8px 20px rgba(102,126,234,0.4); }\n"
    "  .btn:active { transform:translateY(0); }\n"
    "  .counter { font-size:4rem; font-weight:800; color:#667eea; text-align:center; margin:24px 0; }\n"
    "  input, textarea { width:100%%; padding:12px; border:2px solid #e2e8f0; border-radius:8px; font-size:1rem; transition:border-color 0.2s; margin:8px 0; }\n"
    "  input:focus, textarea:focus { outline:none; border-color:#667eea; }\n"
    "  .card { background:#f7fafc; border-radius:12px; padding:24px; margin:16px 0; border-left:4px solid #667eea; }\n"
    "  .grid { display:grid; grid-template-columns:repeat(auto-fit, minmax(200px,1fr)); gap:16px; }\n"
    "  .stat { background:white; padding:24px; border-radius:12px; text-align:center; box-shadow:0 4px 12px rgba(0,0,0,0.1); }\n"
    "  .stat-value { font-size:2.5rem; font-weight:800; color:#667eea; }\n"
    "  .stat-label { color:#718096; font-size:0.9rem; margin-top:8px; }\n"
    "</style>\n";

static const char* nl_vue_cdn = 
    "<script src=\"https://unpkg.com/vue@3/dist/vue.global.js\"></script>\n";

// 连接上游服务器，成功返回套接字，失败返回 -1。
// 依据 route 中已解析好的 upstream(host:port) 与 protocol 建立 TCP/TLS 连接。
static int nl_proxy_connect_upstream(const nl_web_route_t* route) {
    char host[512];
    int port = 0;
    nl_proxy_protocol_t proto = route->protocol;

    // 拆分 host:port（统一支持 [::1]:8080；缺省端口按协议补）
    int def_port = (proto == NL_PROXY_HTTPS) ? 443 : 80;
    port = def_port;
    if (!nl_px_split_hostport(route->upstream, host, sizeof(host), &port, def_port)) {
        snprintf(host, sizeof(host), "%s", route->upstream);
        port = def_port;
    }

    /* 所有候选共享一次建连预算，失败不改投其他主机。 */
    int up_sock = nl_px_connect_timeout(host, port, 5);
    if (up_sock < 0) return -1;

    // 完成反代：HTTPS 上游需要 TLS 会话能力。契约由公共层统一探测与描述，
    // 不满足必须让连接失败 —— 绝不"回退明文"（那会把本该加密的请求以明文
    // 发往 TLS 端口，既泄漏内容又让上游返回乱码）。
    if (proto == NL_PROXY_HTTPS) {
        nl_px_tls_api api;
        if (!nl_px_tls_contract_get(&api)) {
            nl_log(NL_LOG_ERROR, "proxy: %s", nl_px_tls_contract_missing());
            close(up_sock);
            return -1;
        }
        /* TLS 握手/加密由后端隧道线程的连接会话（api.conn_wrap）完成；
         * 此处只确认契约完整，不能要求旧版 api.handshake 钩子。 */
    }

    return up_sock;
}

/* 第205轮 CONNECT 直连隧道目标：实现已收敛到公共层 nl_px_connect_timeout
 * （与 macOS 共用同一份 getaddrinfo→socket→connect 逻辑，5 秒收发超时）。 */

/* 路由查找在下方实现（进程内分发回调需要提前声明） */
static int pr_lookup_route(nl_web_server_t* s, const char* path, nl_web_route_t** out_r);
/* 第206轮：WS 关闭通知（pr_free_slot 统一收口调用，定义在后方帧阶段块） */
static void pr_ws_notify_close(nl_web_engine_t* eng, int idx);

/* ============================================================
 * 进程内路由分发（H2 stream 直调，免去本机回放 socket 一跳）
 * 回调由公共层 nl_px_local_dispatch 调用：只查路由 / 建上游连接。
 * ============================================================ */
/* 第204轮：请求级路由预查缓存（线程本地）——引擎 dispatch 已查过一次路由，
 * plan_build 内部回调命中此缓存可免二次拿 s->mutex（引擎线程数↑时锁竞争是
 * 吞吐下降主因之一）。仅引擎分发路径写入、同请求内 plan_build 一次性消费；
 * H2 桥接 / legacy 等其他调用方为 NULL，走原查询路径。 */
static __thread nl_web_route_t* g_pr_pre_route = NULL;
static __thread char g_pr_pre_path[4096];

static int pr_local_lookup_linux(void* ctx, const char* path, nl_px_local_route* out) {
    nl_web_server_t* s = (nl_web_server_t*)ctx;
    if (!s || !path || !out) return 0;
    nl_web_route_t* r = NULL;
    if (g_pr_pre_route && strcmp(g_pr_pre_path, path) == 0) {
        r = g_pr_pre_route;
        g_pr_pre_route = NULL;   /* 一次性命中即清，杜绝陈旧指针 */
    } else if (pr_lookup_route(s, path, &r) < 0 || !r) {
        return 0;
    }
    memset(out, 0, sizeof(*out));
    out->redirect_code = (s->redirect_type == NL_REDIRECT_PERMANENT) ? 301 : 302;
    switch (r->type) {
    case NL_ROUTE_TYPE_CONTENT:
        out->type = NL_PX_LOCAL_CONTENT;
        out->content = r->content;
        out->content_len = r->content_size;
        out->content_type = r->content_type;
        return 1;
    case NL_ROUTE_TYPE_FILE:
        out->type = NL_PX_LOCAL_FILE;
        out->file_path = r->file_path;
        out->content_type = r->content_type;
        return 1;
    case NL_ROUTE_TYPE_REDIRECT:
        out->type = NL_PX_LOCAL_REDIRECT;
        out->redirect_url = r->redirect_url;
        return 1;
    case NL_ROUTE_TYPE_PROXY:
        out->type = NL_PX_LOCAL_PROXY;
        out->protocol = (r->protocol == NL_PROXY_HTTPS) ? NL_PX_LOCAL_PROTO_HTTPS
                      : (r->protocol == NL_PROXY_TCP) ? NL_PX_LOCAL_PROTO_TCP
                      : NL_PX_LOCAL_PROTO_HTTP;
        out->upstream = r->upstream;
        out->dir_prefix = r->is_prefix ? r->path : NULL;   // 第195轮：目录转发
        out->up_uri = r->up_uri;                           // 空=路径原样透传
        return 1;
    case NL_ROUTE_TYPE_DIR:
        // 第203轮：目录/文件端点——端点即根，file_path 存磁盘根（目录或文件）
        out->type = NL_PX_LOCAL_DIR;
        out->file_path = r->file_path;
        out->dir_prefix = r->path;
        return 1;
    default:
        return 0;
    }
}

static intptr_t pr_local_connect_linux(void* ctx, const nl_px_local_route* route) {
    (void)ctx;
    if (!route || !route->upstream || route->protocol != NL_PX_LOCAL_PROTO_HTTP) return -1;
    char host[256];
    int port = 80;
    if (!nl_px_split_hostport(route->upstream, host, sizeof(host), &port, 80)) return -1;
    /* 第134轮：H2 桥接 stream worker 内建连改用公共限时实现（非阻塞 connect
     * + poll 5 秒），消除上游不可达时连接长阻塞；解析仍在本 worker 线程内。 */
    int fd = nl_px_connect_timeout(host, port, 5);
    return fd < 0 ? -1 : (intptr_t)fd;
}

static const nl_px_local_ops g_pr_local_ops_linux = {
    pr_local_lookup_linux, pr_local_connect_linux
};

// ============ 数据驱动反向代理引擎（epoll 多路复用 + ring buffer）============
// 状态位定义（无状态字节，不建对象）：
//   bit0 = 方向：0 等待上游可读（C->U 已读完请求），1 等待上游可写（U->C 在写响应）
//   bit1 = 上游 EOF 已发生
//   bit7 = 该 ring 槽活跃
// 事件流：epoll data.u64 = fd<<32 | idx | 方向位（见 pr_ev_pack）；查 state[idx] 驱动读/写；EAGAIN 不切方向；
//         EOF 或写满后 close 双 fd + epoll_ctl DEL + 归还 free 栈。

#define PR_ST_DIR_W     0x01  // 切方向（bit0）
#define PR_ST_UP_EOF    0x02  // 上游已 EOF
#define PR_ST_KA        0x04  // 第204轮：客户端请求意图 keep-alive（响应头与复用判定依据）
#define PR_ST_EPOUT     0x08  // 第211轮：已挂 EPOLLOUT（慢客户端补发）；pr_conn_keep
                             // 据此只在真挂过时才 MOD 摘除，小响应每请求省 1 次 epoll_ctl
#define PR_ST_TCP_HDR   0x20  // TCP 裸透传路由：HTTP 响应包装头已发（首块前补一次）
#define PR_ST_TLS       0x40  // HTTPS 上游：已移交隧道线程，引擎不再投递/关闭其 fd
#define PR_ST_ACTIVE    0x80  // 槽活跃
#define PR_ST_SEEN      0x10  // 本连接已收到过完整请求（区分空连接关闭 vs 正常 keep-alive 关闭）
#define PR_PROXY_BUF_SZ 65536

// 上游响应 framing / chunked 状态与公共层（src/common/nl_proxy_core.h）共用同一套取值；
// 槽位数组按平台生命周期存储，解析逻辑只此一份（三平台不再各写一遍）。
#define PR_UP_HDR     NL_PX_UP_HDR
#define PR_UP_CL      NL_PX_UP_CL
#define PR_UP_CHUNK   NL_PX_UP_CHUNK
#define PR_UP_DONE    NL_PX_UP_DONE
#define PR_UP_EOF     NL_PX_UP_EOF
#define PR_UP_TUNNEL  NL_PX_UP_TUNNEL

#define PR_CHUNK_SIZE    NL_PX_CHUNK_SIZE
#define PR_CHUNK_DATA    NL_PX_CHUNK_DATA
#define PR_CHUNK_CRLF    NL_PX_CHUNK_CRLF
#define PR_CHUNK_TRAILER NL_PX_CHUNK_TRAILER

// ---- P2: 全异步输出状态机 ----
// 角色：本地服务 vs 代理转发
#define PR_ROLE_LOCAL  0
#define PR_ROLE_PROXY  1
// 状态机阶段（uint8）
#define PR_PHASE_READ_REQ     0  // 读请求头（首包~到 \n）
#define PR_PHASE_DISPATCH     1  // 已解析首行，路由查找
#define PR_PHASE_SERVE_OUT    2  // 本地响应发送中（outbuf 未发完）
#define PR_PHASE_SERVE_FILE   3  // 本地文件流式发送中（fread 块推进）
#define PR_PHASE_PROXY_CONN   4  // 上游已连接，等待可写/收响应
#define PR_PHASE_PROXY_PUMP   5  // 上游 pump 双向透传（已实现）
#define PR_PHASE_DRAIN_REQ    6  // 第204轮：消费本地路由请求 body 余量（收完按 KA 复用/关闭）
#define PR_PHASE_CONNECT_TUNNEL 7 // 第205轮：HTTP CONNECT 真隧道（裸字节双向透传，隧道关闭即整体关闭，不回 KA 复用）
#define PR_PHASE_WS           8  // 第206轮：WS 帧阶段（101 已切换，脱离 HTTP 状态机，EOF/错误直接关）
#define PR_PHASE_PROXY_CONNECTING   9   // 第132轮：反代路由上游非阻塞 connect 进行中
#define PR_PHASE_CONNECT_CONNECTING 10  // 第132轮：CONNECT 隧道上游非阻塞 connect 进行中
#define PR_PHASE_PROXY_RESOLVING    11  // 第133轮：反代路由域名异步解析/建连进行中
#define PR_PHASE_CONNECT_RESOLVING  12  // 第133轮：CONNECT 隧道域名异步解析/建连进行中
#define PR_PHASE_TLS_HS       13  // 第234轮：HTTPS 上游 TLS 握手在引擎事件循环中推进
#define PR_PHASE_TLS_RELAY    14  // 6i：HTTPS 上游 TLS 中继在引擎事件循环中推进（opt-in）
#define PR_PHASE_PROXY_SEND    15
#define PR_PHASE_CONNECT_REPLY 16
#define PR_PHASE_CONNECT_TAIL  17
#define PR_PHASE_WS_UPGRADE   18  // 101 异步发送中（发完后切 PR_PHASE_WS）
#define PR_PHASE_TCP_REPLY    19  // 裸 TCP 路由 200 包装头异步发送中
#define PR_PHASE_ERROR_OUT    20  // 解析错误响应异步发送，发完优雅关闭
// body 来源类型
#define PR_BODY_NONE  0
#define PR_BODY_MEM   1  // 内存内容（content 路由）
#define PR_BODY_FILE  2  // 文件流式（file 路由，fread 块）
#define PR_BODY_SENDFILE 3  // P10: sendfile 零拷贝（file 路由，Linux 专用）

/* TLS/H2 隧道所有权句柄的生命周期与迁移状态机已收敛到公共层
 * src/common/nl_px_tls_owner.{h,c}；这里只提供平台宿主回调。 */
static void pr_tls_ops_mark_done(void* host, int idx) {
    nl_web_engine_t* eng = (nl_web_engine_t*)host;
    if (!eng || idx < 0 || idx >= eng->cap) return;
    eng->pr_fd_client[idx] = -1;
    eng->pr_fd_upstream[idx] = 0;
    __atomic_store_n(&eng->pr_tls_done[idx], 1, __ATOMIC_RELEASE);
}

static int pr_tls_ops_wake_fd(void* host) {
    nl_web_engine_t* eng = (nl_web_engine_t*)host;
    return (eng && eng->wake_pipe[1] > 0) ? eng->wake_pipe[1] : -1;
}

static void pr_tls_ops_threads_add(void* host, int delta) {
    nl_web_engine_t* eng = (nl_web_engine_t*)host;
    if (!eng) return;
    if (delta > 0) __atomic_add_fetch(&eng->pr_tls_threads, 1, __ATOMIC_ACQ_REL);
    else if (delta < 0) __atomic_sub_fetch(&eng->pr_tls_threads, -delta, __ATOMIC_ACQ_REL);
}

static const nl_px_tls_host_ops_t g_pr_tls_ops = {
    pr_tls_ops_mark_done, pr_tls_ops_wake_fd, pr_tls_ops_threads_add
};

/* 隧道线程并发上限（可选保护；未设置/<=0 表示不限）：设置
 * NETLEAF_ENGINE_TLS_THREADS 后，TLS/H2C 隧道线程数达到上限时新请求立即 503，
 * 避免大量 HTTPS 上游连接创建过多线程。计数与迁移共用 pr_tls_threads，
 * 以 CAS 预留名额，避免并发检查-自增竞态。事件化之前的上限保护。 */
static int pr_tunnel_thread_try_acquire(nl_web_engine_t* eng) {
    const char* v = getenv("NETLEAF_ENGINE_TLS_THREADS");
    int cap = (v && v[0]) ? atoi(v) : 0;
    if (cap <= 0) {
        __atomic_add_fetch(&eng->pr_tls_threads, 1, __ATOMIC_ACQ_REL);
        return 1;
    }
    for (;;) {
        int cur = __atomic_load_n(&eng->pr_tls_threads, __ATOMIC_ACQUIRE);
        if (cur >= cap) return 0;
        if (__atomic_compare_exchange_n(&eng->pr_tls_threads, &cur, cur + 1, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 1;
    }
}

// 给 proxy 连接分配 ring 槽（O(1) 取回收栈顶），失败返回 -1
static int pr_alloc_slot(nl_web_engine_t* eng) {
    if (eng->count >= eng->cap || eng->free_top < 0) return -1;
    int idx = eng->free[eng->free_top--];
    /* 第188轮：count 会被伸缩监督线程跨线程读取（负载信号），写侧改原子 */
    __atomic_add_fetch(&eng->count, 1, __ATOMIC_RELAXED);
    return idx;
}

// 归还 ring 槽
/* ---- INFO 档访问日志（第97轮，按槽位存储）----
 * 引擎事件循环会交错处理多个在途请求（等上游、等客户端可写），日志记录
 * 必须随槽位走 —— 线程局部会被后到请求覆盖。错误响应状态码例外：
 * send_error 只有 fd，经线程局部桥由 flush 取走（同栈关槽，见 nl_filesrv.h）。 */
static void pr_acc_begin(nl_web_engine_t* eng, int idx, const char* method, const char* path) {
    if (nl_log_get_level() != NL_LOG_INFO) return;   /* 非 INFO 档不登记，与 DEBUG 档互斥 */
    if (!eng->pr_acc) return;
    nl_px_acc_slot_begin(&eng->pr_acc[idx],
                         eng->pr_acc_st ? &eng->pr_acc_st[idx] : NULL,
                         method, path);
}

static void pr_acc_status(nl_web_engine_t* eng, int idx, int status) {
    nl_px_acc_slot_status(eng->pr_acc ? &eng->pr_acc[idx] : NULL,
                          eng->pr_acc_st ? &eng->pr_acc_st[idx] : NULL, status);
}

static void pr_acc_flush(nl_web_engine_t* eng, int idx) {
    int tls = nl_filesrv_acc_take_status();   /* 每次必取走清零，不残留到下一请求 */
    int st = 0;
    char* line = nl_px_acc_slot_take(eng->pr_acc ? &eng->pr_acc[idx] : NULL,
                                     eng->pr_acc_st ? &eng->pr_acc_st[idx] : NULL, &st);
    if (!line) return;
    nl_filesrv_acc_emit(line, st ? st : tls);
    free(line);
}

static void pr_free_slot(nl_web_engine_t* eng, int idx) {
    if (idx < 0 || idx >= eng->cap) return;
    pr_acc_flush(eng, idx);   /* INFO 档访问日志兜底输出（未响应即关闭的请求） */
    if (eng->pr_tls_nb && eng->pr_tls_nb[idx]) {
        nl_px_tls_api nbapi;
        if (nl_px_tls_contract_get(&nbapi) && nbapi.conn_free)
            nbapi.conn_free(eng->pr_tls_nb[idx]);
        eng->pr_tls_nb[idx] = NULL;
    }
    /* 6i：事件中继待写缓冲（会话已在上方释放） */
    if (eng->pr_tls_pend && eng->pr_tls_pend[idx]) {
        free(eng->pr_tls_pend[idx]);
        eng->pr_tls_pend[idx] = NULL;
    }
    if (eng->pr_tls_pend_len) eng->pr_tls_pend_len[idx] = 0;
    if (eng->pr_tls_pend_off) eng->pr_tls_pend_off[idx] = 0;
    /* 7b：h2 事件化会话（不关 fd、不释放 tls_conn——fd 由本函数调用方
     * 或 pr_tls_relay_close 处理，tls_conn 已在上方释放） */
    if (eng->pr_tls_h2ev && eng->pr_tls_h2ev[idx]) {
        nl_px_h2u_ev_destroy(eng->pr_tls_h2ev[idx]);
        eng->pr_tls_h2ev[idx] = NULL;
    }
    if (eng->pr_tls_hdl && eng->pr_tls_hdl[idx]) {
        nl_px_tls_owner_destroy(eng->pr_tls_hdl[idx]);
        eng->pr_tls_hdl[idx] = NULL;
    }
    /* 第206轮：WS 连接收口 —— 槽位回收前通知 on_close（幂等：通知函数先摘
     * PR_PHASE_WS 标记再回调，CLOSE 帧路径已提前通知过则此处跳过）。
     * 必须在清理 pr_route_ptr/pr_state 之前执行（回调要取路由与 user_data）。 */
    pr_ws_notify_close(eng, idx);
    if (eng->pr_hbuf[idx])     { free(eng->pr_hbuf[idx]);     eng->pr_hbuf[idx] = NULL; }
    if (eng->pr_hbuf_out[idx]) { free(eng->pr_hbuf_out[idx]); eng->pr_hbuf_out[idx] = NULL; }
    if (eng->pr_up_buf[idx])   { free(eng->pr_up_buf[idx]);   eng->pr_up_buf[idx] = NULL; }
    if (eng->pr_up_key && eng->pr_up_key[idx]) { free(eng->pr_up_key[idx]); eng->pr_up_key[idx] = NULL; }
    // P2/P3: 本地响应缓冲 + 文件句柄释放
    // BODY_FILE: pr_body_src 指向 FILE*，需 fclose
    // BODY_MEM:  pr_body_src 指向 route->content（引擎持有），不 free
    if (eng->pr_outbuf[idx])   { free(eng->pr_outbuf[idx]);   eng->pr_outbuf[idx] = NULL; }
    if (eng->pr_body_src[idx]) {
        if (eng->pr_body_kind[idx] == PR_BODY_FILE)
            fclose((FILE*)eng->pr_body_src[idx]);
        else if (eng->pr_body_kind[idx] == PR_BODY_SENDFILE)
            close((int)(intptr_t)eng->pr_body_src[idx]);  /* P10: sendfile fd */
        eng->pr_body_src[idx] = NULL;
    }
    eng->pr_state[idx] = 0;
    eng->pr_fd_client[idx] = -1;
    eng->pr_fd_upstream[idx] = 0;
    if (eng->pr_dns_req) eng->pr_dns_req[idx] = NULL;   /* 第133轮：在途解析任务作废（结果到达时丢弃） */
    eng->pr_route_idx[idx] = -1;
    if (eng->pr_route_ptr) eng->pr_route_ptr[idx] = NULL;   // P5: 重置缓存的 route 指针
    if (eng->pr_last_active_ms) eng->pr_last_active_ms[idx] = 0;  // P7: 重置空闲超时时间戳
    if (eng->pr_hdr_len) eng->pr_hdr_len[idx] = 0;
    if (eng->pr_remain) eng->pr_remain[idx] = 0;
    if (eng->pr_up) nl_px_upstate_reset(&eng->pr_up[idx]);
    // P2: 重置全异步输出字段
    if (eng->pr_role) eng->pr_role[idx] = PR_ROLE_LOCAL;
    if (eng->pr_phase) eng->pr_phase[idx] = PR_PHASE_READ_REQ;
    if (eng->pr_out_len) eng->pr_out_len[idx] = 0;
    if (eng->pr_out_off) eng->pr_out_off[idx] = 0;
    if (eng->pr_body_remain) eng->pr_body_remain[idx] = 0;
    if (eng->pr_body_offset) eng->pr_body_offset[idx] = 0;
    if (eng->pr_body_kind) eng->pr_body_kind[idx] = PR_BODY_NONE;
    if (eng->pr_use_chunked) eng->pr_use_chunked[idx] = 0;
    if (eng->pr_req_drain) eng->pr_req_drain[idx] = 0;
    eng->free[++(eng->free_top)] = idx;
    if (__atomic_load_n(&eng->count, __ATOMIC_RELAXED) > 0)
        __atomic_sub_fetch(&eng->count, 1, __ATOMIC_RELAXED);
    // 第190轮：背压解除 —— ring 满时 listen 已被摘除，有空闲槽位就挂回 epoll。
    // 必须在 count-- / free_top++ 之后，保证挂回后 accept立刻拿得到槽。
    if (eng->ring_full && eng->epfd >= 0 && eng->sock >= 0) {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.u64 = 0xFFFFFFFFu;   // 哨兵：listen fd（与注册处一致；高32位=0）
        if (epoll_ctl(eng->epfd, EPOLL_CTL_ADD, eng->sock, &ev) == 0)
            eng->ring_full = 0;
    }
}

/* ---------------- HTTPS 上游 TLS 隧道（Linux） ----------------
 * 线程独占两个 fd 完成 TLS 握手与双向收发；结束后只写完成标记并唤醒管道，
 * 槽位一律由引擎线程回收（单线程 epoll 模型不允许多线程改 ring）。
 * ------------------------------------------------------------ */
typedef struct pr_tls_tunnel_arg_linux {
    nl_web_engine_t* eng;
    int  idx;
    pr_tls_owner_t* owner;
    int  cfd, ufd;
    int  init_len;
    char* init;
    char host[512];
    void* tls_conn;   /* 非空：握手已在引擎事件循环完成后移交 */
    int  is_h2;       /* 预握手会话的 ALPN h2 结果 */
} pr_tls_tunnel_arg_linux_t;

static void* pr_tls_tunnel_thread_linux(void* param) {
    pr_tls_tunnel_arg_linux_t* a = (pr_tls_tunnel_arg_linux_t*)param;
    nl_web_engine_t* eng = a->eng;
    int idx = a->idx, cfd = a->cfd, ufd = a->ufd;
    int init_len = a->init_len;
    char* init = a->init;
    pr_tls_owner_t* owner = a->owner;
    char host[512];
    memcpy(host, a->host, sizeof(host));
    void* pre_conn = a->tls_conn;
    int pre_is_h2 = a->is_h2;
    free(a);

    nl_px_tls_api api;
    void* tls_conn = NULL;
    const char* alpn = NULL;
    if (!nl_px_tls_contract_get(&api) || !api.conn_read ||
        !api.conn_write || !api.conn_free) {
        nl_log(NL_LOG_ERROR,
               "proxy: TLS session unavailable for upstream %s (refusing plaintext fallback)", host);
        send_http_error(cfd, 502, "Bad Gateway");
        close(cfd);
        close(ufd);
        free(init);
        nl_px_tls_owner_finish(owner, &g_pr_tls_ops);
        return NULL;
    }
    if (pre_conn) {
        tls_conn = pre_conn;
    } else if (api.conn_wrap) {
        tls_conn = api.conn_wrap(ufd, host, &alpn);
    }

    if (!tls_conn) {
        nl_log(NL_LOG_ERROR,
                  "proxy: TLS session unavailable for upstream %s (refusing plaintext fallback)", host);
        send_http_error(cfd, 502, "Bad Gateway");
        close(cfd);
        close(ufd);
    } else if (pre_conn ? pre_is_h2 : (alpn && strcmp(alpn, "h2") == 0)) {
        /* 上游协商出 h2：改用 H2 帧交换（内部负责关闭双方 fd 与释放 TLS 会话） */
        (void)nl_px_h2_upstream_run((intptr_t)cfd, (intptr_t)ufd, tls_conn, &api,
                                    init, init_len, 60000);
    } else {
        (void)nl_px_tls_tunnel_run((intptr_t)cfd, (intptr_t)ufd, tls_conn, &api,
                                   init, init_len, 60000);
    }
    free(init);
    (void)eng;
    (void)idx;
    nl_px_tls_owner_finish(owner, &g_pr_tls_ops);
    return NULL;
}

/* 把已建立的上游连接移交隧道线程；成功 1，失败已回 502 并回收槽位。 */
static int pr_tls_start_tunnel_linux(nl_web_engine_t* eng, int idx, int cfd, int ufd,
                                     const char* host, const char* init, int init_len) {
    int slot_ok = (eng && idx >= 0 && idx < eng->cap &&
                   eng->pr_tls_done && eng->wake_pipe[1] >= 0) ? 1 : 0;
    if (!slot_ok || !init || init_len <= 0) {
        nl_log(NL_LOG_WARN,
               "proxy: TLS tunnel start rejected (slot_ok=%d init_len=%d)",
               slot_ok, init_len);
        if (cfd >= 0) { send_http_error(cfd, 502, "Bad Gateway"); close(cfd); }
        if (ufd > 0) close(ufd);
        if (slot_ok) { eng->pr_fd_client[idx] = -1; eng->pr_fd_upstream[idx] = 0; pr_free_slot(eng, idx); }
        return 0;
    }

    pr_tls_tunnel_arg_linux_t* a = (pr_tls_tunnel_arg_linux_t*)calloc(1, sizeof(*a));
    if (a) {
        a->init = (char*)malloc((size_t)init_len);
        if (!a->init) { free(a); a = NULL; }
    }
    if (!a) {
        nl_log(NL_LOG_ERROR, "proxy: TLS tunnel argument allocation failed (slot %d)", idx);
        send_http_error(cfd, 502, "Bad Gateway");
        close(cfd);
        close(ufd);
        eng->pr_fd_client[idx] = -1;
        eng->pr_fd_upstream[idx] = 0;
        pr_free_slot(eng, idx);
        return 0;
    }
    memcpy(a->init, init, (size_t)init_len);
    a->init_len = init_len;
    a->eng = eng;
    a->idx = idx;
    pr_tls_owner_t* owner = nl_px_tls_owner_create(eng, idx);
    if (!owner) {
        nl_log(NL_LOG_ERROR, "proxy: TLS tunnel owner allocation failed (slot %d)", idx);
        free(a->init);
        free(a);
        send_http_error(cfd, 502, "Bad Gateway");
        close(cfd);
        close(ufd);
        eng->pr_fd_client[idx] = -1;
        eng->pr_fd_upstream[idx] = 0;
        pr_free_slot(eng, idx);
        return 0;
    }
    a->owner = owner;
    if (eng->pr_tls_hdl) eng->pr_tls_hdl[idx] = owner;
    a->cfd = cfd;
    a->ufd = ufd;
    snprintf(a->host, sizeof(a->host), "%s", host ? host : "");

    // 引擎不再监听客户端 fd（上游 fd 从未注册）；fd 由隧道线程最终 close
    epoll_ctl(eng->epfd, EPOLL_CTL_DEL, cfd, NULL);
    eng->pr_state[idx] = PR_ST_ACTIVE | PR_ST_TLS;

    if (!pr_tunnel_thread_try_acquire(eng)) {
        nl_log(NL_LOG_WARN, "proxy: TLS tunnel thread limit reached (slot %d)", idx);
        if (eng->pr_tls_hdl && eng->pr_tls_hdl[idx] == owner) eng->pr_tls_hdl[idx] = NULL;
        nl_px_tls_owner_destroy(owner);
        free(a->init);
        free(a);
        send_http_error(cfd, 503, "Service Unavailable");
        close(cfd);
        close(ufd);
        pr_free_slot(eng, idx);
        return 0;
    }
    pthread_t th;
    if (nl_thread_create(&th, pr_tls_tunnel_thread_linux, a) != 0) {
        nl_log(NL_LOG_ERROR, "proxy: TLS tunnel thread creation failed (slot %d)", idx);
        __atomic_sub_fetch(&eng->pr_tls_threads, 1, __ATOMIC_ACQ_REL);
        if (eng->pr_tls_hdl && eng->pr_tls_hdl[idx] == owner) eng->pr_tls_hdl[idx] = NULL;
        nl_px_tls_owner_destroy(owner);
        free(a->init);
        free(a);
        send_http_error(cfd, 502, "Bad Gateway");
        close(cfd);
        close(ufd);
        pr_free_slot(eng, idx);
        return 0;
    }
    pthread_detach(th);
    return 1;
}

/* 事件编码函数在后面定义，握手辅助函数需要引用（前置声明） */
static uint64_t pr_ev_pack(int idx, int is_up, int fd);
static void pr_error_close_async(nl_web_engine_t* eng, int idx, int status,
                                 const char* msg);

/* ------------------------------------------------------------
 * 第234轮：HTTPS 上游 TLS 握手事件化
 * 原实现把 fd 直接交给隧道线程，线程内 conn_wrap 阻塞等待握手完成。
 * 现在先用非阻塞会话在引擎事件循环里推进握手，完成后才移交线程做中继：
 *   - 握手期间槽位不置 PR_ST_TLS（事件仍需本线程处理），phase=PR_PHASE_TLS_HS；
 *   - 客户端 fd 先摘 epoll（握手不读客户端），上游 fd 按 want 方向挂事件；
 *   - 失败/超时路径回 502，会话由 pr_free_slot 统一释放。
 * ------------------------------------------------------------ */
static void pr_tls_hs_fail_linux(nl_web_engine_t* eng, int idx, int send_502) {
    int cfd = eng->pr_fd_client[idx];
    int ufd = eng->pr_fd_upstream[idx];
    if (eng->pr_tls_nb && eng->pr_tls_nb[idx]) {
        nl_px_tls_api api;
        if (nl_px_tls_contract_get(&api) && api.conn_free)
            api.conn_free(eng->pr_tls_nb[idx]);
        eng->pr_tls_nb[idx] = NULL;
    }
    if (ufd > 0) { epoll_ctl(eng->epfd, EPOLL_CTL_DEL, ufd, NULL); close(ufd); }
    eng->pr_fd_upstream[idx] = 0;
    if (cfd >= 0) {
        if (send_502) {
            pr_error_close_async(eng, idx, 502, "Bad Gateway");
            return;
        }
        epoll_ctl(eng->epfd, EPOLL_CTL_DEL, cfd, NULL);
        close(cfd);
        eng->pr_fd_client[idx] = -1;
    }
    pr_free_slot(eng, idx);
}

/* ------------------------------------------------------------
 * 6i：HTTPS 上游 TLS 中继事件化（NETLEAF_WEB_TLS_EVENT=1，opt-in）
 *
 * 握手完成后不再移交隧道线程（h2 除外），http/1.1 双向中继由引擎
 * epoll 状态机推进：
 *   - 会话存 pr_tls_nb[idx]（pr_free_slot 统一释放）；
 *   - 上游→客户端：conn_read 读净明文 → 非阻塞 send；慢客户端余量存
 *     pr_up_buf + pr_remain，挂 EPOLLOUT 补发；
 *   - 客户端→上游：recv 至多一块 → conn_write；WANT 余量存 pend 缓冲，
 *     挂上游 EPOLLOUT 续写；
 *   - 防忙等（水平触发）：pend 非空摘客户端监听、remain 非空摘上游监听
 *     （排空后重挂，迟到事件自然补达）；conn_write WANT 且本轮无进展时
 *     不挂 EPOLLOUT，由每秒空闲扫描重试；
 *   - 上游 EOF 区分：conn_read 返回 0 时用 MSG_PEEK 探底层（不消费密文，
 *     不影响会话），PEEK=0 即 TCP EOF，正常收尾。
 * 默认（未开 env）仍走隧道线程，语义不变。
 * ------------------------------------------------------------ */
#define NL_TLS_RELAY_BUF 16384

static int pr_tls_relay_enabled(void) {
    const char* v = getenv("NETLEAF_WEB_TLS_EVENT");
    return v && v[0] && v[0] != '0';
}

/* 关闭中继槽：摘监听 + close 双 fd；会话/缓冲由 pr_free_slot 统一释放 */
static void pr_tls_relay_close(nl_web_engine_t* eng, int idx) {
    int cfd = eng->pr_fd_client[idx];
    int ufd = eng->pr_fd_upstream[idx];
    if (cfd >= 0) { epoll_ctl(eng->epfd, EPOLL_CTL_DEL, cfd, NULL); close(cfd); }
    if (ufd > 0)  { epoll_ctl(eng->epfd, EPOLL_CTL_DEL, ufd, NULL); close(ufd); }
    eng->pr_fd_client[idx] = -1;
    eng->pr_fd_upstream[idx] = 0;
    pr_free_slot(eng, idx);
}

static char* pr_tls_relay_pend_buf(nl_web_engine_t* eng, int idx) {
    if (!eng->pr_tls_pend[idx])
        eng->pr_tls_pend[idx] = (char*)malloc(NL_TLS_RELAY_BUF);
    return eng->pr_tls_pend[idx];
}

/* 重算双 fd 监听。MOD 失败（此前被 DEL）则 ADD；pend_progress=本轮
 * conn_write 是否有进展（无进展不挂 EPOLLOUT，防 WANT 水平触发忙等）。 */
static void pr_tls_relay_arm(nl_web_engine_t* eng, int idx, int pend_progress) {
    int cfd = eng->pr_fd_client[idx];
    int ufd = eng->pr_fd_upstream[idx];
    int pend = eng->pr_tls_pend_len[idx] > 0;
    int remain = eng->pr_remain[idx] > 0;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    if (cfd >= 0) {
        /* remain>0 时只挂 EPOLLOUT：客户端若还在发数据，EPOLLIN 水平
         * 触发会反复唤醒而本步又不读（防覆写），形成忙等；余量排空后
         * 重挂 EPOLLIN，内核缓冲数据立即补达。pend 与 remain 并存时
         * 也挂 EPOLLOUT（借可写事件推进双侧余量，避免仅剩扫描兜底）。 */
        if (remain) {
            ev.events = EPOLLOUT;
            ev.data.u64 = pr_ev_pack(idx, 0, cfd);
            if (epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &ev) != 0)
                epoll_ctl(eng->epfd, EPOLL_CTL_ADD, cfd, &ev);
        } else if (pend) {
            epoll_ctl(eng->epfd, EPOLL_CTL_DEL, cfd, NULL);
        } else {
            ev.events = EPOLLIN | EPOLLRDHUP;
            ev.data.u64 = pr_ev_pack(idx, 0, cfd);
            if (epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &ev) != 0)
                epoll_ctl(eng->epfd, EPOLL_CTL_ADD, cfd, &ev);
        }
    }
    memset(&ev, 0, sizeof(ev));
    if (ufd > 0) {
        if (remain) {
            epoll_ctl(eng->epfd, EPOLL_CTL_DEL, ufd, NULL);
        } else {
            ev.events = EPOLLIN | EPOLLRDHUP |
                        ((pend && pend_progress) ? EPOLLOUT : 0);
            ev.data.u64 = pr_ev_pack(idx, 1, ufd);
            if (epoll_ctl(eng->epfd, EPOLL_CTL_MOD, ufd, &ev) != 0)
                epoll_ctl(eng->epfd, EPOLL_CTL_ADD, ufd, &ev);
        }
    }
}

/* 推进一轮中继。返回 1=槽位已关闭（调用方不得再触碰），0=仍活跃。 */
static int pr_tls_relay_step(nl_web_engine_t* eng, int idx) {
    nl_px_tls_api api;
    void* conn = eng->pr_tls_nb ? eng->pr_tls_nb[idx] : NULL;
    int cfd = eng->pr_fd_client[idx];
    int ufd = eng->pr_fd_upstream[idx];
    if (!conn || cfd < 0 || ufd <= 0 ||
        !nl_px_tls_contract_get(&api) || !api.conn_read || !api.conn_write) {
        pr_tls_relay_close(eng, idx);
        return 1;
    }
    int progressed = 0;
    int pend_progress = 0;

    /* 1) 客户端→上游余量续写 */
    while (eng->pr_tls_pend_len[idx] > eng->pr_tls_pend_off[idx]) {
        int w = api.conn_write(conn,
                               eng->pr_tls_pend[idx] + eng->pr_tls_pend_off[idx],
                               eng->pr_tls_pend_len[idx] - eng->pr_tls_pend_off[idx]);
        if (w > 0) {
            eng->pr_tls_pend_off[idx] += w;
            progressed = 1; pend_progress = 1;
            continue;
        }
        if (w == 0) break;   /* WANT：等上游事件或每秒扫描重试 */
        pr_tls_relay_close(eng, idx);
        return 1;
    }
    if (eng->pr_tls_pend_off[idx] >= eng->pr_tls_pend_len[idx])
        eng->pr_tls_pend_len[idx] = eng->pr_tls_pend_off[idx] = 0;

    /* 2) 上游→客户端余量补发（慢客户端） */
    while (eng->pr_remain[idx] > 0) {
        ssize_t w = send(cfd, eng->pr_up_buf[idx],
                         (size_t)eng->pr_remain[idx], MSG_NOSIGNAL);
        if (w > 0) {
            if (w < eng->pr_remain[idx])
                memmove(eng->pr_up_buf[idx], eng->pr_up_buf[idx] + w,
                        (size_t)(eng->pr_remain[idx] - w));
            eng->pr_remain[idx] -= (int)w;
            progressed = 1;
            continue;
        }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        pr_tls_relay_close(eng, idx);
        return 1;
    }

    /* 3) 上游→客户端：读净明文（余量未排空不读，防覆写 up_buf） */
    if (eng->pr_remain[idx] == 0) {
        for (;;) {
            int n = api.conn_read(conn, eng->pr_up_buf[idx], PR_PROXY_BUF_SZ);
            if (n > 0) {
                ssize_t w = send(cfd, eng->pr_up_buf[idx], (size_t)n, MSG_NOSIGNAL);
                if (w > 0) {
                    if (w < n) {
                        memmove(eng->pr_up_buf[idx], eng->pr_up_buf[idx] + w,
                                (size_t)(n - w));
                        eng->pr_remain[idx] = (int)(n - w);
                    }
                    progressed = 1;
                    if (eng->pr_remain[idx] > 0) break;  /* 客户端慢：等可写 */
                    continue;
                }
                if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    eng->pr_remain[idx] = n;             /* 整块未发 */
                    break;
                }
                pr_tls_relay_close(eng, idx);
                return 1;
            }
            if (n == 0) {
                /* 区分 WANT 与底层 EOF：PEEK 不消费密文、不影响会话 */
                char probe;
                ssize_t p = recv(ufd, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
                if (p == 0) {          /* 上游 TCP EOF：正常收尾 */
                    pr_tls_relay_close(eng, idx);
                    return 1;
                }
                break;                 /* 暂无明文 */
            }
            /* 上游错误/EOF：正常收尾（与线程模式 status=0 语义一致） */
            pr_tls_relay_close(eng, idx);
            return 1;
        }
    }

    /* 4) 客户端→上游：无在途余量才读新块（至多一块，背压串行） */
    if (eng->pr_tls_pend_len[idx] == 0 && eng->pr_remain[idx] == 0) {
        char tmp[NL_TLS_RELAY_BUF];
        ssize_t n = recv(cfd, tmp, sizeof(tmp), 0);
        if (n > 0) {
            int off = 0;
            while (off < n) {
                int w = api.conn_write(conn, tmp + off, (int)(n - off));
                if (w > 0) {
                    off += w;
                    progressed = 1; pend_progress = 1;
                    continue;
                }
                if (w == 0) {
                    char* pb = pr_tls_relay_pend_buf(eng, idx);
                    if (!pb) { pr_tls_relay_close(eng, idx); return 1; }
                    memcpy(pb, tmp + off, (size_t)(n - off));
                    eng->pr_tls_pend_len[idx] = (int)(n - off);
                    eng->pr_tls_pend_off[idx] = 0;
                    break;
                }
                pr_tls_relay_close(eng, idx);
                return 1;
            }
        } else if (n == 0) {
            pr_tls_relay_close(eng, idx);   /* 客户端关闭 */
            return 1;
        } else if (!(errno == EAGAIN || errno == EWOULDBLOCK)) {
            pr_tls_relay_close(eng, idx);
            return 1;
        }
    }

    if (progressed) eng->pr_last_active_ms[idx] = pr_pool_now_ms();
    pr_tls_relay_arm(eng, idx, pend_progress);
    return 0;
}

/* H2 响应由公共层持有并按实际发送量推进，平台仅负责重新关注就绪事件。 */
static int pr_tls_h2_step(nl_web_engine_t* eng, int idx) {
    nl_px_h2u_ev_t* ev = eng->pr_tls_h2ev ? eng->pr_tls_h2ev[idx] : NULL;
    int cfd = eng->pr_fd_client[idx];
    int ufd = eng->pr_fd_upstream[idx];
    if (!ev || cfd < 0 || ufd <= 0) { pr_tls_relay_close(eng, idx); return 1; }

    int progressed = 0;
    int rc = nl_px_h2u_ev_relay(ev, (intptr_t)cfd, &progressed);
    if (progressed) eng->pr_last_active_ms[idx] = pr_pool_now_ms();
    if (rc <= 0) {
        if (rc == NL_PX_H2U_EV_ERR) send_http_error(cfd, 502, "Bad Gateway");
        pr_tls_relay_close(eng, idx);
        return 1;
    }
    int client = rc == NL_PX_H2U_EV_CLIENT_WRITE;
    int fd = client ? cfd : ufd;
    struct epoll_event watch = {0};
    if (client) epoll_ctl(eng->epfd, EPOLL_CTL_DEL, ufd, NULL);
    watch.events = client ? EPOLLOUT : EPOLLRDHUP |
        (rc == NL_PX_H2U_EV_WANT_WRITE ? EPOLLOUT : EPOLLIN);
    watch.data.u64 = pr_ev_pack(idx, !client, fd);
    if (epoll_ctl(eng->epfd, EPOLL_CTL_MOD, fd, &watch) != 0 &&
        (errno != ENOENT || epoll_ctl(eng->epfd, EPOLL_CTL_ADD, fd, &watch) != 0)) {
        nl_log(NL_LOG_WARN, "Web: H2 relay watch failed (fd=%d, errno=%d)", fd, errno);
        pr_tls_relay_close(eng, idx);
        return 1;
    }
    return 0;
}

/* 进入 h2 事件中继。返回 1=已接管，0=未接管（无副作用，回退线程）。 */
static int pr_tls_h2_start(nl_web_engine_t* eng, int idx, int cfd, int ufd,
                           void* tls_conn, const char* init, int init_len) {
    nl_px_tls_api api;
    if (!nl_px_tls_contract_get(&api) ||
        !api.conn_read || !api.conn_write || !api.conn_free)
        return 0;
    if (!eng->pr_tls_h2ev || !eng->pr_tls_nb) return 0;
    nl_px_h2u_ev_t* ev = nl_px_h2u_ev_create(ufd, tls_conn, &api, init, init_len, 60000);
    if (!ev) return 0;
    eng->pr_tls_h2ev[idx] = ev;
    eng->pr_tls_nb[idx] = tls_conn;   /* 所有权转引擎（pr_free_slot 统一释放） */
    eng->pr_remain[idx] = 0;
    eng->pr_phase[idx] = PR_PHASE_TLS_RELAY;
    eng->pr_role[idx] = PR_ROLE_PROXY;
    eng->pr_state[idx] = PR_ST_ACTIVE | (eng->pr_state[idx] & PR_ST_SEEN);
    eng->pr_hdr_len[idx] = 0;
    eng->pr_last_active_ms[idx] = pr_pool_now_ms();
    (void)cfd;
    nl_log(NL_LOG_INFO, "Web: TLS h2 relay event mode (slot %d, ufd %d)", idx, ufd);
    (void)pr_tls_h2_step(eng, idx);
    return 1;
}

/* 进入事件中继。返回 1=已接管（成功或已失败回收），0=未接管（无任何
 * 副作用，调用方回退线程路径）。失败回退只发生在写出任何字节之前。 */
static int pr_tls_relay_start(nl_web_engine_t* eng, int idx, int cfd, int ufd,
                              void* tls_conn, const char* init, int init_len) {
    nl_px_tls_api api;
    if (!nl_px_tls_contract_get(&api) ||
        !api.conn_read || !api.conn_write || !api.conn_free)
        return 0;
    if (init_len > NL_TLS_RELAY_BUF) return 0;   /* 首包超 pend 容量：回退线程 */
    if (!eng->pr_tls_pend || !eng->pr_tls_nb) return 0;
    if (!eng->pr_up_buf[idx])
        eng->pr_up_buf[idx] = (char*)malloc(PR_PROXY_BUF_SZ);
    if (!eng->pr_up_buf[idx]) return 0;
    char* pb = pr_tls_relay_pend_buf(eng, idx);
    if (!pb) return 0;
    memcpy(pb, init, (size_t)init_len);
    eng->pr_tls_pend_len[idx] = init_len;
    eng->pr_tls_pend_off[idx] = 0;
    eng->pr_tls_nb[idx] = tls_conn;   /* 所有权转引擎（pr_free_slot 统一释放） */
    eng->pr_remain[idx] = 0;
    eng->pr_phase[idx] = PR_PHASE_TLS_RELAY;
    eng->pr_role[idx] = PR_ROLE_PROXY;
    eng->pr_state[idx] = PR_ST_ACTIVE | (eng->pr_state[idx] & PR_ST_SEEN);
    eng->pr_hdr_len[idx] = 0;
    eng->pr_last_active_ms[idx] = pr_pool_now_ms();
    (void)cfd;
    nl_log(NL_LOG_INFO, "Web: TLS relay event mode (slot %d, ufd %d)", idx, ufd);
    (void)pr_tls_relay_step(eng, idx);   /* 立即发 initial + 挂事件 */
    return 1;
}

/* 握手完成：建立所有权句柄并按 ALPN 移交隧道线程做中继。
 * 返回 1 表示已接管会话（成功或已失败回收），0 表示未接管（调用方回退旧路径）。 */
static int pr_tls_hs_handoff_linux(nl_web_engine_t* eng, int idx, int cfd, int ufd,
                                    int is_h2, void* tls_conn) {
    if (!eng || idx < 0 || idx >= eng->cap || !eng->pr_tls_done ||
        eng->wake_pipe[1] < 0 || !tls_conn) {
        nl_px_tls_api api;
        if (tls_conn && nl_px_tls_contract_get(&api) && api.conn_free)
            api.conn_free(tls_conn);
        return 0;
    }
    /* 所有权已由调用方转交（tls_conn），此处不再释放 pr_tls_nb 中的旧指针 */
    int init_len = eng->pr_hdr_len[idx];
    const char* init = eng->pr_hbuf_out[idx];

    /* 6i：事件中继（opt-in）——http/1.1 且首包可容 pend 时不建线程。
     * 返回 1=已接管；0=无副作用，继续下方线程路径。 */
    if (!is_h2 && init && init_len > 0 && pr_tls_relay_enabled() &&
        pr_tls_relay_start(eng, idx, cfd, ufd, tls_conn, init, init_len))
        return 1;
    /* 7b：h2 上游事件中继（opt-in）——ALPN=h2 时走公共层步进出交换。 */
    if (is_h2 && init && init_len > 0 && pr_tls_relay_enabled() &&
        pr_tls_h2_start(eng, idx, cfd, ufd, tls_conn, init, init_len))
        return 1;

    pr_tls_tunnel_arg_linux_t* a = (pr_tls_tunnel_arg_linux_t*)calloc(1, sizeof(*a));
    if (a) {
        a->init = (char*)malloc((size_t)(init_len > 0 ? init_len : 1));
        if (!a->init) { free(a); a = NULL; }
    }
    if (!a || init_len <= 0 || !init) {
        nl_log(NL_LOG_ERROR,
               "proxy: TLS handshake handoff allocation failed (slot %d, init_len=%d)",
               idx, init_len);
        if (a) { free(a->init); free(a); }
        nl_px_tls_api api;
        if (nl_px_tls_contract_get(&api) && api.conn_free) api.conn_free(tls_conn);
        send_http_error(cfd, 502, "Bad Gateway");
        if (ufd > 0) { epoll_ctl(eng->epfd, EPOLL_CTL_DEL, ufd, NULL); close(ufd); }
        close(cfd);
        eng->pr_fd_upstream[idx] = 0;
        eng->pr_fd_client[idx] = -1;
        pr_free_slot(eng, idx);
        return 1;
    }
    memcpy(a->init, init, (size_t)init_len);
    a->init_len = init_len;
    a->eng = eng;
    a->idx = idx;
    a->cfd = cfd;
    a->ufd = ufd;
    a->tls_conn = tls_conn;      /* 所有权转移给线程 */
    a->is_h2 = is_h2;

    pr_tls_owner_t* owner = nl_px_tls_owner_create(eng, idx);
    if (!owner) {
        nl_log(NL_LOG_ERROR, "proxy: TLS tunnel owner allocation failed (slot %d)", idx);
        nl_px_tls_api api;
        if (nl_px_tls_contract_get(&api) && api.conn_free) api.conn_free(tls_conn);
        free(a->init);
        free(a);
        send_http_error(cfd, 502, "Bad Gateway");
        if (ufd > 0) { epoll_ctl(eng->epfd, EPOLL_CTL_DEL, ufd, NULL); close(ufd); }
        close(cfd);
        eng->pr_fd_upstream[idx] = 0;
        eng->pr_fd_client[idx] = -1;
        pr_free_slot(eng, idx);
        return 1;
    }
    a->owner = owner;
    if (eng->pr_tls_hdl) eng->pr_tls_hdl[idx] = owner;

    if (!pr_tunnel_thread_try_acquire(eng)) {
        nl_log(NL_LOG_WARN, "proxy: TLS tunnel thread limit reached (slot %d)", idx);
        if (eng->pr_tls_hdl && eng->pr_tls_hdl[idx] == owner) eng->pr_tls_hdl[idx] = NULL;
        nl_px_tls_owner_destroy(owner);
        nl_px_tls_api api;
        if (nl_px_tls_contract_get(&api) && api.conn_free) api.conn_free(tls_conn);
        free(a->init);
        free(a);
        send_http_error(cfd, 503, "Service Unavailable");
        if (ufd > 0) { epoll_ctl(eng->epfd, EPOLL_CTL_DEL, ufd, NULL); close(ufd); }
        close(cfd);
        eng->pr_fd_upstream[idx] = 0;
        eng->pr_fd_client[idx] = -1;
        pr_free_slot(eng, idx);
        return 1;
    }

    /* 线程接管上游 fd；引擎不再监听该 fd（见 PR_ST_TLS 跳过事件） */
    if (ufd > 0) epoll_ctl(eng->epfd, EPOLL_CTL_DEL, ufd, NULL);
    if (eng->pr_tls_nb) eng->pr_tls_nb[idx] = NULL;   /* 线程持有会话 */
    eng->pr_state[idx] = PR_ST_ACTIVE | PR_ST_TLS;
    eng->pr_hdr_len[idx] = 0;

    pthread_t th;
    if (nl_thread_create(&th, pr_tls_tunnel_thread_linux, a) != 0) {
        nl_log(NL_LOG_ERROR, "proxy: TLS tunnel thread creation failed (slot %d)", idx);
        __atomic_sub_fetch(&eng->pr_tls_threads, 1, __ATOMIC_ACQ_REL);
        if (eng->pr_tls_hdl && eng->pr_tls_hdl[idx] == owner) eng->pr_tls_hdl[idx] = NULL;
        nl_px_tls_owner_destroy(owner);
        nl_px_tls_api api;
        if (nl_px_tls_contract_get(&api) && api.conn_free) api.conn_free(tls_conn);
        free(a->init);
        free(a);
        send_http_error(cfd, 502, "Bad Gateway");
        close(cfd);
        eng->pr_fd_upstream[idx] = 0;
        eng->pr_fd_client[idx] = -1;
        pr_free_slot(eng, idx);
        return 1;
    }
    pthread_detach(th);
    return 1;
}

/* 推进一轮握手：done → 移交；WANT → 按方向挂事件；错误 → 502。 */
static void pr_tls_hs_step_linux(nl_web_engine_t* eng, int idx, int ufd, int registered) {
    nl_px_tls_api api;
    void* conn = eng->pr_tls_nb ? eng->pr_tls_nb[idx] : NULL;
    if (!conn) return;
    if (!nl_px_tls_contract_get(&api) || !api.conn_handshake || !api.conn_free) {
        nl_log(NL_LOG_ERROR,
               "proxy: TLS non-blocking handshake unavailable at runtime (slot %d)", idx);
        pr_tls_hs_fail_linux(eng, idx, 1);
        return;
    }
    int want = 0;
    int r = api.conn_handshake(conn, ufd, &want);
    if (r == 1) {
        const char* alpn = api.conn_alpn ? api.conn_alpn(conn) : NULL;
        int is_h2 = (alpn && strcmp(alpn, "h2") == 0) ? 1 : 0;
        if (eng->pr_tls_nb) eng->pr_tls_nb[idx] = NULL;   /* 所有权转交 handoff */
        (void)pr_tls_hs_handoff_linux(eng, idx, eng->pr_fd_client[idx], ufd, is_h2, conn);
        return;
    }
    if (r == 0) {
        struct epoll_event uev;
        memset(&uev, 0, sizeof(uev));
        if (want == 2) uev.events = EPOLLOUT | EPOLLIN | EPOLLRDHUP;
        else           uev.events = EPOLLIN | EPOLLRDHUP;
        uev.data.u64 = pr_ev_pack(idx, 1, ufd);
        int rc = epoll_ctl(eng->epfd, registered ? EPOLL_CTL_MOD : EPOLL_CTL_ADD,
                           ufd, &uev);
        if (rc != 0) {
            nl_log(NL_LOG_WARN,
                   "proxy: TLS handshake epoll_ctl(%s) failed (slot %d, fd %d): %s",
                   registered ? "MOD" : "ADD", idx, ufd, strerror(errno));
            pr_tls_hs_fail_linux(eng, idx, 1);
        }
        return;
    }
    nl_log(NL_LOG_WARN,
           "proxy: TLS handshake failed in event loop (slot %d, ufd %d)", idx, ufd);
    pr_tls_hs_fail_linux(eng, idx, 1);
}

/* 事件循环入口：只处理上游 fd 的握手事件。 */
static void pr_tls_hs_event_linux(nl_web_engine_t* eng, int idx, int is_up, uint32_t events) {
    if (!is_up) return;
    if (events & (EPOLLHUP | EPOLLERR)) {
        nl_log(NL_LOG_WARN,
               "proxy: TLS handshake upstream hangup/error (slot %d, events=0x%x)",
               idx, (unsigned)events);
        pr_tls_hs_fail_linux(eng, idx, 1);
        return;
    }
    pr_tls_hs_step_linux(eng, idx, eng->pr_fd_upstream[idx], 1);
}

/* ------------------------------------------------------------
 * HTTP/2 明文（h2c）桥接：整条连接移交公共层 nl_px_h2（平台无关）。
 * 槽位复用 PR_ST_TLS 语义：引擎不再监听该 fd，线程退出后写完成标记并
 * 唤醒管道，槽位仍由引擎线程统一回收（单线程 epoll 不允许跨线程改 ring）。
 * ------------------------------------------------------------ */
typedef struct pr_h2_arg_linux {
    nl_web_engine_t* eng;
    int  idx;
    pr_tls_owner_t* owner;
    int  cfd;
    int  init_len;
    int  is_upgrade;
    char* init;
} pr_h2_arg_linux_t;

static void* pr_h2_thread_linux(void* param) {
    pr_h2_arg_linux_t* a = (pr_h2_arg_linux_t*)param;
    nl_web_engine_t* eng = a->eng;
    int idx = a->idx, cfd = a->cfd;
    int init_len = a->init_len, is_upgrade = a->is_upgrade;
    char* init = a->init;
    pr_tls_owner_t* owner = a->owner;
    unsigned short port = (unsigned short)eng->server->port;
    free(a);

    (void)nl_px_h2_bridge_run((intptr_t)cfd, (int)port, init,
                              (size_t)init_len, is_upgrade, 60000,
                              eng->server, &g_pr_local_ops_linux);
    free(init);

    (void)eng;
    (void)idx;
    nl_px_tls_owner_finish(owner, &g_pr_tls_ops);
    return NULL;
}

/* 移交成功返回 1；失败已回 502 并回收槽位（返回 0） */
static int pr_h2_start_bridge_linux(nl_web_engine_t* eng, int idx, int cfd,
                                    const char* init, int init_len, int is_upgrade) {
    int slot_ok = (eng && idx >= 0 && idx < eng->cap &&
                   eng->pr_tls_done && eng->wake_pipe[1] >= 0) ? 1 : 0;
    if (!slot_ok || !init || init_len <= 0) {
        nl_log(NL_LOG_WARN,
               "proxy: h2c bridge start rejected (slot_ok=%d init_len=%d)",
               slot_ok, init_len);
        if (cfd >= 0) { send_http_error(cfd, 502, "Bad Gateway"); close(cfd); }
        if (slot_ok) { eng->pr_fd_client[idx] = -1; eng->pr_fd_upstream[idx] = 0; pr_free_slot(eng, idx); }
        return 0;
    }

    pr_h2_arg_linux_t* a = (pr_h2_arg_linux_t*)calloc(1, sizeof(*a));
    if (a) {
        a->init = (char*)malloc((size_t)init_len);
        if (!a->init) { free(a); a = NULL; }
    }
    if (!a) {
        nl_log(NL_LOG_ERROR, "proxy: h2c bridge argument allocation failed (slot %d)", idx);
        send_http_error(cfd, 502, "Bad Gateway");
        close(cfd);
        eng->pr_fd_client[idx] = -1;
        eng->pr_fd_upstream[idx] = 0;
        pr_free_slot(eng, idx);
        return 0;
    }
    memcpy(a->init, init, (size_t)init_len);
    a->init_len = init_len;
    a->eng = eng;
    a->idx = idx;
    pr_tls_owner_t* owner = nl_px_tls_owner_create(eng, idx);
    if (!owner) {
        nl_log(NL_LOG_ERROR, "proxy: h2c bridge owner allocation failed (slot %d)", idx);
        free(a->init);
        free(a);
        send_http_error(cfd, 502, "Bad Gateway");
        close(cfd);
        eng->pr_fd_client[idx] = -1;
        eng->pr_fd_upstream[idx] = 0;
        pr_free_slot(eng, idx);
        return 0;
    }
    a->owner = owner;
    if (eng->pr_tls_hdl) eng->pr_tls_hdl[idx] = owner;
    a->cfd = cfd;
    a->is_upgrade = is_upgrade;

    epoll_ctl(eng->epfd, EPOLL_CTL_DEL, cfd, NULL);
    eng->pr_state[idx] = PR_ST_ACTIVE | PR_ST_TLS;

    if (!pr_tunnel_thread_try_acquire(eng)) {
        nl_log(NL_LOG_WARN, "proxy: h2c bridge thread limit reached (slot %d)", idx);
        if (eng->pr_tls_hdl && eng->pr_tls_hdl[idx] == owner) eng->pr_tls_hdl[idx] = NULL;
        nl_px_tls_owner_destroy(owner);
        free(a->init);
        free(a);
        send_http_error(cfd, 503, "Service Unavailable");
        close(cfd);
        pr_free_slot(eng, idx);
        return 0;
    }
    pthread_t th;
    if (nl_thread_create(&th, pr_h2_thread_linux, a) != 0) {
        nl_log(NL_LOG_ERROR, "proxy: h2c bridge thread creation failed (slot %d)", idx);
        __atomic_sub_fetch(&eng->pr_tls_threads, 1, __ATOMIC_ACQ_REL);
        if (eng->pr_tls_hdl && eng->pr_tls_hdl[idx] == owner) eng->pr_tls_hdl[idx] = NULL;
        nl_px_tls_owner_destroy(owner);
        free(a->init);
        free(a);
        send_http_error(cfd, 502, "Bad Gateway");
        close(cfd);
        pr_free_slot(eng, idx);
        return 0;
    }
    pthread_detach(th);
    return 1;
}

// 忽略大小写前缀判断已下沉 src/common/nl_proxy_core.c（nl_px_ci_starts），
// 三平台共用同一份实现；此处只保留“槽位数组 ↔ 解析上下文”的映射。

// 旁路解析被转发的上游字节（bytes 方向：上游→客户端），判定响应是否完整可复用。
// 绝不修改 bytes（转发必须字节级原样）。状态映射已统一在 nl_px_upstate。
static void pr_parse_upstream_bytes(nl_web_engine_t* eng, int idx, const char* data, size_t len) {
    if (!eng || !eng->pr_up || !eng->pr_hbuf_out || !eng->pr_hbuf_out[idx]) return;
    (void)nl_px_upstate_feed(&eng->pr_up[idx], eng->pr_hbuf_out[idx], 8192, data, len);
    /* INFO 档访问日志：上游状态行一解析出来就写入 —— 上游 Connection: close
     * 的响应走"EOF 直接关槽"路径（不经过 pr_conn_finish），在完成点读会漏。 */
    if (eng->pr_up[idx].resp_status)
        pr_acc_status(eng, idx,eng->pr_up[idx].resp_status);
}

// 读 route 表，找 path 命中的 route（用于 pr_route_idx 下标定位）
// 在路由表里按 path 查找，返回下标；同时（可选）把命中 route 指针写入 *out_r。
// 一次拿锁同时得到 idx + 指针，避免热路径二次拿锁遍历（P5 锁竞争优化）。
// 第203轮：路径匹配三阶段（path 可能含 query，来自引擎请求行）：
//   ① 字面精确（剥 query、不解码不折叠）—— 保持"精确 > 前缀"；
//   ② DIR 字面前缀（最长优先，边界 = 下一字符 '/' 或结尾）—— 目录端点把
//      端点当根，"/web/../../x" 这类全局越根路径必须先按字面命中 /web
//      端点，再由公共层 clamp 解释，不能被 normalize 折叠成 /x 后错配；
//   ③ 规范化匹配（nl_px_path_match 内部 normalize，精确 > 最长前缀；
//      DIR 路由不参与 —— 其前缀匹配由②带边界负责，避免 /webx 被 /web 吞掉）。
// 命中优先级：精确 > DIR 前缀 > 其它前缀。
static int pr_lookup_route(nl_web_server_t* s, const char* path, nl_web_route_t** out_r) {
    char lit[4096];                               // 字面 path（剥 query/fragment；引擎 path 缓冲 4096）
    size_t ln = 0;
    while (path[ln] && path[ln] != '?' && path[ln] != '#') ln++;
    if (ln >= sizeof(lit)) ln = sizeof(lit) - 1;  // 超长截断 → 与 normalize ENOSPC 同为拒绝
    memcpy(lit, path, ln);
    lit[ln] = '\0';

    int idx = 0;
    int dir_idx = -1, best_idx = -1;
    size_t dir_len = 0, best_len = 0;
    nl_web_route_t* dir_r = NULL;
    nl_web_route_t* best_r = NULL;
    if (out_r) *out_r = NULL;
    pthread_rwlock_rdlock(&s->mutex);

    /* hash 前置（与 legacy 路径 nl_route_hash_lookup_simple 同款）：与遍历①
     * 的字面精确判定（strcmp(r->path, lit)==0）完全等价，O(1) 命中。命中后
     * 仍需链表下标（pr_route_idx 消费点按下标反查），做纯指针计数遍历——
     * 无 strcmp、无模式匹配，较原两遍遍历省去全部字符串比较。hash miss
     * （模式/prefix/DIR 字面不等）回退原两遍遍历。同 path 重复注册时 hash
     * 保留最后注册者（与 add 的替换语义一致）。 */
    nl_web_route_t* hr = nl_route_hash_lookup_simple(s, lit);
    if (hr) {
        int hcur = 0;
        for (nl_web_route_t* it = s->routes; it; it = it->next, hcur++) {
            if (it == hr) {
                if (out_r) *out_r = hr;
                pthread_rwlock_unlock(&s->mutex);
                return hcur;
            }
        }
    }

    for (nl_web_route_t* r = s->routes; r; r = r->next, idx++) {
        if (strcmp(r->path, lit) == 0) {          // ① 字面精确
            if (out_r) *out_r = r;
            pthread_rwlock_unlock(&s->mutex);
            return idx;
        }
        if (r->type == NL_ROUTE_TYPE_DIR) {       // ② DIR 字面前缀
            size_t plen = strlen(r->path);
            if (ln >= plen && memcmp(r->path, lit, plen) == 0 &&
                (lit[plen] == '\0' || lit[plen] == '/') &&
                (dir_idx < 0 || plen > dir_len)) {
                dir_len = plen;
                dir_idx = idx;
                dir_r = r;
            }
        }
    }
    idx = 0;
    for (nl_web_route_t* r = s->routes; r; r = r->next, idx++) {
        if (r->type == NL_ROUTE_TYPE_DIR) continue;       // ③ 排除 DIR（边界由②负责）
        if (nl_px_path_match(r->path, path)) {
            if (out_r) *out_r = r;
            pthread_rwlock_unlock(&s->mutex);
            return idx;
        }
        if (r->is_prefix && nl_px_path_match_prefix(r->path, path)) {
            size_t plen = strlen(r->path);
            if (best_r == NULL || plen > best_len) {   // 最长前缀；同长取链表先出现者
                best_len = plen;
                best_idx = idx;
                best_r = r;
            }
        }
    }
    pthread_rwlock_unlock(&s->mutex);
    if (dir_idx >= 0) {                         // DIR 端点优先于其它前缀
        if (out_r) *out_r = dir_r;
        return dir_idx;
    }
    if (best_r) {
        if (out_r) *out_r = best_r;
        return best_idx;
    }
    return -1;
}

// 事件 data 编码（u64，值语义与端序无关）：低32位 = idx | 方向标志，
// 高32位 = 注册时的 fd。state=0 兜底路径据高32位回收漏摘的僵尸 fd。
static uint64_t pr_ev_pack(int idx, int is_up, int fd) {
    return ((uint64_t)(uint32_t)fd << 32) |
           (((uint32_t)idx & 0x3FFFFFFFu) | (is_up ? 0x40000000u : 0u));
}

// 把 proxy 连接注册进 epoll：客户端 + 上游双 fd，EAGAIN 自动 re-attach。
// 第108轮：返回 epoll_ctl(客户端) 结果（0 成功，-1 失败）——迁移导入路径
// 必须检查（挂失败即 fd 悬挂成僵尸槽），其余调用点沿用旧语义不检查。
static int pr_register(nl_web_engine_t* eng, int idx, int cfd, int ufd) {
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLRDHUP;
    ev.data.u64 = pr_ev_pack(idx, 0, cfd);
    int rc = epoll_ctl(eng->epfd, EPOLL_CTL_ADD, cfd, &ev);
    if (ufd > 0) {
        ev.data.u64 = pr_ev_pack(idx, 1, ufd);  // 低32位 0x40000000 标记"上游侧"
        epoll_ctl(eng->epfd, EPOLL_CTL_ADD, ufd, &ev);
    }
    return rc;
}

/* ============================================================
 * 第104轮阶段二：线程内连接迁移（fd 转移）—— TODO 阶段二步骤1/3/4/5
 *
 * 模型：内核无 established socket 在线迁移 API，用户态做
 *   源: export 空闲槽状态 → EPOLL_CTL_DEL → pr_free_slot（不 close fd）
 *        → 项入目标队列（自旋锁）→ 写目标 wake_pipe
 *   目标: 安定点消费队列 → pr_alloc_slot → import → pr_register(EPOLL_CTL_ADD)
 *
 * 安定点 = 本批 events 全部处理完之后（for 循环结束后、下轮 epoll_wait 前）：
 * 同批可能残留"已被迁走槽位"的迟到事件，P0 兜底对已 DEL 的 fd 返回
 * ENOENT 不 close（fd 仍由目标实例持有），不会误关。
 *
 * 首版边界（步骤5）：只迁空闲 LOCAL（phase==READ_REQ、无 in-flight、无上游、
 * 无 body、非 TLS/WS、无在途访问日志行）；proxy 残留（hbuf_out/up_buf 非空）
 * 与隧道一律不迁。
 * ============================================================ */

/* TLS/H2 隧道槽导出：隧道线程仍持有 fd 与 TLS 会话，这里只把“槽位所有权 +
 * 完成通知目标”交给目标引擎；不中断会话、不 close fd。 */
static int pr_mig_export_tls(nl_web_engine_t* eng, int idx, pr_mig_item_t* it,
                             nl_web_engine_t* dst) {
    if (!eng->pr_tls_hdl || !eng->pr_tls_hdl[idx]) return -1;
    pr_tls_owner_t* o = eng->pr_tls_hdl[idx];
    if (__atomic_load_n(&eng->pr_tls_done[idx], __ATOMIC_ACQUIRE)) return -1;
    /* 迁移途中 idx=-1：隧道线程完成时只置 completed 并唤醒目标，不写源槽。 */
    if (nl_px_tls_owner_redirect(o, eng, dst, &g_pr_tls_ops) != 0) return -1;
    nl_log(NL_LOG_INFO,
           "Web: TLS tunnel slot migrated (engine %d -> %d, slot %d)",
           eng->idx, dst->idx, idx);

    it->is_tls = 1;
    it->tls_owner = o;
    it->cfd = eng->pr_fd_client[idx];
    it->ufd = eng->pr_fd_upstream[idx];
    it->src_slot = idx;
    if (eng->pr_peer_ip) memcpy(it->peer_ip, eng->pr_peer_ip[idx], 48);
    else it->peer_ip[0] = '\0';
    it->state = eng->pr_state[idx];
    it->hdr_len = eng->pr_hdr_len[idx];
    it->remain = eng->pr_remain[idx];
    it->role = eng->pr_role[idx];
    it->phase = eng->pr_phase[idx];
    it->out_len = eng->pr_out_len[idx];
    it->out_off = eng->pr_out_off[idx];
    it->last_active_ms = eng->pr_last_active_ms[idx];
    it->route_idx = eng->pr_route_idx[idx];
    it->route_ptr = eng->pr_route_ptr ? eng->pr_route_ptr[idx] : NULL;
    it->up = eng->pr_up[idx];
    it->hbuf = eng->pr_hbuf[idx];
    eng->pr_hbuf[idx] = NULL;
    it->hbuf_out = eng->pr_hbuf_out[idx];
    eng->pr_hbuf_out[idx] = NULL;
    it->up_buf = eng->pr_up_buf[idx];
    eng->pr_up_buf[idx] = NULL;
    it->up_key = eng->pr_up_key ? eng->pr_up_key[idx] : NULL;
    if (eng->pr_up_key) eng->pr_up_key[idx] = NULL;
    it->outbuf = eng->pr_outbuf[idx];
    eng->pr_outbuf[idx] = NULL;
    it->body_src = eng->pr_body_src[idx];
    eng->pr_body_src[idx] = NULL;
    it->body_remain = eng->pr_body_remain[idx];
    it->body_offset = eng->pr_body_offset[idx];
    it->body_kind = eng->pr_body_kind[idx];
    it->use_chunked = eng->pr_use_chunked[idx];
    it->req_drain = eng->pr_req_drain[idx];
    it->acc = eng->pr_acc ? eng->pr_acc[idx] : NULL;
    if (eng->pr_acc) eng->pr_acc[idx] = NULL;
    it->acc_st = eng->pr_acc_st ? eng->pr_acc_st[idx] : 0;
    /* 句柄已转移；源 free_slot 不得再释放它 */
    eng->pr_tls_hdl[idx] = NULL;
    return 0;
}

/* 源侧：把空闲槽状态搬进交接项（hbuf 所有权转移）。0=成功，-1=不满足条件。 */
static int pr_mig_export(nl_web_engine_t* eng, int idx, pr_mig_item_t* it,
                         nl_web_engine_t* dst) {
    if (!(eng->pr_state[idx] & PR_ST_ACTIVE)) return -1;
    if (eng->pr_state[idx] & PR_ST_TLS)
        return pr_mig_export_tls(eng, idx, it, dst);
    if (eng->pr_phase[idx] != PR_PHASE_READ_REQ) return -1;           /* WS/在途不迁 */
    if (eng->pr_role[idx] != PR_ROLE_LOCAL) return -1;                /* 首版只迁 LOCAL */
    if (eng->pr_out_len[idx] != eng->pr_out_off[idx]) return -1;      /* 有 in-flight 响应 */
    if (eng->pr_fd_upstream[idx] != 0) return -1;                     /* 上游在途/池残留 */
    if (eng->pr_body_kind[idx] != PR_BODY_NONE) return -1;
    if (eng->pr_req_drain[idx] != 0) return -1;
    if (eng->pr_tls_done && eng->pr_tls_done[idx]) return -1;
    if (eng->pr_acc && eng->pr_acc[idx]) return -1;                   /* 有在途请求日志行 */
    if (eng->pr_hbuf_out[idx] || eng->pr_up_buf[idx]) return -1;      /* proxy 缓冲残留 */
    if (!eng->pr_hbuf[idx]) {
        /* 尚未收到任何数据的空闲连接：补分配空缓冲以便随槽迁移，
         * 保持延迟分配前“所有空闲 LOCAL 连接都可迁”的行为。 */
        eng->pr_hbuf[idx] = (char*)malloc(8193);
        if (!eng->pr_hbuf[idx]) return -1;
        eng->pr_hdr_len[idx] = 0;
    }

    it->cfd = eng->pr_fd_client[idx];
    it->src_slot = idx;
    if (eng->pr_peer_ip) memcpy(it->peer_ip, eng->pr_peer_ip[idx], 48);
    else it->peer_ip[0] = '\0';
    it->state = eng->pr_state[idx];
    it->hdr_len = eng->pr_hdr_len[idx];
    it->remain = eng->pr_remain[idx];
    it->role = eng->pr_role[idx];
    it->phase = eng->pr_phase[idx];
    it->out_len = eng->pr_out_len[idx];
    it->out_off = eng->pr_out_off[idx];
    it->last_active_ms = eng->pr_last_active_ms[idx];                 /* 单调钟同源直拷 */
    it->route_idx = eng->pr_route_idx[idx];
    it->route_ptr = eng->pr_route_ptr ? eng->pr_route_ptr[idx] : NULL;
    it->up = eng->pr_up[idx];                                         /* 结构拷贝 */
    /* hbuf 所有权转移：源置 NULL，随后 pr_free_slot 不再 free 它 */
    it->hbuf = eng->pr_hbuf[idx];
    eng->pr_hbuf[idx] = NULL;
    return 0;
}

/* 丢弃一个未能导入目标的迁移项：关闭 fd、释放随项转移的缓冲与 TLS 句柄。 */
static void pr_mig_item_drop(pr_mig_item_t* it) {
    if (!it) return;
    if (it->is_tls) {
        if (it->cfd >= 0) close(it->cfd);
        if (it->ufd > 0) close(it->ufd);
        free(it->hbuf); free(it->hbuf_out); free(it->up_buf);
        free(it->up_key); free(it->outbuf); free(it->acc);
        if (it->tls_owner && nl_px_tls_owner_orphan(it->tls_owner, &g_pr_tls_ops))
            nl_px_tls_owner_destroy(it->tls_owner);
    } else {
        if (it->cfd >= 0) close(it->cfd);
        free(it->hbuf);
    }
    free(it);
}

/* 源侧安全点：按 TODO 步骤4/6 扫描空闲槽、限量导出、入目标队列。 */
static void pr_mig_src_flush(nl_web_engine_t* eng) {
    nl_web_server_t* s = eng->server;
    int dst_idx = __atomic_load_n(&eng->mig_to, __ATOMIC_ACQUIRE);
    if (dst_idx < 0 || dst_idx >= s->engine_count || dst_idx == eng->idx) return;
    nl_web_engine_t* dst = &s->engines[dst_idx];
    if (__atomic_load_n(&dst->scale_state, __ATOMIC_ACQUIRE) != 1) return;
    int dst_cap = __atomic_load_n(&dst->cap, __ATOMIC_ACQUIRE);
    if (dst_cap <= 0) return;      /* 目标引擎尚未完成 init：保留 mig_to 稍后重试 */
    if (!dst->mig_ring_inited) return;  /* 目标迁移环未初始化：保留 mig_to 稍后重试 */
    if (!__atomic_compare_exchange_n(&eng->mig_to, &dst_idx, -1, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    int dst_free = dst_cap - __atomic_load_n(&dst->count, __ATOMIC_RELAXED);
    if (dst_free <= 0) return;

    /* 收集空闲候选（完整判定在 export 内，这里只做粗筛减少 malloc） */
    int* cand = (int*)malloc(sizeof(int) * (size_t)(eng->cap > 0 ? eng->cap : 1));
    if (!cand) {
        nl_log_localized(NL_LOG_ERROR, NL_LOGMSG_MIG_CAND_ALLOC,
                         "Web: migration failed: candidate item allocation failed (engine %d, reason ENOMEM)",
                         eng->idx);
        return;
    }
    int nc = 0;
    for (int si = 0; si < eng->cap; si++) {
        if (!(eng->pr_state[si] & PR_ST_ACTIVE)) continue;
        if (eng->pr_state[si] & PR_ST_TLS) {
            /* TLS/H2 隧道槽：隧道线程独占 fd，迁移只需转移槽位与完成通知句柄 */
            if (eng->pr_tls_hdl && eng->pr_tls_hdl[si]) cand[nc++] = si;
            continue;
        }
        if (eng->pr_phase[si] != PR_PHASE_READ_REQ) continue;
        if (eng->pr_role[si] != PR_ROLE_LOCAL) continue;
        cand[nc++] = si;
    }
    /* 每轮迁移量 min(空闲数, 两实例 count 差 / 2)——步骤6，初值压测校准 */
    int ca = __atomic_load_n(&eng->count, __ATOMIC_RELAXED);
    int cb = __atomic_load_n(&dst->count, __ATOMIC_RELAXED);
    int diff = (ca - cb) / 2;
    int m = nc < diff ? nc : diff;
    if (m > dst_free) m = dst_free;   /* 目标剩余槽位上限，降低导入失败概率 */
    if (m <= 0) { free(cand); return; }

    /* 第108轮：两遍执行——先全部导出（账目定稿），再入队（元数据就绪）。
     * 原单遍实现在入队时写时点账目，失败发生在首项之后会丢；且回填式修复
     * 有竞态（目标线程安全点自检可先于回填读到半成品），故改为定稿后入队，
     * 链表可见即数据完整（wake_pipe 之外，自检路径同样安全）。 */
    pr_mig_item_t** arr = (pr_mig_item_t**)malloc(sizeof(*arr) * (size_t)m);
    if (!arr) {
        free(cand);
        nl_log_localized(NL_LOG_ERROR, NL_LOGMSG_MIG_CAND_ALLOC,
                         "Web: migration failed: candidate item allocation failed (engine %d, reason ENOMEM)",
                         eng->idx);
        return;
    }
    int64_t t0 = pr_pool_now_ms();
    nl_log_localized(NL_LOG_INFO, NL_LOGMSG_MIGRATE_START,
                     "Web: migration started (slot %d -> slot %d, pending %d)",
                     eng->idx, dst_idx, m);
    int skipped = 0, src_failed = 0, n_ok = 0;
    for (int i = 0; i < m; i++) {
        pr_mig_item_t* it = (pr_mig_item_t*)calloc(1, sizeof(pr_mig_item_t));
        if (!it) {
            /* 红线 A-2：内部失败必须 ERROR（含引擎标识与原因码），计入 failed */
            nl_log_localized(NL_LOG_ERROR, NL_LOGMSG_MIG_CAND_ALLOC,
                             "Web: migration failed: candidate item allocation failed (engine %d, reason ENOMEM)",
                             eng->idx);
            src_failed++;
            continue;
        }
        if (pr_mig_export(eng, cand[i], it, dst) != 0) { free(it); skipped++; continue; }
        /* 摘 epoll（fd 不 close）→ 归还源槽（free_slot 不碰 fd，hbuf 已转移） */
        epoll_ctl(eng->epfd, EPOLL_CTL_DEL, it->cfd, NULL);
        pr_free_slot(eng, cand[i]);
        arr[n_ok++] = it;
    }
    pr_mig_item_t* head = NULL;
    pr_mig_item_t** tail_pp = &head;
    for (int i = 0; i < n_ok; i++) {   /* 第二遍：元数据定稿后链成批次 */
        pr_mig_item_t* it = arr[i];
        it->src_eng = eng->idx;
        it->next = NULL;
        *tail_pp = it;
        tail_pp = &it->next;
    }
    pr_mig_batch_t* batch = (pr_mig_batch_t*)calloc(1, sizeof(*batch));
    int queued = 0;
    if (batch) {
        batch->head = head;
        batch->pending = m;
        batch->skipped = skipped;
        batch->src_failed = src_failed;
        batch->t0_ms = t0;
        queued = (nl_ring_push(&dst->mig_ring, batch) == NL_RING_OK);
    }
    free(arr);
    free(cand);
    if (n_ok == 0) {
        /* 全部被拒：本批账目在此闭合（moved=0），目标侧无项可打 */
        nl_log_localized(NL_LOG_INFO, NL_LOGMSG_MIGRATE_DONE,
                         "Web: migration done (moved %d, skipped %d, failed %d, %lldms)",
                         0, skipped, src_failed, (long long)(pr_pool_now_ms() - t0));
        return;
    }
    if (!queued) {
        /* 环满/批次分配失败：本批无法入目标（源侧已摘槽/摘 epoll），
         * 按导入失败处理：关闭 fd、释放随项资源，账目 moved=0。 */
        nl_log_localized(NL_LOG_ERROR, NL_LOGMSG_MIGRATE_FAIL,
                         "Web: migration failed: target queue unavailable (engine %d -> %d, %d item(s) dropped)",
                         eng->idx, dst_idx, n_ok);
        pr_mig_item_t* mi = head;
        while (mi) {
            pr_mig_item_t* nx = mi->next;
            pr_mig_item_drop(mi);
            mi = nx;
        }
        free(batch);
        nl_log_localized(NL_LOG_INFO, NL_LOGMSG_MIGRATE_DONE,
                         "Web: migration done (moved %d, skipped %d, failed %d, %lldms)",
                         0, skipped, n_ok + src_failed, (long long)(pr_pool_now_ms() - t0));
        return;
    }
    int dst_wp = __atomic_load_n(&dst->wake_pipe[1], __ATOMIC_ACQUIRE);
    if (dst_wp > 0) {              /* 唤醒目标引擎（安全点消费）；-1/0=目标线程
                                     * 尚未建 pipe，靠其安全点自检迁移环兜底 */
        char b = 1;
        ssize_t wn = write(dst_wp, &b, 1);
        (void)wn;                   /* 失败则目标下轮自检环兜底 */
    }
}

/* 目标侧安全点：消费交接项、分配槽、导入状态、挂 epoll；打 done/ERROR 日志。 */
static void pr_mig_dst_drain(nl_web_engine_t* eng) {
    if (!eng->mig_ring_inited) return;
    void* p = NULL;
    while (nl_ring_pop(&eng->mig_ring, &p) == NL_RING_OK) {
    pr_mig_batch_t* batch = (pr_mig_batch_t*)p;
    if (!batch) continue;
    pr_mig_item_t* it = batch->head;
    int pending = batch->pending, skipped = batch->skipped;
    int src_failed = batch->src_failed;
    int64_t t0 = batch->t0_ms;
    int moved = 0, failed = 0;
    while (it) {
        pr_mig_item_t* nx = it->next;
        int idx = pr_alloc_slot(eng);
        if (idx < 0) {
            /* 目标槽位满：ERROR 不许静默（红线 A-2），fd 关闭不泄漏；
             * 第108轮：日志必含源/目标标识与 fd（验收按原因码归类断言） */
            nl_log_localized(NL_LOG_ERROR, NL_LOGMSG_MIGRATE_FAIL,
                             "Web: migration failed: target slot unavailable (engine %d -> %d, fd %d closed)",
                             it->src_eng, eng->idx, it->cfd);
            if (it->is_tls) {
                /* TLS 项：隧道线程仍持有 fd 与 TLS 会话，不能只 close 客户端 fd；
                 * 交还源引擎回收（句柄已在导出时指向目标，这里改回源会引发竞态）。
                 * 安全做法：关闭双方 fd 让隧道线程自行收尾，句柄待线程结束后释放。 */
                if (it->cfd >= 0) close(it->cfd);
                if (it->ufd > 0) close(it->ufd);
                if (it->hbuf) free(it->hbuf);
                if (it->hbuf_out) free(it->hbuf_out);
                if (it->up_buf) free(it->up_buf);
                if (it->up_key) free(it->up_key);
                if (it->outbuf) free(it->outbuf);
                if (it->acc) free(it->acc);
                /* 关闭双方 fd 后，隧道线程会自行退出；这里同步接管计数与句柄，
                 * 避免 owner 泄漏（已完成则立即释放，未完成则交还其生命周期）。 */
                if (nl_px_tls_owner_orphan(it->tls_owner, &g_pr_tls_ops))
                    nl_px_tls_owner_destroy(it->tls_owner);
            } else {
                close(it->cfd);
                free(it->hbuf);
            }
            free(it);
            failed++;
            it = nx;
            continue;
        }
        if (it->is_tls) {
            /* TLS/H2 隧道槽导入：fd 与 TLS 会话仍由隧道线程持有，
             * 这里接管槽位状态、缓冲与完成通知句柄，不登记 epoll。 */
            eng->pr_fd_client[idx] = it->cfd;
            eng->pr_fd_upstream[idx] = it->ufd;
            if (eng->pr_peer_ip) memcpy(eng->pr_peer_ip[idx], it->peer_ip, 48);
            eng->pr_state[idx] = it->state;
            eng->pr_hbuf[idx] = it->hbuf;
            eng->pr_hdr_len[idx] = it->hdr_len;
            eng->pr_remain[idx] = it->remain;
            eng->pr_role[idx] = it->role;
            eng->pr_phase[idx] = it->phase;
            eng->pr_out_len[idx] = it->out_len;
            eng->pr_out_off[idx] = it->out_off;
            if (eng->pr_outbuf[idx]) { free(eng->pr_outbuf[idx]); eng->pr_outbuf[idx] = NULL; }
            eng->pr_outbuf[idx] = it->outbuf;
            eng->pr_body_src[idx] = it->body_src;
            eng->pr_body_remain[idx] = it->body_remain;
            eng->pr_body_kind[idx] = it->body_kind;
            eng->pr_body_offset[idx] = it->body_offset;
            eng->pr_use_chunked[idx] = it->use_chunked;
            eng->pr_req_drain[idx] = it->req_drain;
            eng->pr_last_active_ms[idx] = it->last_active_ms;
            eng->pr_up[idx] = it->up;
            if (eng->pr_up_key) { free(eng->pr_up_key[idx]); eng->pr_up_key[idx] = it->up_key; }
            eng->pr_hbuf_out[idx] = it->hbuf_out;
            eng->pr_up_buf[idx] = it->up_buf;
            eng->pr_route_idx[idx] = it->route_idx;
            if (eng->pr_route_ptr) eng->pr_route_ptr[idx] = it->route_ptr;
            if (eng->pr_acc) { free(eng->pr_acc[idx]); eng->pr_acc[idx] = it->acc; }
            if (eng->pr_acc_st) eng->pr_acc_st[idx] = it->acc_st;
            if (eng->pr_tls_done) eng->pr_tls_done[idx] = 0;
            if (eng->pr_tls_hdl) eng->pr_tls_hdl[idx] = it->tls_owner;

            int completed = it->tls_owner
                ? nl_px_tls_owner_rebind(it->tls_owner, eng, idx) : 0;
            if (completed) {
                /* 隧道线程已结束：fd 已关闭，直接回收槽位（不挂 epoll） */
                nl_log(NL_LOG_DEBUG,
                       "Web: TLS tunnel slot imported (engine %d, slot %d, already completed)",
                       eng->idx, idx);
                __atomic_store_n(&eng->pr_tls_done[idx], 1, __ATOMIC_RELEASE);
                eng->pr_state[idx] &= (uint8_t)~PR_ST_ACTIVE;
                eng->pr_fd_client[idx] = -1;
                eng->pr_fd_upstream[idx] = 0;
                pr_free_slot(eng, idx);
            }
            free(it);
            moved++;
            it = nx;
            continue;
        }
        eng->pr_fd_client[idx] = it->cfd;
        if (eng->pr_peer_ip) memcpy(eng->pr_peer_ip[idx], it->peer_ip, 48);
        eng->pr_state[idx] = it->state;
        eng->pr_hbuf[idx] = it->hbuf;                    /* 所有权接管 */
        eng->pr_hdr_len[idx] = it->hdr_len;
        if (eng->pr_hbuf[idx] && it->hdr_len >= 0 && it->hdr_len < 8192)
            eng->pr_hbuf[idx][it->hdr_len] = '\0';
        eng->pr_remain[idx] = it->remain;
        eng->pr_role[idx] = it->role;
        eng->pr_phase[idx] = it->phase;
        /* 空闲连接上一响应已发完：outbuf 内容无意义，归零（源侧 free_slot 已释放源内存） */
        if (eng->pr_outbuf[idx]) { free(eng->pr_outbuf[idx]); eng->pr_outbuf[idx] = NULL; }
        eng->pr_out_len[idx] = 0;
        eng->pr_out_off[idx] = 0;
        eng->pr_body_src[idx] = NULL;
        eng->pr_body_remain[idx] = 0;
        eng->pr_body_kind[idx] = PR_BODY_NONE;
        eng->pr_body_offset[idx] = 0;
        eng->pr_use_chunked[idx] = 0;
        eng->pr_last_active_ms[idx] = it->last_active_ms;
        eng->pr_up[idx] = it->up;
        eng->pr_up_key[idx] = NULL;
        eng->pr_fd_upstream[idx] = 0;
        eng->pr_route_idx[idx] = it->route_idx;
        if (eng->pr_route_ptr) eng->pr_route_ptr[idx] = it->route_ptr;
        eng->pr_req_drain[idx] = 0;
        if (eng->pr_acc) { eng->pr_acc[idx] = NULL; if (eng->pr_acc_st) eng->pr_acc_st[idx] = 0; }
        if (eng->pr_hbuf_out) eng->pr_hbuf_out[idx] = NULL;
        if (eng->pr_up_buf) eng->pr_up_buf[idx] = NULL;
        if (eng->pr_tls_done) eng->pr_tls_done[idx] = 0;
        if (pr_register(eng, idx, it->cfd, 0) != 0) {   /* EPOLL_CTL_ADD（目标 idx 打包） */
            /* 挂 epoll 失败 = 槽 ACTIVE 但无事件的僵尸连接（红线 A-2/公共要求3）：
             * ERROR 带标识 + fd 关闭不泄漏，账目计入 failed。hbuf 已挂槽，
             * 由 pr_free_slot 统一释放（此处再 free 会 double-free）。 */
            nl_log_localized(NL_LOG_ERROR, NL_LOGMSG_MIG_IMPORT_EPOLL,
                             "Web: migration failed: import epoll add failed (engine %d -> %d, fd %d: %s, closed)",
                             it->src_eng, eng->idx, it->cfd, strerror(errno));
            close(it->cfd);
            pr_free_slot(eng, idx);
            failed++;
            free(it);
            it = nx;
            continue;
        }
        moved++;
        free(it);
        it = nx;
    }
    nl_log_localized(NL_LOG_INFO, NL_LOGMSG_MIGRATE_DONE,
                     "Web: migration done (moved %d, skipped %d, failed %d, %lldms)",
                     moved, skipped, failed + src_failed,
                     (long long)(pr_pool_now_ms() - t0));
    (void)pending;   /* 账目：pending == moved + skipped + failed（验收断言，done 三字段直读） */
    free(batch);
    }
}

// ---- P2: 全异步本地输出辅助函数 ----

// 构造本地响应到 outbuf（header + body 头），设置 pr_phase / pr_body_kind 等。
// 返回 1=成功（outbuf 已构造，需进入发送流程），0=失败（已直接写错误响应）。
// redirect 路由：直接构造 302 到 outbuf；
// content 路由：header + 全部 body 塞进 outbuf（P2 阶段内存整块）；
// file 路由：header 塞进 outbuf，body 走 fread 分块（PR_BODY_FILE）。
// ---------------- 第95轮：宿主响应回调（端点/设置的头/数据/来自哪里） ----------------

/* 第101轮去重：宿主响应回调链（过滤/推送/类型名）实现已下沉共享层
 * nl_filesrv.c（三平台逐字节重复），此处仅组装回调上下文（平台 struct
 * 字段经 nl_filesrv_notify_ctx_t 传入）。 */
static const char* pr_local_type_name(int t) {
    return nl_filesrv_local_type_name(t);
}

/* 推送宿主响应回调（所有响应统一入口）。headers=原始头块；body 可 NULL
 * （流式，data_len 传总长度）。指针仅回调期间有效。 */
static void pr_notify_host_response(nl_web_server_t* s, const char* endpoint,
                                    const char* headers, size_t headers_len,
                                    const char* body, size_t body_len,
                                    const char* origin, const char* route_info) {
    if (!s) return;
    nl_filesrv_notify_ctx_t n = { s->host_resp_cb, s->host_resp_user,
                                  s->hdr_filter, s->hdr_filter_n };
    nl_filesrv_notify_push(&n, endpoint, headers, headers_len, body, body_len,
                           origin, route_info);
}

int nl_web_set_host_response_cb(nl_web_server_t* s, nl_host_response_cb cb, void* user) {
    if (!s) return -1;
    s->host_resp_cb = cb;
    s->host_resp_user = user;
    return 0;
}

int nl_web_set_response_header_filter(nl_web_server_t* s, const char* const* names, int count) {
    if (!s) return -1;
    for (int i = 0; i < s->hdr_filter_n; i++) { free(s->hdr_filter[i]); s->hdr_filter[i] = NULL; }
    s->hdr_filter_n = 0;
    if (!names || count <= 0) return 0;
    if (count > 32) count = 32;
    for (int i = 0; i < count; i++) {
        if (!names[i]) continue;
        char tmp[128];
        size_t n = strlen(names[i]);
        if (n >= sizeof(tmp)) n = sizeof(tmp) - 1;
        for (size_t k = 0; k < n; k++) tmp[k] = (char)tolower((unsigned char)names[i][k]);
        tmp[n] = 0;
        s->hdr_filter[s->hdr_filter_n] = strdup(tmp);
        if (s->hdr_filter[s->hdr_filter_n]) s->hdr_filter_n++;
    }
    return 0;
}

/* 第100轮：legacy 本地路由（CONTENT/FILE/REDIRECT）宿主响应回调 + 发送统一
 * 助手。CHANGELOG 87dfcab 声称 legacy 经 plan_build"一处覆盖全部本地路由
 * 类型"，实际仅 DIR 分支进 plan_build——CONTENT 走静态分支、FILE 走缓存
 * 分支、REDIRECT 直接拼头，三者原先都不触发回调。此处补齐：头先构造
 * （回调按白名单过滤 headers 需要头在手），发送复用同一头经
 * nl_filesrv_send_head_body 单次 writev 发出，零额外系统调用。
 * body 可 NULL（REDIRECT 无 body）；FILE 内存可得故传 buf（契约：
 * 流式 sendfile 场景才置 NULL）。 */
/* 第101轮去重：实现下沉共享层 nl_filesrv_local_respond，此处仅组装上下文 */
static void legacy_send_with_cb(nl_web_server_t* server, int client,
                                const char* path, const char* content_type,
                                const char* body, size_t body_len,
                                int req_ka, int local_type) {
    nl_filesrv_notify_ctx_t n = { server->host_resp_cb, server->host_resp_user,
                                  server->hdr_filter, server->hdr_filter_n };
    nl_filesrv_local_respond((intptr_t)client, &n, path, content_type,
                             body, body_len, req_ka, local_type);
}

static int pr_queue_local_error(nl_web_engine_t* eng, int idx, char* out,
                                int out_cap, int status, const char* head,
                                size_t len) {
    if (!out || !head || len == 0 || len >= (size_t)out_cap) return 0;
    memcpy(out, head, len);
    eng->pr_out_len[idx] = (int)len;
    eng->pr_out_off[idx] = 0;
    eng->pr_role[idx] = PR_ROLE_LOCAL;
    eng->pr_phase[idx] = PR_PHASE_SERVE_OUT;
    eng->pr_use_chunked[idx] = 0;
    eng->pr_body_remain[idx] = 0;
    eng->pr_body_kind[idx] = PR_BODY_NONE;
    eng->pr_state[idx] &= (uint8_t)~PR_ST_KA;   /* 错误响应固定 close */
    if (eng->pr_req_drain) eng->pr_req_drain[idx] = 0;
    pr_acc_status(eng, idx, status);
    return 1;
}

static int pr_build_local_response(nl_web_engine_t* eng, int idx,
                                   const nl_web_route_t* r,
                                   const char* method, const char* path,
                                   char* out, int out_cap) {
    (void)r;   /* 路由信息由公共层按 path 重新查表，避免两处状态不一致 */
    // RFC 7231: HEAD 与 GET 返回相同头（含 Content-Length），但不带 body。
    int is_head = (method && strcmp(method, "HEAD") == 0);
    /* 第204轮：keep-alive 由状态机在解析阶段判定（PR_ST_KA 位），传入 plan_build
     * 让 200/3xx 响应头的 Connection 与实际复用行为一致（修复空壳响应）。 */
    int ka = (eng->pr_state[idx] & PR_ST_KA) != 0;

    // 查路由 + 状态码 + 响应头统一由公共层生成（与 H2 进程内分发同源）。
    nl_px_local_plan plan;
    if (nl_px_local_plan_build(eng->server, &g_pr_local_ops_linux, path, is_head, ka, &plan) != 1 ||
        plan.head_len == 0 || plan.head_len >= (size_t)out_cap) {
        const char* e404 = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        return pr_queue_local_error(eng, idx, out, out_cap, 404, e404, strlen(e404));
    }

    /* >=400 错误响应：plan_build 契约固定 Connection: close，也走异步输出，
     * 避免非阻塞 socket 在背压下单次 send 截断/丢失；发完由收口关闭连接。 */
    if (plan.status >= 400) {
        return pr_queue_local_error(eng, idx, out, out_cap, plan.status,
                                    plan.head, plan.head_len);
    }

    /* 第98轮：FILE 接内容缓存 —— stat（mtime+size 复合键，热 reload 判定保留）
     * 后命中即用内存 buf：头+body 拼进 outbuf 一次 send 发完，每请求省
     * open/fstat/close/sendfile 与 EPOLLOUT 挂摘共约 6 个系统调用。
     * 未命中读盘安装（每文件仅一次）；body 与头 CL 不等（文件并发变更）或
     * 大于 out_cap 的文件回退 sendfile 零拷贝。HEAD 不带 body，不 open。 */
    int ffd = -1;
    int merged = 0;   /* 1=头+body 已拼进 outbuf，无需 open/流式 */
    if (plan.type == NL_PX_LOCAL_FILE) {
        uint64_t key = 0;
        long long fsz = 0;
        nl_file_cache_t* fc = NULL;
        if (nl_file_cache_stat(plan.file_path, &key, &fsz)) {
            pthread_rwlock_rdlock(&eng->server->mutex);
            nl_web_route_t* fr = nl_route_hash_lookup_simple(eng->server, path);
            if (fr && fr->type == NL_ROUTE_TYPE_FILE && fr->fcache &&
                nl_file_cache_hit(fr->fcache, key))
                fc = fr->fcache;
            pthread_rwlock_unlock(&eng->server->mutex);
            if (!fc && !is_head && plan.file_size > 0 && fsz > 0 && fsz <= 10 * 1024 * 1024) {
                /* 未命中：锁外读盘，回锁安装（route 期间可能被移除：重查命中才挂） */
                size_t rlen = 0;
                char* rbuf = nl_filesrv_read(plan.file_path, &rlen);
                if (rbuf) {
                    nl_file_cache_t* neu = NULL;
                    pthread_rwlock_wrlock(&eng->server->mutex);
                    nl_web_route_t* fr2 = nl_route_hash_lookup_simple(eng->server, path);
                    if (fr2 && fr2->type == NL_ROUTE_TYPE_FILE)
                        neu = nl_file_cache_install(&fr2->fcache, rbuf, rlen, key, fsz);
                    pthread_rwlock_unlock(&eng->server->mutex);
                    if (neu) fc = neu;   /* rc=1 归本函数，下文 release */
                    else free(rbuf);     /* 路由移除/分配失败：回退 sendfile */
                }
                /* 读盘失败（文件已删）：fc 仍 NULL，回退 open 自然报 404 */
            }
        }
        if (fc && !is_head && plan.file_size > 0 &&
            fc->len == (size_t)plan.file_size &&
            (size_t)plan.head_len + fc->len <= (size_t)out_cap) {
            memcpy(out, plan.head, plan.head_len);
            memcpy(out + plan.head_len, fc->buf, fc->len);
            eng->pr_out_len[idx] = (int)((size_t)plan.head_len + fc->len);
            merged = 1;
            nl_file_cache_release(fc);
        } else if (fc) {
            nl_file_cache_release(fc);   /* CL 不一致/放不下：回退 sendfile，不持引用 */
        }
        if (!merged && !is_head) {
            ffd = open(plan.file_path, O_RDONLY);
            if (ffd < 0) {
                const char* e404 = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                return pr_queue_local_error(eng, idx, out, out_cap, 404,
                                            e404, strlen(e404));
            }
        }
    }

    // 头拷进输出缓冲（调用方传入的 out 就是 pr_outbuf[idx]，只拷一次；
    // merged 路径已在上方连 body 一并拷入，跳过）
    if (!merged) {
        memcpy(out, plan.head, plan.head_len);
        eng->pr_out_len[idx]      = (int)plan.head_len;
    }
    eng->pr_out_off[idx]      = 0;
    eng->pr_role[idx]         = PR_ROLE_LOCAL;
    eng->pr_phase[idx]        = PR_PHASE_SERVE_OUT;
    eng->pr_use_chunked[idx]  = 0;   // 公共层统一给出 Content-Length

    if (plan.type == NL_PX_LOCAL_FILE) {
        if (ffd >= 0) {
            eng->pr_body_src[idx]    = (void*)(intptr_t)ffd;   /* P10: 存 fd */
            eng->pr_body_remain[idx] = plan.file_size;
            eng->pr_body_kind[idx]   = PR_BODY_SENDFILE;
            eng->pr_body_offset[idx] = 0;                      /* sendfile 起始偏移 */
        } else {
            /* HEAD（不带 body）或缓存已拼 outbuf：无流式源 */
            eng->pr_body_src[idx]    = NULL;
            eng->pr_body_remain[idx] = 0;
            eng->pr_body_kind[idx]   = PR_BODY_NONE;
        }
    } else if (plan.type == NL_PX_LOCAL_CONTENT && plan.body && plan.body_len > 0 &&
               !is_head &&
               (size_t)plan.head_len + plan.body_len <= (size_t)out_cap) {
        /* 第190轮：小 body 直接拼进 outbuf —— 头+body 一次 send 发完，
         * 省掉一次 epoll 往返 + 一次 send 系统调用（短连接小响应是最高频路径）。
         * 放不下（head+body > out_cap）才退回原分块流式发送。 */
        memcpy(out + plan.head_len, plan.body, plan.body_len);
        eng->pr_out_len[idx]     = (int)((size_t)plan.head_len + plan.body_len);
        eng->pr_body_src[idx]    = NULL;
        eng->pr_body_remain[idx] = 0;
        eng->pr_body_kind[idx]   = PR_BODY_NONE;
    } else {
        // CONTENT：body 借用路由表内容；REDIRECT：无 body。
        eng->pr_body_src[idx]    = (void*)plan.body;
        eng->pr_body_remain[idx] = is_head ? 0 : (int64_t)plan.body_len;
        eng->pr_body_kind[idx]   = plan.body_len ? PR_BODY_MEM : PR_BODY_NONE;
    }
    /* 第95轮：宿主响应回调——local 响应完成（FILE 流式 data=NULL，data_len=总大小） */
    {
        char rinfo[640];
        snprintf(rinfo, sizeof(rinfo), "%s %s", path, pr_local_type_name(plan.type));
        const char* bptr = NULL;
        size_t blen = 0;
        if (plan.type == NL_PX_LOCAL_CONTENT && plan.body && plan.body_len > 0) {
            bptr = plan.body;
            blen = (size_t)plan.body_len;
        } else if (plan.type == NL_PX_LOCAL_FILE) {
            blen = (size_t)plan.file_size;
        }
        pr_notify_host_response(eng->server, path, plan.head, plan.head_len,
                                bptr, blen, "local", rinfo);
    }
    pr_acc_status(eng, idx,plan.status);   /* INFO 档访问日志结果码（200/3xx） */
    return 1;
}

// 全异步发送 outbuf（head/body 已构造在 pr_outbuf[idx]）。
// 若 EAGAIN 则注册 EPOLLOUT，由事件循环补发。
// 返回值：1=已全部发出（可进入 FILE 续读，或经 pr_conn_finish 按状态机复用/关闭），0=仍有剩余等 EPOLLOUT，-1=错误需关闭。
static int pr_flush_local_out(nl_web_engine_t* eng, int idx) {
    int cfd = eng->pr_fd_client[idx];
    int* out_len = eng->pr_out_len;
    int* out_off = eng->pr_out_off;
    char* buf = eng->pr_outbuf[idx];
    while (out_off[idx] < out_len[idx]) {
        ssize_t w = send(cfd, buf + out_off[idx], (size_t)(out_len[idx] - out_off[idx]), MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                // 注册 EPOLLOUT，等下次事件补发
                struct epoll_event ouv;
                memset(&ouv, 0, sizeof(ouv));
                ouv.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
                ouv.data.u64 = pr_ev_pack(idx, 0, cfd);
                epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &ouv);
                eng->pr_state[idx] |= PR_ST_EPOUT;   /* 第211轮：keep 据此按需摘除 */
                return 0;
            }
            return -1;
        }
        if (w == 0) return -1;
        out_off[idx] += (int)w;
    }
    return 1;  // 全部发出
}

/* ============================================================
 * 第204轮：连接状态机统一收尾（缺陷1/2/3 修复核心）
 * 响应完成 / 错误路径一律经此收口：不存在"头声称 close 却悬空不关"
 * 或"复用却不清理状态导致下一请求 400"的分叉路径。
 * ============================================================ */

/* 上游连接释放：framing 判定可复用则归池，否则摘除并关闭（与空闲扫描同语义） */
static void pr_conn_release_up(nl_web_engine_t* eng, int idx) {
    int ufd = eng->pr_fd_upstream[idx];
    if (ufd <= 0) return;
    int poolable = (eng->pr_up && eng->pr_up[idx].up_parse == PR_UP_DONE &&
                    eng->pr_up_key && eng->pr_up_key[idx] &&
                    eng->pr_up_key[idx][0] && eng->up_pool);
    if (poolable) {
        /* 归池前必须摘 epoll：池化期间对端关闭产生的 EPOLLRDHUP 是水平触发
         * 永久就绪，state=0 的事件被事件循环跳过后会形成忙等死循环（事件循环
         * 每微秒返回同一事件、CPU 空转、accept 饿死）。取出复用时再 ADD。 */
        epoll_ctl(eng->epfd, EPOLL_CTL_DEL, ufd, NULL);
        nl_px_pool_put(eng->up_pool, eng->pr_up_key[idx], ufd);
    } else {
        close(ufd);   /* close 自动摘除 epoll（原先 DEL 为冗余 syscall） */
    }
    eng->pr_fd_upstream[idx] = 0;
}

/* 关闭连接并归还槽位（客户端与上游一并释放，无 fd 泄漏） */
static void pr_conn_close(nl_web_engine_t* eng, int idx) {
    int cfd = eng->pr_fd_client[idx];
    pr_conn_release_up(eng, idx);
    /* 第211轮：close 会自动把 fd 从 epoll 集摘除（内核 eventpoll_release），
     * 此前的 epoll_ctl(DEL) 是冗余 syscall；单线程引擎内 close 后 fd 才可能
     * 被下一次 accept 复用，无竞态。 */
    if (cfd >= 0) close(cfd);
    pr_free_slot(eng, idx);
}

/* keep-alive 复用：释放本请求响应资源、清 per-请求状态、摘 EPOLLOUT，
 * 保留槽位与连接。hbuf 中的管道化残留（pr_hdr_len）刻意保留 —— 调用方
 * 据此立即调 pr_parse_dispatch 处理下一请求，无需等待新事件。 */
static void pr_conn_keep(nl_web_engine_t* eng, int idx) {
    int cfd = eng->pr_fd_client[idx];
    /* 第211轮：先取 EPOLLOUT 挂载标志 —— 下方状态重置会清掉该位。
     * 小响应从不挂 EPOLLOUT，此前无条件 MOD 是每 keep-alive 请求 1 次
     * 冗余 epoll_ctl（水平触发下不摘也不会忙等，因为根本没挂上）。 */
    int epout = (eng->pr_state[idx] & PR_ST_EPOUT) != 0;
    /* 流式响应资源（与 pr_free_slot 相同语义，但槽位不归还） */
    if (eng->pr_body_src[idx]) {
        if (eng->pr_body_kind[idx] == PR_BODY_FILE)
            fclose((FILE*)eng->pr_body_src[idx]);
        else if (eng->pr_body_kind[idx] == PR_BODY_SENDFILE)
            close((int)(intptr_t)eng->pr_body_src[idx]);
        eng->pr_body_src[idx] = NULL;
    }
    pr_conn_release_up(eng, idx);   /* 上游归池/关闭，避免残留 fd 被下次分发误用 */
    /* 清 per-请求状态；保留 hbuf（管道化残留）/ outbuf / up_buf 等可复用缓冲 */
    eng->pr_state[idx]       = PR_ST_ACTIVE | (eng->pr_state[idx] & PR_ST_SEEN);
    /* 清 DIR_W / KA / UP_EOF / EPOUT，保留 SEEN（连接级标记，keep-alive
     * 复用不丢——否则复用后关闭会误报"空连接"） */
    eng->pr_role[idx]        = PR_ROLE_LOCAL;
    eng->pr_phase[idx]       = PR_PHASE_READ_REQ;
    eng->pr_route_idx[idx]   = -1;
    if (eng->pr_route_ptr) eng->pr_route_ptr[idx] = NULL;
    eng->pr_out_len[idx]     = 0;
    eng->pr_out_off[idx]     = 0;
    eng->pr_remain[idx]      = 0;
    eng->pr_body_remain[idx] = 0;
    eng->pr_body_offset[idx] = 0;
    eng->pr_body_kind[idx]   = PR_BODY_NONE;
    eng->pr_use_chunked[idx] = 0;
    if (eng->pr_req_drain) eng->pr_req_drain[idx] = 0;
    if (eng->pr_up) nl_px_upstate_reset(&eng->pr_up[idx]);
    eng->pr_last_active_ms[idx] = pr_pool_now_ms();
    /* 摘掉 EPOLLOUT（写方向已无未尽事项，不摘会被水平触发可写打成忙等），只留可读 */
    if (cfd >= 0 && epout) {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN | EPOLLRDHUP;
        ev.data.u64 = pr_ev_pack(idx, 0, cfd);
        epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &ev);
    }
}

/* 响应完成统一出口：先按需消费未读请求 body（带未读数据 close 会触发 RST
 * 冲掉客户端已收响应，故 ka=0 也先收完再关），再按 keep-alive 决定去向。
 * 返回 1=连接已复用且 hbuf 有残留需立即处理；0=已关闭或进入 DRAIN。 */
static int pr_conn_finish(nl_web_engine_t* eng, int idx) {
    /* INFO 档访问日志：统一在此输出一次 —— keep 复用前输出，close 路径随后的
     * pr_free_slot 因登记已清除不会重复输出。proxy 结果码在上游状态行解析处
     * 已写入（见 pr_parse_upstream_bytes）。 */
    pr_acc_flush(eng, idx);
    if (eng->pr_req_drain && eng->pr_req_drain[idx] > 0) {
        eng->pr_phase[idx] = PR_PHASE_DRAIN_REQ;
        if (eng->pr_fd_client[idx] >= 0) {
            struct epoll_event ev;
            memset(&ev, 0, sizeof(ev));
            ev.events = EPOLLIN | EPOLLRDHUP;   /* 摘 EPOLLOUT 防可写事件风暴 */
            ev.data.u64 = pr_ev_pack(idx, 0, eng->pr_fd_client[idx]);
            epoll_ctl(eng->epfd, EPOLL_CTL_MOD, eng->pr_fd_client[idx], &ev);
            eng->pr_state[idx] &= (uint8_t)~PR_ST_EPOUT;   /* 第211轮 */
        }
        return 0;
    }
    if (eng->pr_state[idx] & PR_ST_KA) {
        pr_conn_keep(eng, idx);
        return 1;
    }
    pr_conn_close(eng, idx);
    return 0;
}

/* 错误响应异步输出后优雅关闭：写缓冲背压时不截断、不阻塞事件线程。
 * 无论排队成功与否均接管连接收口，调用方直接 return 0。 */
static void pr_error_close_async(nl_web_engine_t* eng, int idx, int status,
                                 const char* msg) {
    int cfd = eng->pr_fd_client[idx];
    if (!eng->pr_outbuf[idx]) eng->pr_outbuf[idx] = (char*)malloc(8192);
    int len = eng->pr_outbuf[idx]
        ? nl_filesrv_format_error(status, msg, eng->pr_outbuf[idx], 8192) : 0;
    if (len <= 0) {
        send_http_error(cfd, status, msg);
        if (eng->pr_fd_upstream[idx] > 0) {
            close(eng->pr_fd_upstream[idx]);
            eng->pr_fd_upstream[idx] = 0;
        }
        nl_filesrv_close_graceful(cfd);
        pr_free_slot(eng, idx);
        return;
    }
    char peer[64];
    nl_log(NL_LOG_WARN, "HTTP %d %s <- %s", status, msg ? msg : "?",
           nl_filesrv_peer_str(cfd, peer, sizeof(peer)));
    if (eng->pr_fd_upstream[idx] > 0) {
        close(eng->pr_fd_upstream[idx]);
        eng->pr_fd_upstream[idx] = 0;
    }
    eng->pr_out_len[idx] = len;
    eng->pr_out_off[idx] = 0;
    eng->pr_role[idx] = PR_ROLE_LOCAL;
    eng->pr_phase[idx] = PR_PHASE_ERROR_OUT;
    eng->pr_use_chunked[idx] = 0;
    eng->pr_body_remain[idx] = 0;
    eng->pr_body_kind[idx] = PR_BODY_NONE;
    eng->pr_state[idx] &= (uint8_t)~PR_ST_KA;
    if (eng->pr_req_drain) eng->pr_req_drain[idx] = 0;
    pr_acc_status(eng, idx, status);
    int fr = pr_flush_local_out(eng, idx);
    if (fr < 0) { pr_conn_close(eng, idx); return; }
    if (fr > 0) {
        nl_filesrv_close_graceful(cfd);
        pr_free_slot(eng, idx);
        return;
    }
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLOUT;   /* 错误响应等待期只关注写，防 EPOLLIN 水平触发忙循环 */
    ev.data.u64 = pr_ev_pack(idx, 0, cfd);
    if (epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &ev) < 0)
        (void)epoll_ctl(eng->epfd, EPOLL_CTL_ADD, cfd, &ev);
}

// P3 统一流式 body 推进：按 pr_body_kind 拉取下一块到 outbuf，再 pr_flush_local_out。
// 在 PR_PHASE_SERVE_FILE 阶段由事件循环调用（outbuf 排空后自动推进）。
// P4: chunked 模式（pr_use_chunked[idx]）下，每块前加 "%x\r\n" 前缀，body 排空后发 "0\r\n\r\n"。
// BODY_MEM：pr_body_src 指向 r->content（引擎持有），每次推进指针 + 剩余量。
//   header 发完后 outbuf 直接复用（不 realloc 循环），body 块拷入同一缓冲。
// BODY_FILE：pr_body_src 指向 FILE*，fread 64KB 块到独立 body 块缓冲（header 已发完）。
static int pr_body_next_chunk(nl_web_engine_t* eng, int idx) {
    int cfd = eng->pr_fd_client[idx];
    int64_t remain = eng->pr_body_remain[idx];
    int use_chunked = eng->pr_use_chunked ? eng->pr_use_chunked[idx] : 0;

    if (remain <= 0) {
        // body 排空
        if (use_chunked) {
            // P4: 发终止 chunk "0\r\n\r\n"
            // 第190轮：修复 UAF —— 旧代码 realloc(buf,8) 后又 free(buf)：
            // realloc 原地返回时 pr_outbuf[idx] 悬垂（后续 use-after-free），
            // 搬移返回时则是 double-free。outbuf 基础容量 8192 足够，直接原地写。
            const char* tail = "0\r\n\r\n";
            char* buf = eng->pr_outbuf[idx];
            if (!buf) return -1;
            memcpy(buf, tail, 5);
            eng->pr_out_len[idx] = 5;
            eng->pr_out_off[idx] = 0;
        }
        // 进入完成态，下次 flush 后关闭
        eng->pr_phase[idx] = PR_PHASE_SERVE_OUT;
        return 1;
    }
    int chunk = 65536;
    if (remain < chunk) chunk = (int)remain;

    if (eng->pr_body_kind[idx] == PR_BODY_MEM) {
        // 指针推进：把下一块拷进现有 outbuf
        // src 直接从 pr_body_src 取（每轮已推进过），不用 pr_out_off 偏移
        char* buf = eng->pr_outbuf[idx];
        // P4: chunked 模式下块前需加 "%x\r\n" 前缀，outbuf 需多留前缀空间
        int prefix_len = use_chunked ? 16 : 0;   // "100000\r\n" 最多 8 字节，留 16
        // header 块（8KB）发完后 outbuf 容量不足，需扩到 64KB + prefix_len
        // 只扩一次，后续轮次 outbuf 已是 64KB 直接复用
        if ((size_t)eng->pr_out_len[idx] < ((size_t)chunk + (size_t)prefix_len) &&
            eng->pr_out_off[idx] >= eng->pr_out_len[idx]) {
            // outbuf 已排空（header 发完或上一 body 块发完），扩到 64KB + prefix
            char* nb = (char*)realloc(eng->pr_outbuf[idx], (size_t)65536 + (size_t)prefix_len + 1);
            if (!nb) {
                const char* e500 = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                send(cfd, e500, strlen(e500), MSG_NOSIGNAL);
                return -1;
            }
            eng->pr_outbuf[idx] = nb;
            buf = nb;
        }
        int off = 0;
        if (use_chunked) {
            // P4: 写 chunked 前缀 "%x\r\n"
            off = snprintf(buf, 16, "%x\r\n", (unsigned)chunk);
            if (off <= 0) off = 4;
        }
        const char* src = (const char*)eng->pr_body_src[idx];
        memcpy(buf + off, src, (size_t)chunk);
        eng->pr_out_len[idx] = off + chunk;
        eng->pr_out_off[idx] = 0;   // 同步置 0，防 flush EAGAIN 时重复发
        eng->pr_body_src[idx] = (char*)eng->pr_body_src[idx] + chunk;
        eng->pr_body_remain[idx] -= chunk;
        eng->pr_phase[idx] = PR_PHASE_SERVE_OUT;
        return 1;
    }

    // P10: BODY_SENDFILE —— sendfile() 零拷贝（Linux 专用）。
    // 内核直接把页缓存数据送进 socket，不经过用户态缓冲（省去 fread + memcpy + send 三步）。
    // 文件路由固定 Content-Length（非 chunked），无需 chunk 前缀。
    // pr_body_src 存 fd（intptr_t 转换），pr_body_offset 记录文件偏移（sendfile 自动推进）。
    if (eng->pr_body_kind[idx] == PR_BODY_SENDFILE) {
        int ffd = (int)(intptr_t)eng->pr_body_src[idx];
        // 一次事件内循环发送直到 EAGAIN 或发完，减少 epoll 事件往返开销
        while (eng->pr_body_remain[idx] > 0) {
            size_t want = (size_t)eng->pr_body_remain[idx];
            if (want > 1048576u) want = 1048576u;   // 单次上限 1MB，防长时间占用事件循环
            ssize_t ns = sendfile(cfd, ffd, (off_t*)&eng->pr_body_offset[idx], want);
            if (ns < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    // socket 写满：注册 EPOLLOUT，等下次可写事件续传
                    struct epoll_event ouv;
                    memset(&ouv, 0, sizeof(ouv));
                    ouv.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
                    ouv.data.u64 = pr_ev_pack(idx, 0, cfd);
                    epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &ouv);
                    eng->pr_state[idx] |= PR_ST_EPOUT;   /* 第211轮：keep 据此按需摘除 */
                    return 0;   // 有剩余，等 EPOLLOUT
                }
                return -1;      // 硬错误，调用方关闭
            }
            if (ns == 0) return -1;  // 文件被截断等异常（remain>0 但 sendfile 得 0）
            eng->pr_body_remain[idx] -= ns;
        }
        // 全部发出：进入排空态（flush 返回 1 → remain==0 → 关闭，fd 由 pr_free_slot 关闭）
        eng->pr_phase[idx] = PR_PHASE_SERVE_OUT;
        return 1;
    }

    // BODY_FILE：fread 块到复用式 body 缓冲（outbuf 容量够则直接复用，不够 realloc 扩）
    // 避免 P2 旧版"每块 malloc/free 新 64KB 块"的高频抖动；header 发完后 outbuf 只装 body 块。
    FILE* fp = (FILE*)eng->pr_body_src[idx];
    int prefix_len = use_chunked ? 16 : 0;
    char* buf = eng->pr_outbuf[idx];
    // outbuf 排空（header 发完或上一块发完）且容量不足 chunk+prefix → realloc 扩到 64KB+prefix
    if ((size_t)eng->pr_out_len[idx] < ((size_t)chunk + (size_t)prefix_len) &&
        eng->pr_out_off[idx] >= eng->pr_out_len[idx]) {
        char* nb = (char*)realloc(buf, (size_t)65536 + (size_t)prefix_len + 1);
        if (!nb) {
            const char* e500 = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send(cfd, e500, strlen(e500), MSG_NOSIGNAL);
            return -1;
        }
        eng->pr_outbuf[idx] = nb;
        buf = nb;
    }
    int off = 0;
    if (use_chunked) {
        off = snprintf(buf, 16, "%x\r\n", (unsigned)chunk);
        if (off <= 0) off = 4;
    }
    size_t rd = fread(buf + off, 1, (size_t)chunk, fp);
    eng->pr_out_len[idx] = off + (int)rd;
    eng->pr_out_off[idx] = 0;
    eng->pr_body_remain[idx] -= (int64_t)rd;
    eng->pr_phase[idx] = PR_PHASE_SERVE_OUT;
    return 1;
}

// 非阻塞泵：先补发上次未发完的余量（pr_remain），再读新数据转发。
// 返回：1=可继续（EAGAIN/读满），0=对端 EOF，-1=错误。
// 泵送状态机（含半包余量前移、旁路喂解析器）统一在 src/common/nl_px_io.c。
static int pr_io_recv(intptr_t fd, char* buf, int cap) {
    ssize_t n = recv((int)fd, buf, (size_t)cap, 0);
    if (n > 0) return (int)n;
    if (n == 0) return 0;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return NL_PX_IO_WANT;
    return NL_PX_IO_ERR;
}
static int pr_io_send(intptr_t fd, const char* buf, int len) {
    ssize_t w = send((int)fd, buf, (size_t)len, MSG_NOSIGNAL);
    if (w > 0) return (int)w;
    if (w == 0) return 0;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return NL_PX_IO_WANT;
    return NL_PX_IO_ERR;
}
static const nl_px_io_ops g_pr_io_ops = { pr_io_recv, pr_io_send };

typedef struct {
    nl_web_engine_t* eng;
    int idx;
    int parse_up;
} pr_pump_cb_t;

static void pr_pump_on_bytes(void* ud, const char* data, size_t len) {
    pr_pump_cb_t* c = (pr_pump_cb_t*)ud;
    if (c->eng->pr_last_active_ms) c->eng->pr_last_active_ms[c->idx] = pr_pool_now_ms();
    if (c->parse_up) pr_parse_upstream_bytes(c->eng, c->idx, data, len);
}

static int pr_pump_once(nl_web_engine_t* eng, int idx, int from, int to, char* buf, size_t cap, int parse_up) {
    pr_pump_cb_t cb;
    cb.eng = eng;
    cb.idx = idx;
    cb.parse_up = parse_up;
    return nl_px_pump(&g_pr_io_ops, from, to, buf, cap, &eng->pr_remain[idx],
                      pr_pump_on_bytes, &cb);
}

// 把已收请求首行 + 剩余头构造为上游请求，写入 out，返回字节数（-1=失败）。
// 调用方负责拿到字节数后用 send 发出；TCP 协议原样转发 raw_hdrs 字节。
static int pr_build_upstream_http(nl_web_engine_t* eng, int idx,
                                  const char* method, const char* path,
                                  const char* proto,
                                  const char* raw_hdrs, size_t raw_hdrs_len,
                                  char* out, size_t out_cap) {
    nl_web_server_t* s = eng->server;
    // 持锁解析路由并复制上游地址：解锁后不再解引用共享路由对象（避免并发删路由的悬垂读）
    nl_web_route_t* r = NULL;
    pthread_rwlock_rdlock(&s->mutex);
    int rd = eng->pr_route_idx[idx];
    int cur = 0;
    for (nl_web_route_t* it = s->routes; it; it = it->next, cur++) {
        if (cur == rd) { r = it; break; }
    }
    if (rd < 0 || !r) { pthread_rwlock_unlock(&s->mutex); return -1; }
    int is_tcp = (r->protocol == NL_PROXY_TCP);
    char upstream[512];
    snprintf(upstream, sizeof(upstream), "%s", r->upstream);
    /* 第195轮：目录转发改写所需字段一并复制（解锁后不再解引用共享路由） */
    int is_prefix = r->is_prefix;
    char match_path[256], up_uri[256];
    snprintf(match_path, sizeof(match_path), "%s", r->path);
    snprintf(up_uri, sizeof(up_uri), "%s", r->up_uri);
    pthread_rwlock_unlock(&s->mutex);

    if (is_tcp) return nl_px_passthrough(out, out_cap, raw_hdrs, raw_hdrs_len);

    // 真实客户端 IP（第98轮：accept4 已格式化存槽 pr_peer_ip，免每请求 getpeername）
    char peer_ip[48];
    peer_ip[0] = '\0';
    if (eng->pr_peer_ip && eng->pr_peer_ip[idx][0])
        snprintf(peer_ip, sizeof(peer_ip), "%s", eng->pr_peer_ip[idx]);
    /* 第195轮：目录转发路径改写（nginx proxy_pass URI 拼接语义）；
     * up_uri 为空时 nl_px_dir_rewrite 原样拷贝，热路径开销仅为一次 strlen。 */
    char rpath[4096];
    const char* fwd_path = path;
    if (up_uri[0]) {
        if (nl_px_dir_rewrite(match_path, is_prefix, up_uri, path,
                              rpath, sizeof(rpath)) > 0)
            fwd_path = rpath;
    }
    // 请求行改写 / Host / XFF / 客户端头透传 / 空行终止符：公共层实现
    return nl_px_build_request(out, out_cap, method, fwd_path, proto, upstream,
                               raw_hdrs, raw_hdrs_len, peer_ip[0] ? peer_ip : NULL);
}

// 事件驱动主循环：在 web_server_thread 中运行（不建 worker 池，单线程泵 N 条连接）
// P6: ring_cap_override > 0 时按指定容量初始化（多实例时 total_conns/N），否则按 ncpu*64

/* 把 listen fd 上已排队的连接全部 accept 进 ring（EPOLLET/排空语义共用体）。
 * 事件分支与缩容退役前的最终排空都走这里：退役时必须先把 backlog 收完，
 * 否则关闭 listen fd 会把队列里未 accept 的连接直接 RST 掉。 */
static void pr_engine_accept_all(nl_web_engine_t* eng, int listen_fd) {
    for (;;) {
        /* 第190轮：ring 满背压 —— 不 accept、不 close，把 listen 从 epoll 摘除，
         * 连接留在内核 backlog 排队（SOMAXCONN），等 pr_free_slot 归还槽位时再挂回。
         * 旧实现 accept 后直接 close，客户端收到无响应 RST（压测 13.8% 错误全因此）。 */
        if (__atomic_load_n(&eng->count, __ATOMIC_RELAXED) >= eng->cap || eng->free_top < 0) {
            if (!eng->ring_full) {
                eng->ring_full = 1;
                __atomic_add_fetch(&eng->overload, 1, __ATOMIC_RELAXED);
                /* 7g：背压触发可观测（节流首次，恢复由 pr_free_slot 无需记；
                 * WARN 级——容量不足是部署期信号，重试风暴会刷屏） */
                nl_log(NL_LOG_WARN,
                       "Linux: engine %d ring full (cap=%d, overload=%d) — listen paused, connections stay in kernel backlog",
                       eng->idx, eng->cap,
                       (int)__atomic_load_n(&eng->overload, __ATOMIC_RELAXED));
                epoll_ctl(eng->epfd, EPOLL_CTL_DEL, listen_fd, NULL);
            }
            return;
        }
        /* 第211轮：accept4 一次拿到非阻塞 fd（省 accept+2×fcntl 共 3 次
         * 系统调用），并补关 Nagle —— legacy 路径第205轮已关，engine 此前
         * 漏设，小响应包与未发完的请求 ACK 粘连会引入约 40ms 延迟。 */
        /* 第98轮：accept4 顺带返回客户端地址（不增加调用数），格式化存槽 ——
         * proxy 构造 XFF 直接读槽位，免每请求 getpeername。 */
        struct sockaddr_storage pss;
        socklen_t psl = sizeof(pss);
        int cfd = accept4(listen_fd, (struct sockaddr*)&pss, &psl, SOCK_NONBLOCK);
        if (cfd < 0) {
            int ae = errno;
            /* 7g：EAGAIN 是常态（水平触发排空）；其余（EMFILE/ENOMEM 等）
             * 置之不理会让 accept 永久静默失败（fd 耗尽即死）——必须可见。 */
            if (ae != EAGAIN && ae != EWOULDBLOCK && ae != EINTR)
                nl_log(NL_LOG_ERROR,
                       "Linux: engine %d accept4 failed: %s (errno=%d) — accept stalled for this pass",
                       eng->idx, strerror(ae), ae);
            break;
        }
        __atomic_add_fetch(&eng->accept_total, 1, __ATOMIC_RELAXED);  /* scaler 跨线程读，原子 */
        set_tcp_nodelay(cfd, 1);
        set_send_timeout(cfd, NL_SEND_TIMEOUT_MS);   /* 第108轮：切阻塞发送路径护栏 */
        int idx = pr_alloc_slot(eng);
        if (idx < 0) {
            /* 理论不可达（上方已按 count/free_top 拦截）；兜底：记扩容信号并关闭 */
            __atomic_add_fetch(&eng->overload, 1, __ATOMIC_RELAXED);
            /* 7g：不可达路径也可见（防御性诊断，出现即状态机 bug） */
            nl_log(NL_LOG_WARN,
                   "Linux: engine %d accept overflow after backpressure gate (fd closed) — unreachable, report if seen",
                   eng->idx);
            close(cfd);
            continue;
        }
        eng->pr_fd_client[idx] = cfd;
        if (eng->pr_peer_ip) {
            eng->pr_peer_ip[idx][0] = '\0';
            (void)nl_px_sockaddr_ip((struct sockaddr*)&pss, eng->pr_peer_ip[idx], 48);
        }
        eng->pr_state[idx] = PR_ST_ACTIVE;
        /* 8KB 首包缓冲延迟到首次 EPOLLIN 收到数据时分配：空闲连接、
         * slowloris 只建连不发数据的连接不再白占 8KB/连接。 */
        eng->pr_hbuf[idx]     = NULL;
        // 第190轮：hbuf_out（上游请求构造/响应 framing 草稿）与 up_key（连接池 key）
        // 只有 proxy 路由用得上，延迟到分发时分配 —— 本地路由每连接省 8768 字节 + 2 次 malloc/free
        eng->pr_hdr_len[idx]  = 0;
        eng->pr_remain[idx]   = 0;
        // 第205轮内存优化：outbuf 不再在 accept 时预分配，延迟到首次构造
        // 本地响应时按需分配（proxy 连接全程用不到 outbuf，见 pr_parse_dispatch）
        eng->pr_out_len[idx]  = 0;
        eng->pr_out_off[idx]  = 0;
        eng->pr_role[idx]     = PR_ROLE_LOCAL;
        eng->pr_phase[idx]    = PR_PHASE_READ_REQ;
        eng->pr_body_src[idx] = NULL;
        eng->pr_body_remain[idx] = 0;
        eng->pr_body_kind[idx] = PR_BODY_NONE;
        eng->pr_use_chunked[idx] = 0;
        // P7: 空闲超时（slowloris 防护）
        eng->pr_last_active_ms[idx] = pr_pool_now_ms();
        // 重置上游响应 framing 状态
        nl_px_upstate_reset(&eng->pr_up[idx]);
        // hbuf / hbuf_out / up_key / up_buf / outbuf 均按需分配
        // （hbuf 在首次 EPOLLIN 读取前分配；见收请求逻辑）
        pr_register(eng, idx, cfd, 0);
    }
}

/* ============================================================
 * 第206轮：WebSocket 进引擎（HTTP 与 WS 同端口）—— Linux epoll 版
 *
 * 升级：路由类型 NL_ROUTE_TYPE_WS + 合法升级头（公共层
 * nl_px_ws_upgrade_check）→ 101 → PR_PHASE_WS。
 * 帧阶段：该槽脱离 HTTP 状态机 —— 不走 pr_conn_finish / DRAIN / KA
 * 复用收口；EOF、写错误、协议违规直接关，关前经 pr_ws_notify_close
 * 调 on_close（pr_free_slot 统一兜底，CLOSE 帧路径提前通知一次）。
 *
 * 入帧累积：复用每连接 hbuf（accept 时 malloc(8193)）+ pr_hdr_len 记
 * 已收字节。容量不变量：hbuf 实际容量恒 >= 8193 —— 帧总长 >8193 时
 * 按需 realloc(total+1)（上限 NL_WS_ACC_MAX=1MB），realloc 返回值即
 * 权威容量，无需新增 per-slot 容量数组；每消费一个完整帧就把余量
 * memmove 到缓冲头，半帧恒在偏移 0，recv 空间按 8192-hlen（帧头未齐）
 * 或 total-hlen（payload 续收）计算，均在容量内。
 *
 * 出帧：pr_up_buf(64KB 固定容量) + pr_remain 复用为出帧排队缓冲
 * （WS 阶段无 proxy 活动，两字段空闲）。send 先直发，EAGAIN 余量入队
 * 并挂 EPOLLOUT，事件循环补发（与 proxy remain 补发同构）。
 * ============================================================ */

/* 回调 conn 句柄：栈上小结构，仅回调期间有效（API 文档约定） */
struct pr_ws_conn {
    nl_web_engine_t* eng;
    int idx;
};

/* WS 关闭通知（幂等）：先摘 PR_PHASE_WS 标记再回调，防 free_slot 二次通知，
 * 也让回调内的 nl_web_ws_send 按契约被拒（连接正在关闭）。 */
static void pr_ws_notify_close(nl_web_engine_t* eng, int idx) {
    if (!eng->pr_phase || eng->pr_phase[idx] != PR_PHASE_WS) return;
    eng->pr_phase[idx] = PR_PHASE_READ_REQ;
    nl_web_route_t* r = eng->pr_route_ptr ? eng->pr_route_ptr[idx] : NULL;
    if (r && r->ws_on_close) {
        struct pr_ws_conn c;
        c.eng = eng;
        c.idx = idx;
        r->ws_on_close(&c, r->ws_user_data);
    }
}

/* 出帧（服务端帧，不掩码）。慢客户端：余量入 pr_up_buf + pr_remain，
 * 由事件循环 EPOLLOUT 补发。返回 0=已发出或已入队，-1=失败。 */
static int pr_ws_send_impl(nl_web_engine_t* eng, int idx,
                           const void* data, size_t len, int opcode) {
    if (!eng || idx < 0 || idx >= eng->cap) return -1;
    if (!eng->pr_phase || eng->pr_phase[idx] != PR_PHASE_WS) return -1;
    if (!data && len > 0) return -1;
    /* 出帧缓冲固定 64KB（帧头最多 10 字节）。另 nl_ws_build_frame 的
     * >=65536 payload 分支拷贝有缺陷（公共层只读不改），上限一并规避。 */
    if (len + 10 > (size_t)PR_PROXY_BUF_SZ) return -1;
    char sbuf[256];
    char* fb = sbuf;
    size_t flen = 0;
    if (len + 10 > sizeof(sbuf)) {
        fb = (char*)malloc(len + 10);
        if (!fb) return -1;
    }
    nl_ws_build_frame((const char*)data, len, (nl_ws_opcode_t)opcode, fb, &flen);
    int rc = 0;
    int cfd = eng->pr_fd_client[idx];
    if (eng->pr_remain[idx] == 0) {
        /* 无排队帧：先直发（省一次缓冲拷贝）；EAGAIN 部分发则余量入队 */
        size_t off = 0;
        while (off < flen) {
            ssize_t w = send(cfd, fb + off, flen - off, MSG_NOSIGNAL);
            if (w < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                rc = -1;
                break;
            }
            if (w == 0) { rc = -1; break; }
            off += (size_t)w;
        }
        if (rc != 0) goto done;
        if (off == flen) goto done;              /* 全部发出，无需排队 */
        memmove(fb, fb + off, flen - off);
        flen -= off;
    }
    /* 入队追加（remain>0 时排在既有帧之后，保持帧序）；容量 64KB 固定 */
    if (!eng->pr_up_buf[idx]) eng->pr_up_buf[idx] = (char*)malloc(PR_PROXY_BUF_SZ);
    if (!eng->pr_up_buf[idx]) { rc = -1; goto done; }
    if ((size_t)eng->pr_remain[idx] + flen > (size_t)PR_PROXY_BUF_SZ) { rc = -1; goto done; }
    memcpy(eng->pr_up_buf[idx] + eng->pr_remain[idx], fb, flen);
    eng->pr_remain[idx] += (int)flen;
    {   /* 挂 EPOLLOUT 补发（对已注册槽是幂等 MOD） */
        struct epoll_event ouv;
        memset(&ouv, 0, sizeof(ouv));
        ouv.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
        ouv.data.u64 = pr_ev_pack(idx, 0, cfd);
        epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &ouv);
        eng->pr_state[idx] |= PR_ST_EPOUT;   /* 第211轮：keep 据此按需摘除 */
    }
done:
    if (fb != sbuf) free(fb);
    return rc;
}

/* nl_web_ws_send 公共 API（回调内推送一帧） */
int nl_web_ws_send(void* conn, const void* data, size_t len, int opcode) {
    struct pr_ws_conn* c = (struct pr_ws_conn*)conn;
    if (!c) return -1;
    return pr_ws_send_impl(c->eng, c->idx, data, len, opcode);
}

/* WS 帧阶段收包/派发（事件循环读分支与升级残留处理共用）。
 * 返回 0 = 连接仍存活；-1 = 连接已关闭（on_close 已调、槽位已回收）。
 * 水平触发 epoll：数据不足 recv 到 EAGAIN 即返回等下次事件。 */
static int pr_ws_on_read(nl_web_engine_t* eng, int idx) {
    int cfd = eng->pr_fd_client[idx];
    char* hbuf = eng->pr_hbuf[idx];
    if (!hbuf || cfd < 0) return -1;
    for (;;) {
        size_t hlen = (size_t)eng->pr_hdr_len[idx];
        size_t total = 0, hdrn = 0, plen = 0;
        int op = 0;
        int fr = nl_px_ws_frame_header(hbuf, hlen, &total, &hdrn, &plen, &op);
        if (fr == -1) {
            /* 帧头未收齐：此时 hlen < 10，按 8KB 安全下限续收（容量恒 >=8193） */
            ssize_t n = recv(cfd, hbuf + hlen, 8192 - hlen, 0);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
                pr_conn_close(eng, idx);
                return -1;
            }
            if (n == 0) { pr_conn_close(eng, idx); return -1; }
            eng->pr_hdr_len[idx] += (int)n;
            eng->pr_last_active_ms[idx] = pr_pool_now_ms();
            continue;
        }
        if (fr == -2) { pr_conn_close(eng, idx); return -1; }   /* 协议违规/超限 */
        /* 头齐：容量按需扩容（见块注释不变量）；半帧恒在偏移 0 */
        if (total + 1 > 8193) {
            char* nb = (char*)realloc(hbuf, total + 1);
            if (!nb) { pr_conn_close(eng, idx); return -1; }
            eng->pr_hbuf[idx] = nb;
            hbuf = nb;
        }
        if (hlen < total) {
            ssize_t n = recv(cfd, hbuf + hlen, total - hlen, 0);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
                pr_conn_close(eng, idx);
                return -1;
            }
            if (n == 0) { pr_conn_close(eng, idx); return -1; }
            eng->pr_hdr_len[idx] += (int)n;
            eng->pr_last_active_ms[idx] = pr_pool_now_ms();
            continue;
        }
        /* 完整帧：掩码原地还原（nl_ws_parse_frame 就地解码安全 —— 写位 i
         * 恒低于读位 hdrn+4+i，hdrn+4 >= 6）→ 派发 → 消费该帧 */
        size_t pay = 0;
        nl_ws_opcode_t pop = NL_WS_TEXT;
        if (nl_ws_parse_frame(hbuf, hlen, hbuf, plen + 1, &pay, &pop) != 0) {
            pr_conn_close(eng, idx);
            return -1;
        }
        nl_web_route_t* r = eng->pr_route_ptr ? eng->pr_route_ptr[idx] : NULL;
        if (!r || r->type != NL_ROUTE_TYPE_WS) { pr_conn_close(eng, idx); return -1; }
        if (pop == NL_WS_CLOSE) {
            /* CLOSE 帧：关前调 on_close（幂等标记在此摘除），随后关连接 */
            pr_ws_notify_close(eng, idx);
            pr_conn_close(eng, idx);
            return -1;
        }
        if (pop == NL_WS_PING) {
            /* 服务端行为：先自动回 PONG（载荷原样），再派发给回调 */
            (void)pr_ws_send_impl(eng, idx, hbuf, pay, (int)NL_WS_PONG);
        }
        {
            struct pr_ws_conn c;
            c.eng = eng;
            c.idx = idx;
            if (r->ws_on_message)
                r->ws_on_message(&c, hbuf, pay, (int)pop, r->ws_user_data);
        }
        /* 消费该帧：余量前移（回调只经 send_fn，不碰 hbuf） */
        size_t rest = hlen - total;
        if (rest > 0) memmove(hbuf, hbuf + total, rest);
        eng->pr_hdr_len[idx] = (int)rest;
        if (eng->pr_phase[idx] != PR_PHASE_WS) return -1;   /* 防御：回调后槽位已非 WS */
    }
}

/* 101 全部发出后切换到 WS 帧阶段并处理升级请求同包携带的残留帧。 */
static void pr_ws_begin(nl_web_engine_t* eng, int idx) {
    int cfd = eng->pr_fd_client[idx];
    eng->pr_phase[idx] = PR_PHASE_WS;
    eng->pr_role[idx]  = PR_ROLE_LOCAL;
    eng->pr_state[idx] = PR_ST_ACTIVE;
    eng->pr_remain[idx] = 0;
    eng->pr_out_len[idx] = 0;
    eng->pr_out_off[idx] = 0;
    if (eng->pr_req_drain) eng->pr_req_drain[idx] = 0;
    if (eng->pr_body_src[idx]) {
        if (eng->pr_body_kind[idx] == PR_BODY_FILE)
            fclose((FILE*)eng->pr_body_src[idx]);
        else if (eng->pr_body_kind[idx] == PR_BODY_SENDFILE)
            close((int)(intptr_t)eng->pr_body_src[idx]);
        eng->pr_body_src[idx] = NULL;
    }
    if (eng->pr_body_remain) eng->pr_body_remain[idx] = 0;
    if (eng->pr_body_kind) eng->pr_body_kind[idx] = PR_BODY_NONE;
    if (eng->pr_use_chunked) eng->pr_use_chunked[idx] = 0;
    g_pr_pre_route = NULL;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLRDHUP;
    ev.data.u64 = pr_ev_pack(idx, 0, cfd);
    (void)epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &ev);
    (void)pr_ws_on_read(eng, idx);
}

/* 裸 TCP 包装头续发一次；1=发完，0=EAGAIN，-1=错误。 */
static int pr_tcp_reply_try(nl_web_engine_t* eng, int idx) {
    int cfd = eng->pr_fd_client[idx];
    char* b = eng->pr_outbuf[idx];
    while (eng->pr_out_off[idx] < eng->pr_out_len[idx]) {
        ssize_t w = send(cfd, b + eng->pr_out_off[idx],
                         (size_t)(eng->pr_out_len[idx] - eng->pr_out_off[idx]),
                         MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            return -1;
        }
        if (w == 0) return -1;
        eng->pr_out_off[idx] += (int)w;
    }
    return 1;
}

static void pr_tcp_hdr_done(nl_web_engine_t* eng, int idx) {
    int cfd = eng->pr_fd_client[idx];
    int ufd = eng->pr_fd_upstream[idx];
    eng->pr_state[idx] |= PR_ST_TCP_HDR;
    eng->pr_state[idx] &= (uint8_t)~PR_ST_EPOUT;
    eng->pr_phase[idx] = PR_PHASE_PROXY_CONN;
    eng->pr_out_len[idx] = 0;
    eng->pr_out_off[idx] = 0;
    struct epoll_event ce;
    memset(&ce, 0, sizeof(ce));
    ce.events = EPOLLIN | EPOLLRDHUP;
    ce.data.u64 = pr_ev_pack(idx, 0, cfd);
    (void)epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &ce);
    if (ufd > 0) {
        struct epoll_event ue;
        memset(&ue, 0, sizeof(ue));
        ue.events = EPOLLIN | EPOLLRDHUP;
        ue.data.u64 = pr_ev_pack(idx, 1, ufd);
        (void)epoll_ctl(eng->epfd, EPOLL_CTL_MOD, ufd, &ue);
    }
}

static void pr_ws_wait_write_only(nl_web_engine_t* eng, int idx) {
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLOUT;
    ev.data.u64 = pr_ev_pack(idx, 0, eng->pr_fd_client[idx]);
    (void)epoll_ctl(eng->epfd, EPOLL_CTL_MOD, eng->pr_fd_client[idx], &ev);
}

/* 第206轮/10c：WS 升级判定与 101 异步切换。
 * 返回 1 = 已接管（101 已发或已在 EPOLLOUT 续发，或发送失败已关连接），调用方必须 return；
 * 返回 0 = 非合法升级请求，继续按普通 HTTP 路由处理（回 404，与现状一致）。 */
static int pr_ws_try_upgrade(nl_web_engine_t* eng, int idx, char* hbuf,
                             char* hdr_end, char* line_end) {
    const char* hdrs = line_end + 1;
    size_t hdrs_len = (size_t)(hdr_end + 4 - hdrs);
    if (!nl_px_ws_upgrade_check(hdrs, hdrs_len)) return 0;

    /* 构造 101（公共层：校验 Upgrade/Key 并算 Sec-WebSocket-Accept） */
    char resp[NL_WS_101_RESP_MAX];
    size_t rlen = 0;
    if (nl_ws_build_101_response(hbuf, resp, sizeof(resp), &rlen) != 0) return 0;

    /* 101 走与本地响应相同的非阻塞输出状态机：首轮立即 flush，EAGAIN 挂
     * EPOLLOUT 续发；不再临时切阻塞发送（慢客户端不卡引擎线程）。 */
    if (!eng->pr_outbuf[idx]) eng->pr_outbuf[idx] = (char*)malloc(8192);
    if (!eng->pr_outbuf[idx]) { pr_conn_close(eng, idx); return 1; }
    memcpy(eng->pr_outbuf[idx], resp, rlen);
    eng->pr_out_len[idx] = (int)rlen;
    eng->pr_out_off[idx] = 0;
    eng->pr_phase[idx]   = PR_PHASE_WS_UPGRADE;
    eng->pr_role[idx]    = PR_ROLE_LOCAL;
    eng->pr_state[idx]   = PR_ST_ACTIVE;      /* 清 KA / DIR_W / UP_EOF */
    eng->pr_remain[idx]  = 0;
    if (eng->pr_req_drain) eng->pr_req_drain[idx] = 0;
    if (eng->pr_use_chunked) eng->pr_use_chunked[idx] = 0;
    if (eng->pr_body_remain) eng->pr_body_remain[idx] = 0;
    if (eng->pr_body_kind) eng->pr_body_kind[idx] = PR_BODY_NONE;
    g_pr_pre_route = NULL;

    /* 头后残留（与握手同包到达的帧前缀）移到缓冲头，立即按帧消费 */
    int hdr_total = (int)(hdr_end + 4 - hbuf);
    int residue = eng->pr_hdr_len[idx] - hdr_total;
    if (residue < 0) residue = 0;
    if (residue > 0) memmove(hbuf, hbuf + hdr_total, (size_t)residue);
    eng->pr_hdr_len[idx] = residue;

    int fr = pr_flush_local_out(eng, idx);
    if (fr > 0) pr_ws_begin(eng, idx);
    else if (fr == 0) pr_ws_wait_write_only(eng, idx);
    else if (fr < 0) pr_conn_close(eng, idx);
    return 1;
}

/* ============================================================
 * 第132轮：引擎上游非阻塞建连
 *
 * 原引擎在事件循环线程内阻塞 connect（最长 5 秒，期间整个引擎停摆）。
 * 现在以 O_NONBLOCK 发起 connect：返回 0 立即连上走原同步后续；
 * EINPROGRESS 时槽位进入 CONNECTING 阶段，客户端 fd 暂停读（只留
 * EPOLLRDHUP），上游 fd 注册 EPOLLOUT，待可写事件用 SO_ERROR 判定
 * 结果后恢复客户端读并继续原分发流程；连接超时由每秒扫描按 5 秒
 * 判定（回 502 并回收）。
 * ============================================================ */
#define PR_CONNECT_TIMEOUT_MS 5000

/* 对已解析的地址发起非阻塞连接。返回 0=已连接（*out_fd 可用）、
 * 1=EINPROGRESS、-1=失败（fd 已关闭）。 */
static int pr_nb_connect_addr(const struct sockaddr* sa, socklen_t salen, int* out_fd) {
    *out_fd = -1;
    if (!sa || salen == 0) return -1;
    int s = socket(sa->sa_family, SOCK_STREAM, 0);
    if (s < 0) return -1;
    int fl = fcntl(s, F_GETFL, 0);
    if (fl < 0 || fcntl(s, F_SETFL, fl | O_NONBLOCK) < 0) { close(s); return -1; }
    /* 保留 5s 收发超时：首包发送的阻塞回退与隧道首包都依赖它兜底 */
    struct timeval tv;
    tv.tv_sec = PR_CONNECT_TIMEOUT_MS / 1000;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int cr = connect(s, sa, salen);
    if (cr == 0) { *out_fd = s; return 0; }
    if (errno == EINPROGRESS) { *out_fd = s; return 1; }
    close(s);
    return -1;
}

/* 第133轮：数字字面量快路径 —— IP 直接建连，不触发 DNS（引擎线程可安全调用）。
 * 返回 0/1/-1 同 pr_nb_connect；2 表示 host 不是数字地址，需异步解析。 */
static int pr_nb_connect_fast(const char* host, int port, int* out_fd) {
    *out_fd = -1;
    if (!host || !host[0] || port <= 0 || port > 65535) return -1;
    struct sockaddr_in sa4;
    memset(&sa4, 0, sizeof(sa4));
    sa4.sin_family = AF_INET;
    sa4.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &sa4.sin_addr) == 1)
        return pr_nb_connect_addr((struct sockaddr*)&sa4, sizeof(sa4), out_fd);
    /* [::1] 形式：去括号后再试 IPv6 */
    char h6[64];
    const char* p = host;
    if (host[0] == '[') {
        size_t len = strlen(host);
        if (len >= 2 && host[len - 1] == ']' && len - 2 < sizeof(h6)) {
            memcpy(h6, host + 1, len - 2);
            h6[len - 2] = '\0';
            p = h6;
        }
    }
    struct sockaddr_in6 sa6;
    memset(&sa6, 0, sizeof(sa6));
    sa6.sin6_family = AF_INET6;
    sa6.sin6_port = htons((unsigned short)port);
    if (inet_pton(AF_INET6, p, &sa6.sin6_addr) == 1)
        return pr_nb_connect_addr((struct sockaddr*)&sa6, sizeof(sa6), out_fd);
    return 2;
}

#include "../common/nl_web_connect_posix.inc.c"

/* 按路由下标复制协议与上游地址（持锁，避免解锁后解引用共享路由）。 */
static int pr_route_copy_by_idx(nl_web_engine_t* eng, int ridx, int* out_proto,
                                char* out_upstream, size_t cap) {
    nl_web_server_t* s = eng->server;
    pthread_rwlock_rdlock(&s->mutex);
    nl_web_route_t* r = NULL;
    int cur = 0;
    for (nl_web_route_t* it = s->routes; it; it = it->next, cur++) {
        if (cur == ridx) { r = it; break; }
    }
    int ok = 0;
    if (ridx >= 0 && r) {
        *out_proto = (int)r->protocol;
        snprintf(out_upstream, cap, "%s", r->upstream);
        ok = 1;
    }
    pthread_rwlock_unlock(&s->mutex);
    return ok;
}

/* upstream 字符串 → host/port（缺省端口按协议补）。 */
static void pr_upstream_hostport(const char* upstream, int proto,
                                 char* host, size_t cap, int* port) {
    int def = (proto == NL_PROXY_HTTPS) ? 443 : 80;
    *port = def;
    if (!nl_px_split_hostport(upstream, host, cap, port, def))
        snprintf(host, cap, "%s", upstream ? upstream : "");
}

/* 上游建连/准备失败：关闭两端并回收槽位。send_err 非 0 时先向客户端回 502
 * （CONNECT 已发 200 后的失败不再叠加错误响应）。 */
static void pr_proxy_fail(nl_web_engine_t* eng, int idx, int send_err) {
    int ufd = eng->pr_fd_upstream[idx];
    int cfd = eng->pr_fd_client[idx];
    eng->pr_fd_upstream[idx] = 0;
    if (ufd > 0) close(ufd);
    if (cfd >= 0) {
        if (send_err) {
            pr_error_close_async(eng, idx, 502, "Bad Gateway");
            return;
        }
        epoll_ctl(eng->epfd, EPOLL_CTL_DEL, cfd, NULL);
        eng->pr_fd_client[idx] = -1;
        close(cfd);
    }
    pr_free_slot(eng, idx);
}

static int pr_first_watch(nl_web_engine_t* eng, int idx, int up, int registered, uint32_t events) {
    int fd = up ? eng->pr_fd_upstream[idx] : eng->pr_fd_client[idx];
    struct epoll_event ev = {0};
    ev.events = events;
    ev.data.u64 = pr_ev_pack(idx, up, fd);
    return epoll_ctl(eng->epfd, registered ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, fd, &ev);
}

/* 普通路径直接发送，不额外修改客户端关注；短写时只保留待写一端，
 * 防止对端可读导致空转，也防止后续数据越过首包。 */
static void pr_first_write(nl_web_engine_t* eng, int idx, int up_registered, int resumed) {
    static const char ok[] = NL_PX_CONNECT_OK_HDR;
    int cfd = eng->pr_fd_client[idx], ufd = eng->pr_fd_upstream[idx];
    int client_registered = !resumed || !up_registered;
    int proxy = eng->pr_phase[idx] == PR_PHASE_PROXY_SEND;
    for (;;) {
        int reply = eng->pr_phase[idx] == PR_PHASE_CONNECT_REPLY;
        int left = eng->pr_remain[idx];
        if (left > 0) {
            const char* end = reply ? ok + sizeof(ok)-1 :
                (proxy ? eng->pr_hbuf_out[idx] : eng->pr_hbuf[idx]) + eng->pr_hdr_len[idx];
            ssize_t n = send(reply ? cfd : ufd, end-left, (size_t)left, MSG_NOSIGNAL);
            if (n > 0) {
                eng->pr_remain[idx] -= (int)n;
                eng->pr_last_active_ms[idx] = pr_pool_now_ms();
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                int other = reply ? ufd : cfd;
                if ((reply ? up_registered : client_registered) &&
                    epoll_ctl(eng->epfd, EPOLL_CTL_DEL, other, NULL) < 0 && errno != ENOENT) goto fail;
                if (pr_first_watch(eng, idx, !reply, reply ? client_registered : up_registered,
                                   EPOLLOUT | EPOLLONESHOT) == 0) return;
            }
            goto fail;
        }
        if (!reply) break;
        pr_acc_status(eng, idx, 200);
        int len = eng->pr_hdr_len[idx];
        char* hbuf = eng->pr_hbuf[idx];
        const char* sep = nl_px_find_hdr_end(hbuf, (size_t)len);
        if (!sep) goto fail;
        eng->pr_phase[idx] = PR_PHASE_CONNECT_TAIL;
        eng->pr_remain[idx] = len - (int)(sep + 4 - hbuf);
    }
    if (resumed && pr_first_watch(eng, idx, 0, client_registered, EPOLLIN | EPOLLRDHUP)) goto fail;
    if (pr_first_watch(eng, idx, 1, up_registered, EPOLLIN | EPOLLRDHUP)) goto fail;
    eng->pr_hdr_len[idx] = 0;
    if (proxy) {
        eng->pr_phase[idx] = PR_PHASE_PROXY_CONN;
        eng->pr_state[idx] |= PR_ST_DIR_W;
    } else {
        eng->pr_phase[idx] = PR_PHASE_CONNECT_TUNNEL;
        eng->pr_up[idx].up_parse = PR_UP_TUNNEL;
        eng->pr_state[idx] &= (uint8_t)~PR_ST_KA;
        eng->pr_route_idx[idx] = -1;
        if (eng->pr_route_ptr) eng->pr_route_ptr[idx] = NULL;
    }
    return;
fail:
    pr_proxy_fail(eng, idx, proxy);
}

/* 反代路由：上游连接就绪后的统一后续（原阻塞连接成功后的逻辑）。
 * up_registered 非 0 表示上游 fd 已因 CONNECTING 注册在 epoll（改挂 EPOLLIN）。 */
static void pr_proxy_connected(nl_web_engine_t* eng, int idx, int ufd, int from_pool,
                               int up_registered, int route_proto,
                               const char* up_host, int up_port,
                               const char* method, const char* path, const char* proto,
                               const char* raw, size_t raw_len,
                               const char* body, size_t body_len) {
    char* ubuf = eng->pr_hbuf_out[idx];
    if (!ubuf) { eng->pr_fd_upstream[idx] = ufd; pr_proxy_fail(eng, idx, 1); return; }
    /* 建连完成：退出 CONNECTING 阶段，后续事件按正常代理泵处理 */
    eng->pr_role[idx] = PR_ROLE_PROXY;
    eng->pr_phase[idx] = PR_PHASE_PROXY_CONN;
    eng->pr_fd_upstream[idx] = ufd;
    if (eng->pr_up_key[idx]) {
        if (route_proto != NL_PROXY_TCP && route_proto != NL_PROXY_HTTPS)
            nl_px_pool_make_key(eng->pr_up_key[idx], 576, up_host, up_port, route_proto);
        else
            eng->pr_up_key[idx][0] = '\0';
    }
    if (!from_pool) {
        int uf = fcntl(ufd, F_GETFL, 0);
        if (uf >= 0) fcntl(ufd, F_SETFL, uf | O_NONBLOCK);
    }
    int build_n = pr_build_upstream_http(eng, idx, method, path, proto,
                                         raw, raw_len, ubuf, 8192);
    if (build_n > 0 && body_len > 0) {
        size_t need = (size_t)build_n + body_len;
        if (need > 8192) {
            char* nb = (char*)realloc(eng->pr_hbuf_out[idx], need);
            if (nb) { eng->pr_hbuf_out[idx] = nb; ubuf = nb; }
            else build_n = -1;
        }
        if (build_n > 0) {
            memcpy(ubuf + build_n, body, body_len);
            build_n += (int)body_len;
        }
    }
    if (build_n <= 0) { pr_proxy_fail(eng, idx, 1); return; }
    if (route_proto == NL_PROXY_HTTPS) {
        nl_px_tls_api api;
        if (!nl_px_tls_contract_get(&api)) {
            nl_log(NL_LOG_ERROR, "proxy: %s", nl_px_tls_contract_missing());
            pr_proxy_fail(eng, idx, 1);
            return;
        }
        /* 第234轮：优先在引擎事件循环中非阻塞推进握手（不再阻塞隧道线程） */
        if (api.conn_wrap_nb && api.conn_handshake && api.conn_alpn && !up_registered) {
            /* 立即建连的上游 fd 尚未注册 epoll；握手路径自行注册（ADD） */
        }
        if (api.conn_wrap_nb && api.conn_handshake && api.conn_alpn) {
            void* nb = api.conn_wrap_nb(ufd, up_host, NULL);
            if (nb) {
                if (eng->pr_tls_nb && !eng->pr_tls_nb[idx] && build_n > 0) {
                    eng->pr_tls_nb[idx] = nb;
                    eng->pr_hdr_len[idx] = build_n;
                    epoll_ctl(eng->epfd, EPOLL_CTL_DEL, eng->pr_fd_client[idx], NULL);
                    eng->pr_state[idx] = PR_ST_ACTIVE | (eng->pr_state[idx] & PR_ST_SEEN);
                    eng->pr_phase[idx] = PR_PHASE_TLS_HS;
                    eng->pr_role[idx] = PR_ROLE_PROXY;
                    eng->pr_last_active_ms[idx] = pr_pool_now_ms();
                    pr_tls_hs_step_linux(eng, idx, ufd, up_registered ? 1 : 0);
                    return;
                }
                api.conn_free(nb);
            }
        }
        /* 隧道线程接管上游 fd：先摘除引擎的 epoll 注册，避免 PR_ST_TLS
         * 槽位跳过事件造成水平触发忙等 */
        if (up_registered) epoll_ctl(eng->epfd, EPOLL_CTL_DEL, ufd, NULL);
        (void)pr_tls_start_tunnel_linux(eng, idx, eng->pr_fd_client[idx], ufd,
                                        up_host, ubuf, build_n);
        eng->pr_hdr_len[idx] = 0;
        return;
    }
    eng->pr_hdr_len[idx] = eng->pr_remain[idx] = build_n;
    eng->pr_phase[idx] = PR_PHASE_PROXY_SEND;
    pr_first_write(eng, idx, up_registered, 0);
}

/* CONNECT 的 200 先于同包隧道负载。保留输入缓冲末端，避免搬移负载。 */
static void pr_connect_tunnel_connected(nl_web_engine_t* eng, int idx, int ufd,
                                        int up_registered) {
    eng->pr_fd_upstream[idx] = ufd;
    eng->pr_role[idx] = PR_ROLE_PROXY;
    eng->pr_phase[idx] = PR_PHASE_CONNECT_REPLY;
    eng->pr_remain[idx] = sizeof(NL_PX_CONNECT_OK_HDR)-1;
    pr_first_write(eng, idx, up_registered, 0);
}

/* 反代连接就绪（从 hbuf 重建请求行/头/body 位置后走统一后续）。
 * up_registered 非 0 表示上游 fd 已注册 epoll（CONNECTING 完成路径）；
 * 解析线程直接连上（RESOLVING 完成）时尚未注册，需传 0。 */
static void pr_proxy_connect_finish(nl_web_engine_t* eng, int idx, int up_registered) {
    char* hbuf = eng->pr_hbuf[idx];
    int hlen = eng->pr_hdr_len[idx];
    char method[16] = {0}, path[4096] = {0}, proto[32] = {0};
    char* line_end = hbuf ? memchr(hbuf, '\n', (size_t)hlen) : NULL;
    if (!line_end ||
        nl_px_parse_request_line(hbuf, (size_t)(line_end - hbuf),
                                 method, sizeof(method), path, sizeof(path),
                                 proto, sizeof(proto)) != 0) {
        pr_proxy_fail(eng, idx, 1);
        return;
    }
    int route_proto = 0;
    char upstream[512];
    if (!pr_route_copy_by_idx(eng, eng->pr_route_idx[idx], &route_proto,
                              upstream, sizeof(upstream))) {
        pr_proxy_fail(eng, idx, 1);
        return;
    }
    char up_host[512];
    int up_port = 80;
    pr_upstream_hostport(upstream, route_proto, up_host, sizeof(up_host), &up_port);
    int is_tcp = (route_proto == NL_PROXY_TCP);
    const char* raw;
    size_t raw_len, body_off;
    if (is_tcp) {
        raw = hbuf;
        raw_len = (size_t)hlen;
        body_off = (size_t)hlen;
    } else {
        int hstart = (int)(line_end - hbuf) + 1;
        char* hdr_end = (char*)nl_px_find_hdr_end(hbuf + hstart, (size_t)(hlen - hstart));
        if (!hdr_end) { pr_proxy_fail(eng, idx, 1); return; }
        raw = line_end + 1;
        raw_len = (size_t)(hdr_end - raw);
        body_off = (size_t)(hdr_end - hbuf) + 4;
    }
    size_t body_len = (size_t)hlen - body_off;
    int ufd = eng->pr_fd_upstream[idx];
    pr_proxy_connected(eng, idx, ufd, 0, up_registered, route_proto, up_host, up_port,
                       method, path, proto, raw, raw_len,
                       hbuf + body_off, body_len);
}

/* CONNECTING 阶段事件：上游可写时判 SO_ERROR（失败回 502）；
 * 客户端在等待期间关闭/半关闭则直接回收槽位。 */
static void pr_connect_event(nl_web_engine_t* eng, int idx, int is_up, uint32_t ev) {
    if (!is_up) {
        if (ev & (EPOLLRDHUP | EPOLLHUP | EPOLLERR))
            pr_proxy_fail(eng, idx, 0);
        return;
    }
    /* 第133轮：RESOLVING 阶段尚未注册上游 fd，上游侧事件只可能是旧连接
     * 残留（同批迟到），忽略即可。 */
    if (eng->pr_phase[idx] == PR_PHASE_PROXY_RESOLVING ||
        eng->pr_phase[idx] == PR_PHASE_CONNECT_RESOLVING)
        return;
    int ufd = eng->pr_fd_upstream[idx];
    int err = 0;
    socklen_t el = sizeof(err);
    if (ufd <= 0 || getsockopt(ufd, SOL_SOCKET, SO_ERROR, &err, &el) != 0)
        err = errno ? errno : EIO;
    if (err != 0) {
        pr_proxy_fail(eng, idx, 1);
        return;
    }
    int cfd = eng->pr_fd_client[idx];
    struct epoll_event cev;
    memset(&cev, 0, sizeof(cev));
    cev.events = EPOLLIN | EPOLLRDHUP;
    cev.data.u64 = pr_ev_pack(idx, 0, cfd);
    epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &cev);
    if (eng->pr_phase[idx] == PR_PHASE_CONNECT_CONNECTING)
        pr_connect_tunnel_connected(eng, idx, ufd, 1);
    else
        pr_proxy_connect_finish(eng, idx, 1);
}

/* ============================================================
 * 第133轮：域名异步解析（每引擎一个解析线程）
 *
 * 域名形式的 upstream/CONNECT 目标不再在引擎事件循环线程内调
 * getaddrinfo：任务入队，由解析线程完成「解析 + 非阻塞 connect」，
 * 结果回写完成队列并通过 wake_pipe 唤醒引擎，引擎线程在事件循环
 * 中应用结果（开始连接/进入 CONNECTING/回 502）。槽位在等待期间
 * 处于 RESOLVING 阶段并暂停客户端读；槽位提前回收时 pr_dns_req
 * 清空，迟到的结果按指针不匹配丢弃并关闭其 fd。
 * ============================================================ */
typedef struct pr_dns_job {
    struct pr_dns_job* next;
    char host[512];
    int  port;
    int  is_tunnel;   // 1=CONNECT 隧道；0=反代路由
    int  idx;         // 槽位号
    int  rc;          // 结果：0=已连 / 1=EINPROGRESS / -1=失败
    int  fd;          // 结果 fd（无则 -1）
} pr_dns_job_t;

typedef nl_web_engine_t pr_posix_engine_t;
#include "../common/nl_web_wake_posix.inc.c"

static void* pr_dns_thread_main(void* param) {
    nl_web_engine_t* eng = (nl_web_engine_t*)param;
    for (;;) {
        pthread_mutex_lock(&eng->pr_dns_mu);
        while (!eng->pr_dns_stop && !eng->pr_dns_q_head)
            pthread_cond_wait(&eng->pr_dns_cv, &eng->pr_dns_mu);
        if (eng->pr_dns_stop) { pthread_mutex_unlock(&eng->pr_dns_mu); break; }
        pr_dns_job_t* job = eng->pr_dns_q_head;
        eng->pr_dns_q_head = job->next;
        if (!eng->pr_dns_q_head) eng->pr_dns_q_tail = NULL;
        job->next = NULL;
        pthread_mutex_unlock(&eng->pr_dns_mu);

        int fd = -1;
        int rc = pr_nb_connect(job->host, job->port, &fd);
        job->rc = rc;
        job->fd = fd;

        pthread_mutex_lock(&eng->pr_dns_mu);
        if (eng->pr_dns_done_tail) eng->pr_dns_done_tail->next = job;
        else eng->pr_dns_done_head = job;
        eng->pr_dns_done_tail = job;
        job->next = NULL;
        pthread_mutex_unlock(&eng->pr_dns_mu);

        int wp = __atomic_load_n(&eng->wake_pipe[1], __ATOMIC_ACQUIRE);
        if (wp >= 0 && wp != 0) {
            char b = 1;
            ssize_t wr = write(wp, &b, 1);
            (void)wr;
        }
    }
    return NULL;
}

/* 挂起槽位并发起异步解析。返回 0=已入队（调用方直接返回等待结果），
 * -1=无法异步（线程未启动/参数非法/内存不足），由调用方回退同步建连。 */
static int pr_dns_start(nl_web_engine_t* eng, int idx, int is_tunnel,
                        const char* host, int port) {
    if (!eng->pr_dns_thr_started || !eng->pr_dns_req || !eng->pr_dns_mu_init)
        return -1;
    if (!host || !host[0] || port <= 0 || port > 65535) return -1;
    size_t hl = strlen(host);
    if (hl >= sizeof(((pr_dns_job_t*)0)->host)) return -1;
    pr_dns_job_t* job = (pr_dns_job_t*)calloc(1, sizeof(*job));
    if (!job) return -1;
    memcpy(job->host, host, hl + 1);
    job->port = port;
    job->is_tunnel = is_tunnel;
    job->idx = idx;
    job->fd = -1;
    job->rc = -1;

    eng->pr_dns_req[idx] = job;
    eng->pr_role[idx] = PR_ROLE_PROXY;
    eng->pr_phase[idx] = is_tunnel ? PR_PHASE_CONNECT_RESOLVING
                                   : PR_PHASE_PROXY_RESOLVING;
    eng->pr_last_active_ms[idx] = pr_pool_now_ms();
    int cfd = eng->pr_fd_client[idx];
    struct epoll_event cev;
    memset(&cev, 0, sizeof(cev));
    cev.events = EPOLLRDHUP;
    cev.data.u64 = pr_ev_pack(idx, 0, cfd);
    epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &cev);

    pthread_mutex_lock(&eng->pr_dns_mu);
    if (eng->pr_dns_q_tail) eng->pr_dns_q_tail->next = job;
    else eng->pr_dns_q_head = job;
    eng->pr_dns_q_tail = job;
    pthread_cond_signal(&eng->pr_dns_cv);
    pthread_mutex_unlock(&eng->pr_dns_mu);
    return 0;
}

/* 应用一个解析完成结果到槽位（引擎线程调用，已确认任务仍属该槽位）。 */
static void pr_dns_job_apply(nl_web_engine_t* eng, int idx, pr_dns_job_t* job) {
    int cfd = eng->pr_fd_client[idx];
    if (job->rc == 0 && job->fd >= 0) {
        int fd = job->fd;
        job->fd = -1;
        /* 恢复客户端读 */
        struct epoll_event cev;
        memset(&cev, 0, sizeof(cev));
        cev.events = EPOLLIN | EPOLLRDHUP;
        cev.data.u64 = pr_ev_pack(idx, 0, cfd);
        epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &cev);
        eng->pr_fd_upstream[idx] = fd;
        if (job->is_tunnel)
            pr_connect_tunnel_connected(eng, idx, fd, 0);
        else
            pr_proxy_connect_finish(eng, idx, 0);
        return;
    }
    if (job->rc == 1 && job->fd >= 0) {
        int ufd = job->fd;
        job->fd = -1;
        /* 连接进行中：沿用第132轮 CONNECTING 流程 */
        eng->pr_fd_upstream[idx] = ufd;
        eng->pr_phase[idx] = job->is_tunnel ? PR_PHASE_CONNECT_CONNECTING
                                            : PR_PHASE_PROXY_CONNECTING;
        struct epoll_event uev;
        memset(&uev, 0, sizeof(uev));
        uev.events = EPOLLOUT;
        uev.data.u64 = pr_ev_pack(idx, 1, ufd);
        epoll_ctl(eng->epfd, EPOLL_CTL_ADD, ufd, &uev);
        return;
    }
    if (job->fd >= 0) close(job->fd);
    pr_proxy_fail(eng, idx, 1);
}

/* 收取完成队列：结果仍对应槽位则应用，否则视为过期结果丢弃（关闭 fd）。 */
static void pr_dns_process_done(nl_web_engine_t* eng) {
    if (!eng->pr_dns_mu_init) return;
    pthread_mutex_lock(&eng->pr_dns_mu);
    pr_dns_job_t* list = eng->pr_dns_done_head;
    eng->pr_dns_done_head = NULL;
    eng->pr_dns_done_tail = NULL;
    pthread_mutex_unlock(&eng->pr_dns_mu);
    while (list) {
        pr_dns_job_t* job = list;
        list = job->next;
        job->next = NULL;
        int idx = job->idx;
        int live = (idx >= 0 && idx < eng->cap && eng->pr_dns_req &&
                    eng->pr_dns_req[idx] == job &&
                    (eng->pr_phase[idx] == PR_PHASE_PROXY_RESOLVING ||
                     eng->pr_phase[idx] == PR_PHASE_CONNECT_RESOLVING));
        if (live) {
            eng->pr_dns_req[idx] = NULL;
            pr_dns_job_apply(eng, idx, job);
        } else if (job->fd >= 0) {
            close(job->fd);
        }
        free(job);
    }
}

/* ============================================================
 * 第204轮：请求头解析 + 路由分发（从事件循环抽出）。
 * 事件路径在收到首包后调入；keep-alive 复用 / drain 完成后若 hbuf 中
 * 残留管道化下一请求，也会主动调入处理（无需等待新事件，否则水平触发
 * 在 socket 无新数据时不会再唤醒，残留请求会饿死）。
 * ============================================================ */
static int pr_parse_dispatch_once(nl_web_engine_t* eng, int idx) {
    nl_web_server_t* s = eng->server;
    char*  hbuf = eng->pr_hbuf[idx];
    int*   hlen = &eng->pr_hdr_len[idx];
    if (!hbuf || !hlen) return 0;

    /* HTTP/2 明文（h2c prior-knowledge）：首包即连接预流，必须在
     * 请求行解析之前判定，否则 "PRI * HTTP/2.0" 会被当成 HTTP/1。 */
    if (eng->pr_fd_upstream[idx] == 0) {
        int h2 = nl_px_h2_preface_check(hbuf, (size_t)*hlen);
        if (h2 == 2) {
            (void)pr_h2_start_bridge_linux(eng, idx, eng->pr_fd_client[idx],
                                           hbuf, *hlen, 0);
            return 0;
        }
        if (h2 == 1) return 0;   /* 预流未收满 24 字节，继续收 */
    }

    if (eng->pr_fd_upstream[idx] == 0) {
        // 找首行结束符 \r\n（HTTP 首行结束）
        char* line_end = memchr(hbuf, '\n', (size_t)*hlen);
        if (!line_end) {
            // 首行未收齐：缓冲未满则等下次 EPOLLIN，满则 400
            if (*hlen < 8192) return 0;
            nl_log(NL_LOG_WARN,
                   "Linux: request line exceeded 8192 bytes without newline (slot %d, fd %d)",
                   idx, eng->pr_fd_client[idx]);
            pr_error_close_async(eng, idx, 400, "Bad Request");
            return 0;
        }
        // 解析 method / path / protocol（公共层统一实现；按长度解析，
        // 不修改首行字节，保证后续反代透传逐字节原样）
        char method[16] = {0}, path[4096] = {0}, proto[32] = {0};
        if (nl_px_parse_request_line(hbuf, (size_t)(line_end - hbuf),
                                     method, sizeof(method),
                                     path, sizeof(path),
                                     proto, sizeof(proto)) != 0) {
            nl_log(NL_LOG_WARN,
                   "Linux: malformed request line (slot %d, fd %d, bytes=%d)",
                   idx, eng->pr_fd_client[idx], *hlen);
            pr_error_close_async(eng, idx, 400, "Bad Request");
            return 0;
        }
        /* INFO 档访问日志：请求行解析成功即登记端点/方法（两档互斥与
         * 输出时机见 nl_filesrv.h —— 非 INFO 级此处零开销跳过）。 */
        pr_acc_begin(eng, idx, method, path);

        int upload = nl_px_prepare_upload(hbuf, hlen);
        if (upload > 0) return 0;
        if (upload < 0) {
            pr_error_close_async(eng, idx, 400, "Bad Request");
            return 0;
        }

        /* ---- 第205轮 CONNECT：HTTP CONNECT 真隧道 + 目标白名单 ----
         * path 是 authority（host:port，无 '/'），查路由表必 404 —— 必须在
         * pr_lookup_route 之前分发。空名单 = 拒绝所有 CONNECT（默认安全）。
         * 隧道自成一体：不走第204轮 pr_conn_finish/DRAIN 状态机收口。 */
        if (strcmp(method, "CONNECT") == 0) {
            /* a. 白名单检查：host 精确匹配（不区分大小写），port=0 任意端口 */
            char thost[256];
            int tport = 443;
            int allowed = 0;
            if (nl_px_split_hostport(path, thost, sizeof(thost), &tport, 443)) {
                pthread_rwlock_rdlock(&s->mutex);
                /* 第206轮去重：白名单匹配统一走 nl_px_connect_allowed（三平台同一份） */
                allowed = nl_px_connect_allowed(s->connect_allow_host,
                                                s->connect_allow_port,
                                                s->connect_allow_cnt, thost, tport);
                pthread_rwlock_unlock(&s->mutex);
            }
            if (!allowed) {
                pr_error_close_async(eng, idx, 403, "Forbidden");
                return 0;
            }
            /* 请求头必须收齐（\r\n\r\n）：否则等更多字节，满 8KB 则 400
             * 第211轮：memchr 定位替代逐字节 4 次比较（libc SIMD 加速） */
            char* che = (char*)nl_px_find_hdr_end(
                hbuf + (line_end - hbuf) + 1,
                (size_t)(*hlen - ((int)(line_end - hbuf) + 1)));
            if (!che) {
                if (*hlen < 8192) return 0;
                pr_error_close_async(eng, idx, 400, "Bad Request");
                return 0;
            }
            /* b. 建连：非阻塞 connect（5 秒超时由每秒扫描判定），不走 route/up_pool。
             * 第133轮：数字地址直接连；域名交给解析线程，槽位挂起等待唤醒。 */
            int ufd = -1;
            int nb = pr_nb_connect_fast(thost, tport, &ufd);
            if (nb == 2) {
                if (pr_dns_start(eng, idx, 1, thost, tport) == 0)
                    return 0;
                nl_log(NL_LOG_WARN, "Linux: async DNS unavailable for CONNECT %s:%d (slot %d), fail 502",
                       thost, tport, idx);
                pr_error_close_async(eng, idx, 502, "Bad Gateway");
                return 0;
            }
            if (nb < 0) {
                pr_error_close_async(eng, idx, 502, "Bad Gateway");
                return 0;
            }
            if (nb == 1) {
                /* EINPROGRESS：保存上游 fd，暂停客户端读，注册上游 EPOLLOUT 等完成 */
                eng->pr_fd_upstream[idx] = ufd;
                eng->pr_role[idx] = PR_ROLE_PROXY;
                eng->pr_phase[idx] = PR_PHASE_CONNECT_CONNECTING;
                eng->pr_last_active_ms[idx] = pr_pool_now_ms();
                int cfd = eng->pr_fd_client[idx];
                struct epoll_event cev;
                memset(&cev, 0, sizeof(cev));
                cev.events = EPOLLRDHUP;
                cev.data.u64 = pr_ev_pack(idx, 0, cfd);
                epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &cev);
                struct epoll_event uev;
                memset(&uev, 0, sizeof(uev));
                uev.events = EPOLLOUT;
                uev.data.u64 = pr_ev_pack(idx, 1, ufd);
                epoll_ctl(eng->epfd, EPOLL_CTL_ADD, ufd, &uev);
                return 0;
            }
            /* 立即连上：回 200 并进入隧道泵（统一收口在 pr_connect_tunnel_connected） */
            pr_connect_tunnel_connected(eng, idx, ufd, 0);
            return 0;
        }

        /* ---- REST 动态路由（静态表未命中前，数据驱动引擎路径）----
         * 自包含等待：头未齐/CL 非法/body 未齐 → 保留缓冲返回（同第204轮
         * 等头语义，下次 EPOLLIN 追加）；命中 → TRACE 同款 pr_outbuf 本地
         * 响应通道；未命中回退下方静态查找（共存）。请求整体受 8KB 缓冲约束。 */
        if (s->rest) {
            int r_hstart = (int)(line_end - hbuf) + 1;
            /* 空头区（无头 HTTP/1.0 请求，请求行后即空行）：终止符是
             * 2 字节 \r\n，find_hdr_end 找 4 字节 \r\n\r\n 会漏判 → 一直
             * 等待；非空头区找标准 4 字节终止。 */
            char* r_hend = NULL;
            int r_empty = 0;
            if ((size_t)(*hlen - r_hstart) >= 2 &&
                hbuf[r_hstart] == '\r' && hbuf[r_hstart + 1] == '\n') {
                r_empty = 1;
                r_hend = hbuf + r_hstart;          /* 指向空行起点 */
            } else {
                r_hend = (char*)nl_px_find_hdr_end(hbuf + r_hstart,
                                                   (size_t)(*hlen - r_hstart));
            }
            if (!r_hend) {
                if (*hlen < 8192) return 0;            /* 头未齐：等追加 */
                /* 8KB 仍无头终止符：回退原流程判定（TCP 透传/超大头 400 各归各） */
            } else {
            char* r_hdrs = hbuf + r_hstart;
            size_t r_hl = r_empty ? 0 : (size_t)((r_hend + 4) - r_hdrs);
            int r_ka = 0;
            long long r_cl = nl_px_req_eval(proto, r_hdrs, r_hl, &r_ka);
            if (r_cl >= 0) {
            int r_boff = r_empty ? (r_hstart + 2) : (int)(r_hend + 4 - hbuf);
            if ((long long)(*hlen - r_boff) >= r_cl) {
            char* r_out = NULL;
            size_t r_outlen = 0;
            int r_rrc = nl_rest_serve_from(s->rest, hbuf,
                                      (size_t)r_boff + (r_cl > 0 ? (size_t)r_cl : 0),
                                      (intptr_t)eng->pr_fd_client[idx],
                                      &r_out, &r_outlen);
            if (r_ka) eng->pr_state[idx] |= PR_ST_KA;
            else      eng->pr_state[idx] &= (uint8_t)~PR_ST_KA;
            if (r_rrc == NL_REST_DONE) {
                eng->pr_outbuf[idx]      = r_out;
                /* INFO 档访问日志结果码：REST 响应首行 "HTTP/1.x NNN" */
                if (r_out && r_outlen >= 12 && memcmp(r_out, "HTTP/", 5) == 0)
                    pr_acc_status(eng, idx,atoi(r_out + 9));
                eng->pr_out_len[idx]     = r_outlen;
                eng->pr_out_off[idx]     = 0;
                eng->pr_role[idx]        = PR_ROLE_LOCAL;
                eng->pr_phase[idx]       = PR_PHASE_SERVE_OUT;
                eng->pr_use_chunked[idx] = 0;
                eng->pr_body_remain[idx] = 0;
                eng->pr_body_kind[idx]   = PR_BODY_NONE;
                /* 本地路由 body 剥离（同下方逻辑）：管道化残留保留 */
                int r_tail = *hlen - r_boff - (int)(r_cl > 0 ? r_cl : 0);
                if (r_tail > 0) memmove(hbuf, hbuf + r_boff + (int)(r_cl > 0 ? r_cl : 0),
                                        (size_t)r_tail);
                *hlen = r_tail > 0 ? r_tail : 0;
                if (eng->pr_req_drain) eng->pr_req_drain[idx] = 0;
                hbuf[*hlen] = '\0';
                /* 立即尝试全异步发送（同分发处本地响应通道） */
                int fr = pr_flush_local_out(eng, idx);
                if (fr > 0) {
                    if (pr_conn_finish(eng, idx) && eng->pr_hdr_len[idx] > 0)
                        return 1;  /* 管道化残留立即续处理（迭代，非递归） */
                    return 0;
                }
                if (fr == 0) return 0;          /* EAGAIN：已注册 EPOLLOUT 补发 */
                nl_log(NL_LOG_WARN,
                       "Linux: REST response send failed (slot %d, fd %d): %s",
                       idx, eng->pr_fd_client[idx], strerror(errno));
                pr_conn_close(eng, idx);      /* 写错误：关闭 */
                return 0;
            }
            if (r_rrc == NL_REST_BAD) {
                /* 非 HTTP 字节流（如 TCP 透传首包）：回退原流程按路由类型处理 */
            }
            } else {
                return 0;   /* body 未齐：保留缓冲等 EPOLLIN 追加，勿落静态 404 */
            }   /* body 齐 */
            }   /* CL 合法 */
            }   /* 头齐 */
            /* NL_REST_NOMATCH：回退静态查找（KA 位已按本请求头记录） */
        }

        // P5: 一次拿锁同时拿到 idx + route 指针，缓存到 pr_route_ptr，热路径不再二次拿锁遍历
        nl_web_route_t* r = NULL;
        int ridx = pr_lookup_route(s, path, &r);
        eng->pr_route_idx[idx] = ridx;
        if (eng->pr_route_ptr) eng->pr_route_ptr[idx] = r;
        if (!r) {
            pr_error_close_async(eng, idx, 404, "Not Found");
            return 0;
        }
        /* 缺陷4：本请求路由已查到，缓存给 plan_build 内部 lookup 免二次拿
         * s->mutex（一次请求两次全局锁是引擎线程数↑吞吐↓的主因之一）。 */
        g_pr_pre_route = r;
        /* 第211轮：path 由 nl_px_parse_request_line 保证 NUL 结尾且 <4096，
         * 直接 strcpy（snprintf 格式化解析比拷贝慢一个量级） */
        strcpy(g_pr_pre_path, path);

        /* ---- 第204轮：统一等待完整请求头（本地路由也不再"首行即分发"）----
         * 头没收齐就响应会让 keep-alive 无从判定，且半截头会随复用污染
         * 下一请求的解析（缺陷2 的 400 即源于此）。TCP 原始透传豁免：
         * 不需要 HTTP 头结构，整包直接交给上游。 */
        int is_tcp_proxy = (r->type == NL_ROUTE_TYPE_PROXY && r->protocol == NL_PROXY_TCP);
        char* hdr_end = NULL;
        int trace_built = 0;   /* 第205轮：TRACE 回显已构造（分发处据此跳过 plan） */
        if (!is_tcp_proxy) {
            int hstart = (int)(line_end - hbuf) + 1;
            /* 第211轮：memchr 定位头终止符（libc SIMD 加速），替代逐字节 4 比较 */
            hdr_end = (char*)nl_px_find_hdr_end(hbuf + hstart,
                                                (size_t)(*hlen - hstart));
            if (!hdr_end) {
                // 头未收齐：缓冲未满则等下次 EPOLLIN，满则 400
                if (*hlen < 8192) return 0;
                nl_log(NL_LOG_WARN,
                       "Linux: request header exceeded 8192 bytes without terminator (slot %d, fd %d)",
                       idx, eng->pr_fd_client[idx]);
                pr_error_close_async(eng, idx, 400, "Bad Request");
                return 0;
            }
            /* keep-alive / Content-Length 判定（公共层统一规则：HTTP/1.1
             * 默认持久、1.0 默认关闭；chunked 或非法 CL 一律关闭）。
             * 第211轮：单遍行扫描同时得出 ka+cl（原为两次完整头扫描）。 */
            char*  hdrs = hbuf + (line_end - hbuf) + 1;
            size_t hdrs_len = (size_t)((hdr_end + 4) - hdrs);
            int ka = 0;
            long long cl = nl_px_req_eval(proto, hdrs, hdrs_len, &ka);
            if (ka) eng->pr_state[idx] |= PR_ST_KA;
            else    eng->pr_state[idx] &= (uint8_t)~PR_ST_KA;
            if (cl < 0) {
                /* A7/A8/A9：dup-CL 值冲突 / chunked 请求体 / 非法 Content-Length
                 * 一律 400 拒绝并关闭。原实现仅关 keep-alive 后按 cl=0 继续：
                 * 非法值仍回 200，chunked 残体滞留缓冲被当成下一请求解析，
                 * 状态机等不齐余量而挂起。 */
                pr_error_close_async(eng, idx, 400, "Bad Request");
                return 0;
            }

            /* HTTP/1.1 Upgrade: h2c —— 头收齐后任何路由（含本地静态/反代）
             * 都可升级为 h2c（RFC 7540 §3.1：升级判定先于业务路由）。此前
             * 只在反代分支检查，本地路由的升级请求被当普通 H1 响应回 200、
             * 从不回 101，客户端只能回落 HTTP/1.1。 */
            if (nl_px_h2_upgrade_check(hbuf + (line_end - hbuf) + 1,
                    (size_t)(hdr_end - (hbuf + (line_end - hbuf) + 1))) == 1) {
                int h2_ok = pr_h2_start_bridge_linux(eng, idx, eng->pr_fd_client[idx],
                                                     hbuf, *hlen, 1);
                if (h2_ok) pr_acc_status(eng, idx,101);   /* h2c 升级成功 */
                return 0;
            }

            /* 第206轮：WS 路由 + 合法升级头 → 101 切换进帧阶段（HTTP/WS 同端口）；
             * 升级头不合法 → 返回 0 继续按普通路由处理（plan 查 WS 类型未命中
             * 回 404，与现状一致）。TRACE/CONNECT 等既有行为不变。 */
            if (r->type == NL_ROUTE_TYPE_WS &&
                pr_ws_try_upgrade(eng, idx, hbuf, hdr_end, line_end)) {
                pr_acc_status(eng, idx,101);   /* WS 升级成功：INFO 档结果码 */
                return 0;
            }

            /* 第205轮：TRACE 回显（RFC 9110 §9.3.1）—— 200 + Content-Type:
             * message/http，body = 原始请求（行+头）。必须在下方 body 剥离
             * 之前取原始字节（剥离会 memmove 掉头块）。outbuf 按需分配且按
             * 实际长度申请（头块最大 8KB + 响应头，超出常规 8KB）。 */
            if (r->type != NL_ROUTE_TYPE_PROXY && strcmp(method, "TRACE") == 0) {
                int raw_len = (int)(hdr_end + 4 - hbuf);   /* 请求行+头（含空行） */
                if (raw_len < 0) raw_len = 0;
                char shead[256];
                /* 第206轮去重：TRACE 响应头统一走 nl_px_trace_header（三平台同一份） */
                int hn = nl_px_trace_header(shead, sizeof(shead), ka, raw_len);
                if (hn > 0 && !eng->pr_outbuf[idx]) {
                    eng->pr_outbuf[idx] = (char*)malloc((size_t)hn + (size_t)raw_len + 1);
                    if (eng->pr_outbuf[idx]) {
                        memcpy(eng->pr_outbuf[idx], shead, (size_t)hn);
                        memcpy(eng->pr_outbuf[idx] + hn, hbuf, (size_t)raw_len);
                        eng->pr_out_len[idx] = hn + raw_len;
                        eng->pr_out_off[idx]      = 0;
                        eng->pr_role[idx]         = PR_ROLE_LOCAL;
                        eng->pr_phase[idx]        = PR_PHASE_SERVE_OUT;
                        eng->pr_use_chunked[idx]  = 0;
                        eng->pr_body_remain[idx]  = 0;
                        eng->pr_body_kind[idx]    = PR_BODY_NONE;
                        trace_built = 1;
                        pr_acc_status(eng, idx,200);   /* TRACE 回显恒 200 */
                    }
                }
                if (!trace_built) {
                    pr_error_close_async(eng, idx, 500, "Internal Server Error");
                    return 0;
                }
            }

            /* 本地路由：请求 body 无人消费，复用前必须从缓冲剥离 ——
             * body 已全到 → 压缩保留其后的管道化残留；未到全 → 记入 drain
             * 等响应完成后收齐（DRAIN_REQ 阶段）。proxy 路由不剥离：
             * hdr_end 之后的首包 body 还要转发给上游。 */
            if (r->type != NL_ROUTE_TYPE_PROXY) {
                int body_off = (int)(hdr_end + 4 - hbuf);
                int already = *hlen - body_off;
                if (cl > 0) {
                    if ((long long)already >= cl) {
                        int tail = (int)((long long)already - cl);
                        if (tail > 0) memmove(hbuf, hbuf + body_off + (int)cl, (size_t)tail);
                        *hlen = tail;
                        if (eng->pr_req_drain) eng->pr_req_drain[idx] = 0;
                    } else {
                        *hlen = 0;
                        if (eng->pr_req_drain) eng->pr_req_drain[idx] = cl - already;
                    }
                } else {
                    if (already > 0) memmove(hbuf, hbuf + body_off, (size_t)already);
                    *hlen = already;
                    if (eng->pr_req_drain) eng->pr_req_drain[idx] = 0;
                }
                hbuf[*hlen] = '\0';   /* hbuf 分配 8193，终止符安全 */
            }
        }

        // 完整路由分发（解决混合路由限制：引擎同时处理 PROXY + CONTENT + FILE + REDIRECT）
        // P2: 非 proxy 路由全异步（pr_build_local_response + pr_flush_local_out）；
        // proxy 路由保持非阻塞走引擎 pump 链路。
        /* 正常请求访问日志：请求头已收齐、即将分发（状态码在响应完成处无统一
         * 出口，此处记录方法/路径/对端/路由类型即满足可追溯）。SEEN 位供关闭时
         * 区分"空连接"与"正常 keep-alive 结束"。 */
        nl_filesrv_log_dispatch(eng->pr_fd_client[idx], method, path, r->type);
        eng->pr_state[idx] |= PR_ST_SEEN;

        if (r->type != NL_ROUTE_TYPE_PROXY) {
            // 第205轮内存优化：outbuf 按需分配 —— 首次构造本地响应时才申请 8KB
            if (!eng->pr_outbuf[idx])
                eng->pr_outbuf[idx] = (char*)malloc(8192);
            if (!eng->pr_outbuf[idx]) {
                nl_log(NL_LOG_ERROR,
                       "Linux: local response outbuf allocation failed (slot %d, fd %d)",
                       idx, eng->pr_fd_client[idx]);
                send_http_error(eng->pr_fd_client[idx], 500, "Internal Server Error");
                epoll_ctl(eng->epfd, EPOLL_CTL_DEL, eng->pr_fd_client[idx], NULL);
                close(eng->pr_fd_client[idx]);
                pr_free_slot(eng, idx);
                return 0;
            }
            int built = trace_built ? 1
                                    : pr_build_local_response(eng, idx, r, method, path,
                                                              eng->pr_outbuf[idx], 8192);
            if (built) {
                // outbuf 已构造，立即尝试全异步发送
                int fr = pr_flush_local_out(eng, idx);
                if (fr > 0) {
                    // 全部发出
                    if (eng->pr_body_remain[idx] > 0) {
                        // 还有 body 剩余（BODY_MEM/BODY_FILE）：进入 SERVE_FILE 阶段分块流式
                        eng->pr_phase[idx] = PR_PHASE_SERVE_FILE;
                        // 注册 EPOLLOUT（此时 outbuf 已发完，等下次可写事件推进 body 块）
                        struct epoll_event ouv;
                        memset(&ouv, 0, sizeof(ouv));
                        ouv.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
                        ouv.data.u64 = pr_ev_pack(idx, 0, eng->pr_fd_client[idx]);
                        epoll_ctl(eng->epfd, EPOLL_CTL_MOD, eng->pr_fd_client[idx], &ouv);
                        eng->pr_state[idx] |= PR_ST_EPOUT;   /* 第211轮：keep 据此按需摘除 */
                        return 0;
                    }
                    // 无 body 或已读完：按状态机复用/排空/关闭（残留立即处理）
                    if (pr_conn_finish(eng, idx) && eng->pr_hdr_len[idx] > 0)
                        return 1;  /* 管道化残留立即续处理（迭代，非递归） */
                    return 0;
                }
                if (fr == 0) {
                    // EAGAIN：已注册 EPOLLOUT，等事件补发（不继续读请求）
                    return 0;
                }
                // fr == -1：写错误，关闭
                nl_log(NL_LOG_WARN,
                       "Linux: local response send failed (slot %d, fd %d): %s",
                       idx, eng->pr_fd_client[idx], strerror(errno));
                pr_conn_close(eng, idx);
                return 0;
            }
            // built == 0：错误响应缓冲构造失败（固定 close），关闭
            pr_conn_close(eng, idx);
            return 0;
        }

        // ---------- 反代分发（非 TCP：头已在上方收齐并判定 keep-alive） ----------
        // h2c upgrade 检查已在头收齐处统一执行（本地/反代路由共用），此处不再重复。

        // 原始客户端头（首行之后、空行之前）与首包中已到的 body
        const char* raw;
        size_t raw_len, body_off;
        if (is_tcp_proxy) {
            raw = hbuf;
            raw_len = (size_t)*hlen;
            body_off = (size_t)*hlen;
        } else {
            raw = line_end + 1;
            raw_len = (size_t)(hdr_end - raw);
            body_off = (size_t)(hdr_end - hbuf) + 4;
        }
        size_t body_len = (size_t)*hlen - body_off;

        // proxy 路由：标记角色，连接上游
        eng->pr_role[idx] = PR_ROLE_PROXY;
        eng->pr_phase[idx] = PR_PHASE_PROXY_CONN;
        // 第190轮：hbuf_out / up_key 延迟到 proxy 分发时才分配（本地路由不需要）
        if (!eng->pr_hbuf_out[idx])
            eng->pr_hbuf_out[idx] = (char*)malloc(8192);
        if (!eng->pr_up_key[idx])
            eng->pr_up_key[idx] = (char*)malloc(576);
        // 第205轮内存优化：64KB pr_up_buf 不在此分配，推迟到首次收到上游数据
        //（pr_pump_once 前）才 malloc —— HTTPS 隧道等从不读上游响应的连接不白背
        if (!eng->pr_hbuf_out[idx] || !eng->pr_up_key[idx]) {
            nl_log(NL_LOG_ERROR,
                   "Linux: proxy buffer allocation failed (slot %d, fd %d, hbuf_out=%d, up_key=%d)",
                   idx, eng->pr_fd_client[idx],
                   eng->pr_hbuf_out[idx] != NULL, eng->pr_up_key[idx] != NULL);
            send_http_error(eng->pr_fd_client[idx], 500, "Internal Server Error");
            epoll_ctl(eng->epfd, EPOLL_CTL_DEL, eng->pr_fd_client[idx], NULL);
            close(eng->pr_fd_client[idx]);
            pr_free_slot(eng, idx);
            return 0;
        }
        eng->pr_up[idx].req_is_head = (strcmp(method, "HEAD") == 0) ? 1 : 0;
        char up_host[512];
        int  up_port = 80;
        pr_upstream_hostport(r->upstream, (int)r->protocol,
                             up_host, sizeof(up_host), &up_port);
        int ufd = -1;
        int from_pool = 0;
        // HTTPS 上游带 TLS 会话状态，不能复用裸 socket 池
        if (r->protocol != NL_PROXY_TCP && r->protocol != NL_PROXY_HTTPS && eng->up_pool) {
            ufd = (int)nl_px_pool_get(eng->up_pool, up_host, up_port, (int)r->protocol);
            if (ufd >= 0) from_pool = 1;   /* 池取出的 fd 保持非阻塞不变式 */
        }
        if (ufd < 0) {
            /* 第133轮：数字地址直接连；域名交给解析线程（槽位挂起等待唤醒） */
            int nb = pr_nb_connect_fast(up_host, up_port, &ufd);
            if (nb == 2) {
                if (pr_dns_start(eng, idx, 0, up_host, up_port) == 0)
                    return 0;
                nl_log(NL_LOG_WARN, "Linux: async DNS unavailable for upstream %s:%d (slot %d), fail 502",
                       up_host, up_port, idx);
                pr_proxy_fail(eng, idx, 1);
                return 0;
            }
            if (nb < 0) { pr_proxy_fail(eng, idx, 1); return 0; }
            if (nb == 1) {
                /* 非阻塞 connect 进行中：保存上游 fd、暂停客户端读、注册上游 EPOLLOUT */
                eng->pr_fd_upstream[idx] = ufd;
                eng->pr_phase[idx] = PR_PHASE_PROXY_CONNECTING;
                eng->pr_last_active_ms[idx] = pr_pool_now_ms();
                int cfd = eng->pr_fd_client[idx];
                struct epoll_event cev;
                memset(&cev, 0, sizeof(cev));
                cev.events = EPOLLRDHUP;
                cev.data.u64 = pr_ev_pack(idx, 0, cfd);
                epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &cev);
                struct epoll_event uev;
                memset(&uev, 0, sizeof(uev));
                uev.events = EPOLLOUT;
                uev.data.u64 = pr_ev_pack(idx, 1, ufd);
                epoll_ctl(eng->epfd, EPOLL_CTL_ADD, ufd, &uev);
                return 0;
            }
        }
        /* 池命中或立即连上：统一走建连后续（构造请求/HTTPS 移交/首包发送/注册上游） */
        pr_proxy_connected(eng, idx, ufd, from_pool, 0, (int)r->protocol,
                           up_host, up_port, method, path, proto,
                           raw, raw_len, hbuf + body_off, body_len);
        return 0;
    }
    return 0; /* 已有上游时不重复解析或继续管道分发 */
}

/* 第240轮：管道化请求迭代处理。原实现由 pr_parse_dispatch 在响应写完后
 * 递归调用自身处理 hbuf 中残留的下一请求；每个栈帧带有 method/path/proto
 * 等约 4KB 局部数组，100 个连续管道请求会耗尽 512KB 线程栈而静默 SIGSEGV。
 * 改为固定栈帧的迭代循环：单次分发返回 1 表示 hbuf 仍有可处理残留，
 * 循环立即续处理；同时设置迭代上限避免异常输入长期占用事件循环。 */
#define PR_PARSE_DISPATCH_MAX_ITERS 4096
static void pr_parse_dispatch(nl_web_engine_t* eng, int idx) {
    int iters = 0;
    while (iters < PR_PARSE_DISPATCH_MAX_ITERS) {
        int more = pr_parse_dispatch_once(eng, idx);
        if (!more) return;
        iters++;
    }
    nl_log(NL_LOG_WARN,
           "Linux: pipelined dispatch iteration limit %d reached (slot %d, pending=%d bytes); "
           "remaining request left buffered until next event",
           iters, idx, eng->pr_hdr_len[idx]);
}

void nl_web_proxy_engine(nl_web_engine_t* eng, int listen_fd, int ring_cap_override) {
    nl_web_server_t* s = eng->server;

    eng->epfd = epoll_create1(EPOLL_CLOEXEC);
    if (eng->epfd < 0) return;

    /* 无锁迁移批次环（源引擎入队、本引擎消费；初始化失败仅禁用迁移） */
    if (nl_ring_init(&eng->mig_ring, 512) == NL_RING_OK) {
        eng->mig_ring_inited = 1;
    } else {
        eng->mig_ring_inited = 0;
        nl_log(NL_LOG_WARN,
               "Web: migration queue init failed (engine %d); connection migration disabled",
               eng->idx);
    }

    // 初始化 ring 容量（P6: 多实例时按 ring_cap_override 指定，否则 ncpu*64 自动）
    int cap = (ring_cap_override > 0) ? ring_cap_override : nl_web_proxy_ring_capacity();
    __atomic_store_n(&eng->cap, cap, __ATOMIC_RELEASE);
    __atomic_store_n(&eng->count, 0, __ATOMIC_RELAXED);
    eng->pr_fd_client = (int*)calloc((size_t)cap, sizeof(int));
    eng->pr_fd_upstream = (int*)calloc((size_t)cap, sizeof(int));
    eng->pr_route_idx = (int*)calloc((size_t)cap, sizeof(int));
    eng->pr_route_ptr = (void**)calloc((size_t)cap, sizeof(void*));   // P5: 缓存命中 route 指针，消除热路径锁竞争
    eng->pr_peer_ip = (char(*)[48])calloc((size_t)cap, 48);          // 第98轮: accept4 顺带取的客户端 IP（proxy XFF 免每请求 getpeername）
    eng->pr_state = (uint8_t*)calloc((size_t)cap, 1);
    eng->pr_hbuf = (char**)calloc((size_t)cap, sizeof(char*));
    eng->pr_acc = (char**)calloc((size_t)cap, sizeof(char*));
    eng->pr_acc_st = (int*)calloc((size_t)cap, sizeof(int));
    eng->pr_hbuf_out = (char**)calloc((size_t)cap, sizeof(char*));
    eng->pr_up_buf = (char**)calloc((size_t)cap, sizeof(char*));
    eng->pr_hdr_len = (int*)calloc((size_t)cap, sizeof(int));
    eng->pr_remain = (int*)calloc((size_t)cap, sizeof(int));
    eng->free = (int*)malloc((size_t)cap * sizeof(int));
    // 上游 framing 解析状态（单数组）+ 连接池 key
    eng->pr_up          = (nl_px_upstate*)calloc((size_t)cap, sizeof(nl_px_upstate));
    eng->pr_up_key      = (char**)calloc((size_t)cap, sizeof(char*));
    // P2: 全异步输出数组
    eng->pr_role        = (uint8_t*)calloc((size_t)cap, 1);
    eng->pr_phase       = (uint8_t*)calloc((size_t)cap, 1);
    eng->pr_outbuf      = (char**)calloc((size_t)cap, sizeof(char*));
    eng->pr_out_len     = (int*)calloc((size_t)cap, sizeof(int));
    eng->pr_out_off     = (int*)calloc((size_t)cap, sizeof(int));
    eng->pr_body_src    = (void**)calloc((size_t)cap, sizeof(void*));
    eng->pr_body_remain = (int64_t*)calloc((size_t)cap, sizeof(int64_t));
    eng->pr_body_kind   = (uint8_t*)calloc((size_t)cap, 1);
    eng->pr_body_offset = (int64_t*)calloc((size_t)cap, sizeof(int64_t));
    // 第204轮：请求 body 消费余量（keep-alive 状态机）
    eng->pr_req_drain   = (int64_t*)calloc((size_t)cap, sizeof(int64_t));
    // P4: chunked 编码标记
    eng->pr_use_chunked = (uint8_t*)calloc((size_t)cap, 1);
    // P7: 空闲超时（slowloris 防护）
    eng->pr_last_active_ms = (int64_t*)calloc((size_t)cap, sizeof(int64_t));
    // TLS/H2 隧道所有权句柄数组（迁移时随槽位转移）
    eng->pr_tls_hdl = (pr_tls_owner_t**)calloc((size_t)cap, sizeof(pr_tls_owner_t*));
    eng->pr_tls_nb = (void**)calloc((size_t)cap, sizeof(void*));
    // 6i：TLS 中继事件化待写缓冲（懒分配 16KB；数组常备）
    eng->pr_tls_pend = (char**)calloc((size_t)cap, sizeof(char*));
    eng->pr_tls_pend_len = (int*)calloc((size_t)cap, sizeof(int));
    eng->pr_tls_pend_off = (int*)calloc((size_t)cap, sizeof(int));
    // 7b：h2 上游事件中继会话数组
    eng->pr_tls_h2ev = (nl_px_h2u_ev_t**)calloc((size_t)cap, sizeof(nl_px_h2u_ev_t*));
    // 第133轮：在途域名解析任务数组（每槽位至多一个）
    eng->pr_dns_req = (struct pr_dns_job**)calloc((size_t)cap, sizeof(struct pr_dns_job*));
    if (!eng->pr_fd_client || !eng->pr_fd_upstream || !eng->pr_route_idx ||
        !eng->pr_route_ptr || !eng->pr_peer_ip ||
        !eng->pr_state || !eng->pr_hbuf || !eng->pr_acc || !eng->pr_acc_st || !eng->pr_hbuf_out || !eng->pr_up_buf || !eng->pr_hdr_len ||
        !eng->pr_remain || !eng->free || !eng->pr_up || !eng->pr_up_key ||
        !eng->pr_role || !eng->pr_phase || !eng->pr_outbuf ||
        !eng->pr_out_len || !eng->pr_out_off || !eng->pr_body_src ||
        !eng->pr_body_remain || !eng->pr_body_kind || !eng->pr_body_offset || !eng->pr_req_drain ||
        !eng->pr_use_chunked ||
        !eng->pr_last_active_ms || !eng->pr_tls_hdl || !eng->pr_tls_nb ||
        !eng->pr_tls_pend || !eng->pr_tls_pend_len || !eng->pr_tls_pend_off ||
        !eng->pr_tls_h2ev ||
        !eng->pr_dns_req) {
        close(eng->epfd); eng->epfd = -1;
        return;
    }
    for (int i = 0; i < cap; i++) eng->free[i] = cap - 1 - i;
    eng->free_top = cap - 1;
    // HTTPS 上游隧道：完成标记数组 + 唤醒管道（隧道线程写，引擎 epoll 读）
    eng->pr_tls_done = (int*)calloc((size_t)cap, sizeof(int));
    pr_wake_open(eng);

    /* 第133轮：域名解析线程（每引擎一个，空闲阻塞在条件变量上）。线程/锁
     * 创建失败时域名请求直接 502，不在事件线程回退同步 getaddrinfo，避免
     * DNS 卡顿阻塞整个引擎；可用 NETLEAF_WEB_DISABLE_DNS_THREAD=1 显式禁用。 */
    const char* dns_off = getenv("NETLEAF_WEB_DISABLE_DNS_THREAD");
    int dns_disabled = (dns_off && dns_off[0] && dns_off[0] != '0');
    if (dns_disabled) {
        nl_log(NL_LOG_INFO, "engine: DNS resolver thread disabled by environment; domain requests fail 502");
    } else if (pthread_mutex_init(&eng->pr_dns_mu, NULL) == 0) {
        if (pthread_cond_init(&eng->pr_dns_cv, NULL) == 0) {
            eng->pr_dns_mu_init = 1;
            eng->pr_dns_stop = 0;
            eng->pr_dns_q_head = eng->pr_dns_q_tail = NULL;
            eng->pr_dns_done_head = eng->pr_dns_done_tail = NULL;
            if (nl_thread_create(&eng->pr_dns_thr, pr_dns_thread_main, eng) == 0) {
                eng->pr_dns_thr_started = 1;
            } else {
                eng->pr_dns_thr_started = 0;
                nl_log(NL_LOG_WARN, "engine: dns resolver thread create failed; domain requests will fail 502");
            }
        } else {
            pthread_mutex_destroy(&eng->pr_dns_mu);
        }
    } else {
        nl_log(NL_LOG_WARN, "engine: dns resolver mutex init failed; domain requests will fail 502");
    }

    // 初始化上游 keep-alive 连接池（公共层实现，单线程持有，无需锁）
    eng->up_pool = (nl_px_pool*)malloc(sizeof(nl_px_pool));
    if (eng->up_pool) nl_px_pool_init(eng->up_pool, &g_pr_pool_ops, 256, 8, 30000);

    // 注册 listen fd
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.u64 = 0xFFFFFFFFu;  // 哨兵：listen fd（高32位=0）
    epoll_ctl(eng->epfd, EPOLL_CTL_ADD, listen_fd, &ev);
    if (eng->wake_pipe[0] >= 0) {
        ev.data.u64 = 0xFFFFFFFEu;   // 哨兵：隧道完成唤醒管道（高32位=0）
        epoll_ctl(eng->epfd, EPOLL_CTL_ADD, eng->wake_pipe[0], &ev);
    }

    // 设 listen fd 非阻塞，避免 accept 阻塞卡住事件循环
    int flags = fcntl(listen_fd, F_GETFL, 0);
    fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK);

    struct epoll_event events[256];
    /* 第109轮：进事件循环前先做一次迁移安全点自检 —— 修复外部复测的
     * auto 首请求 ~1.01s 长尾：源实例可能在本线程 init（wake_pipe 未建，
     * dst_wp=0）期间被连接事件唤醒并抢先完成导出入队，此后无人再通知
     * 本线程（scaler 迟到的 write 只唤醒源二次 flush，n_ok=0 早退），
     * 本线程首次 epoll_wait 睡满 1000ms 超时才自检导入。 */
    if (eng->mig_ring_inited && nl_ring_size(&eng->mig_ring) > 0)
        pr_mig_dst_drain(eng);

    // P7: 空闲超时（slowloris 防护）。0=默认 30s；<=0 视为默认
    int idle_ms = s->idle_timeout_ms;
    if (idle_ms <= 0) idle_ms = 30000;
    int64_t last_scan_ms = pr_pool_now_ms();
    // 第188轮：缩容退役用。lfd_open=listen fd 仍在 epoll 中；
    // retire_since=首次观察到 retire 的时刻（排空超时兜底用）。
    int lfd_open = 1;
    int64_t retire_since = 0;

    /* 高可用：引擎事件循环的错误处理须与主监听循环（listener_thread）同策略。
     * 原实现任何非 EINTR 错误都直接 break，且不置 s->running=0——线程退出并
     * 关闭 epfd/全部连接后，上层仍认为引擎存活，属典型半死状态。 */
    int eng_consecutive_err = 0;

    // P12 TSan 修复：nl_web_stop 以原子写清零 running，此处必须原子读配对，
    // 否则 volatile 读与原子写构成数据竞争（TSan 报告）。
    while (__atomic_load_n(&s->running, __ATOMIC_RELAXED)) {
        int wait_ms = (__atomic_load_n(&eng->mig_to, __ATOMIC_ACQUIRE) >= 0) ? 10 : 1000;
        int n = epoll_wait(eng->epfd, events, 256, wait_ms);
        if (!__atomic_load_n(&s->running, __ATOMIC_RELAXED)) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            /* 瞬时错误：退避 10ms 重试，不终止引擎 */
            if (errno == ENOMEM || errno == EAGAIN || errno == EWOULDBLOCK ||
                errno == EBUSY || errno == ENOBUFS) {
                struct timespec backoff = {0, 10 * 1000 * 1000};
                nanosleep(&backoff, NULL);
                if (++eng_consecutive_err % 100 == 0) {
                    nl_log_localized(NL_LOG_WARN, NL_LOGMSG_EPOLL_ENG_TRANSIENT,
                                     "Linux: engine epoll_wait() transient failure (%d consecutive): %s — engine keeps running",
                                     eng_consecutive_err, strerror(errno));
                }
                continue;
            }
            nl_log_localized(NL_LOG_ERROR, NL_LOGMSG_EPOLL_ENG_FAILED,
                             "Linux: engine epoll_wait() failed: %s (consecutive #%d)",
                             strerror(errno), eng_consecutive_err + 1);
            if (++eng_consecutive_err < 50) continue;
            nl_log_localized(NL_LOG_ERROR, NL_LOGMSG_ENGINE_FATAL,
                             "Linux: engine event loop %d consecutive fatal errors, stopping engine",
                             eng_consecutive_err);
            __atomic_store_n(&s->running, 0, __ATOMIC_RELAXED);   /* 让上层感知，杜绝半死状态 */
            break;
        }
        eng_consecutive_err = 0;
        nl_px_pool_reap(eng->up_pool, pr_pool_now_ms());   // 每轮回收空闲超时上游连接
        // P7: 空闲连接扫描回收（slowloris 防护）：扫描全部 slot，回收超时连接
        {
            int64_t now_ms = pr_pool_now_ms();
            if (now_ms - last_scan_ms >= 1000) {   // 每秒扫一次，降低开销
                last_scan_ms = now_ms;
                for (int si = 0; si < eng->cap; si++) {
                    if (!(eng->pr_state[si] & PR_ST_ACTIVE)) continue;
                    if (eng->pr_state[si] & PR_ST_TLS) continue;   // 隧道自管超时
                    /* 第206轮：WS 帧阶段豁免 HTTP 慢速头空闲回收 —— 长连接语义
                     * 由应用层 PING/PONG 与 EOF 管理（半开连接随写错误回收）。 */
                    if (eng->pr_phase[si] == PR_PHASE_WS) continue;
                    /* 6i：事件中继槽 —— 无进展 WANT 余量每秒重试（防 WANT
                     * 水平触发忙等的兜底推进），60s 无进展即整体关闭。 */
                    if (eng->pr_phase[si] == PR_PHASE_TLS_RELAY) {
                        int64_t ts = eng->pr_last_active_ms[si];
                        if (ts <= 0 || (now_ms - ts) >= 60000)
                            pr_tls_relay_close(eng, si);
                        else if (eng->pr_tls_h2ev && eng->pr_tls_h2ev[si])
                            (void)pr_tls_h2_step(eng, si);   /* 7b */
                        else
                            (void)pr_tls_relay_step(eng, si);
                        continue;
                    }
                    /* 第132轮：上游非阻塞建连超时（5s，粒度受 1s 扫描周期约束）。
                     * 第133轮：域名解析阶段共用同一 5s 预算（自请求分发起算）。 */
                    if (eng->pr_phase[si] == PR_PHASE_PROXY_SEND ||
                        eng->pr_phase[si] == PR_PHASE_CONNECT_REPLY ||
                        eng->pr_phase[si] == PR_PHASE_CONNECT_TAIL ||
                        eng->pr_phase[si] == PR_PHASE_PROXY_CONNECTING ||
                        eng->pr_phase[si] == PR_PHASE_CONNECT_CONNECTING ||
                        eng->pr_phase[si] == PR_PHASE_PROXY_RESOLVING ||
                        eng->pr_phase[si] == PR_PHASE_CONNECT_RESOLVING) {
                        int64_t ts = eng->pr_last_active_ms[si];
                        if (ts <= 0 || (now_ms - ts) >= PR_CONNECT_TIMEOUT_MS)
                            pr_proxy_fail(eng, si, eng->pr_phase[si] != PR_PHASE_CONNECT_REPLY &&
                                                    eng->pr_phase[si] != PR_PHASE_CONNECT_TAIL);
                        continue;
                    }
                    int64_t last = eng->pr_last_active_ms[si];
                    if (last <= 0 || (now_ms - last) >= idle_ms) {
                        int cfd = eng->pr_fd_client[si];
                        int ufd = eng->pr_fd_upstream[si];
                        if (ufd > 0) {
                            int poolable = (eng->pr_up[si].up_parse == PR_UP_DONE &&
                                            eng->pr_up_key && eng->pr_up_key[si] &&
                                            eng->pr_up_key[si][0] && eng->up_pool);
                            if (poolable) {
                                /* 同 pr_conn_release_up：归池前摘 epoll 防忙等 */
                                epoll_ctl(eng->epfd, EPOLL_CTL_DEL, ufd, NULL);
                                nl_px_pool_put(eng->up_pool, eng->pr_up_key[si], ufd);
                            } else {
                                epoll_ctl(eng->epfd, EPOLL_CTL_DEL, ufd, NULL);
                                close(ufd);
                            }
                        }
                        epoll_ctl(eng->epfd, EPOLL_CTL_DEL, cfd, NULL);
                        close(cfd);
                        pr_free_slot(eng, si);
                    }
                }
            }
        }
        // 第188轮：缩容退役 —— 停止 accept（摘除 listen fd），排空剩余连接后退出。
        // 槽位下限为 1，engine 0 永不退役，故这里不必判断是否为 server->sock。
        if (__atomic_load_n(&eng->retire, __ATOMIC_ACQUIRE)) {
            if (retire_since == 0) retire_since = pr_pool_now_ms();
            if (lfd_open) {
                // 关闭前先把 backlog 里已排队的连接收进来，避免 RST 掉未 accept 的连接
                pr_engine_accept_all(eng, listen_fd);
                epoll_ctl(eng->epfd, EPOLL_CTL_DEL, listen_fd, NULL);
                if (listen_fd != s->sock) close(listen_fd);   // engine 0 的 listen fd 归 stop 关
                lfd_open = 0;
                eng->sock = -1;
            }
            int left = __atomic_load_n(&eng->count, __ATOMIC_RELAXED);
            if (left == 0) break;                                       // 已排空，安全退出
            if (pr_pool_now_ms() - retire_since >= NL_ENGINE_DRAIN_MS) break;  // 排空超时兜底
        }
        for (int i = 0; i < n; i++) {
            uint64_t ufull = events[i].data.u64;
            uint32_t ud = (uint32_t)ufull;
            int ev_zfd = (int)(ufull >> 32);   /* 注册时编码进高 32 位的原始 fd */
            if (ud == 0xFFFFFFFFu) {
                // accept 客户端连接：排空 backlog（每轮只 accept 一个时，
                // 突发建连下 accept 消费速度跟不上，QPS 被建连开销锁死）
                if (lfd_open) pr_engine_accept_all(eng, listen_fd);
                continue;
            }
            if (ud == 0xFFFFFFFEu) {
                // TLS 隧道线程/域名解析线程完成唤醒：排空管道并回收完成槽位
                char tmp[64];
                while (read(eng->wake_pipe[0], tmp, sizeof(tmp)) > 0) { }
                pr_dns_process_done(eng);   /* 第133轮：应用域名解析结果（过期结果丢弃） */
                for (int ti = 0; ti < eng->cap; ti++) {
                    if (!__atomic_load_n(&eng->pr_tls_done[ti], __ATOMIC_ACQUIRE)) continue;
                    __atomic_store_n(&eng->pr_tls_done[ti], 0, __ATOMIC_RELEASE);
                    // fd 已由隧道线程关闭并置 -1/0；这里仅兜底摘除与回收
                    if (eng->pr_fd_client[ti] >= 0) {
                        epoll_ctl(eng->epfd, EPOLL_CTL_DEL, eng->pr_fd_client[ti], NULL);
                        close(eng->pr_fd_client[ti]);
                    }
                    if (eng->pr_fd_upstream[ti] > 0) {
                        epoll_ctl(eng->epfd, EPOLL_CTL_DEL, eng->pr_fd_upstream[ti], NULL);
                        close(eng->pr_fd_upstream[ti]);
                    }
                    pr_free_slot(eng, ti);
                }
                continue;
            }
            int idx = (int)(ud & 0x3FFFFFFFu);
            int is_up = (ud >> 30) & 1;
            if (idx < 0 || idx >= eng->cap) continue;
            if (!eng->pr_state[idx]) {
                /* 兜底（P0）：state=0 但事件仍到 —— 该 fd 的 epoll 注册未随槽位
                 * 释放摘除（任何漏摘路径）。事件 data.u64 高 32 位携带注册时的
                 * 原始 fd，据此回收，防水平触发 RDHUP 忙等死循环、accept 饿死：
                 *   1) fd 号码已被本引擎活跃槽位复用 → 属新连接注册，跳过；
                 *   2) epoll_ctl(DEL) 成功才 close —— fd 已关闭时内核自动摘除、
                 *      DEL 返回 ENOENT，不会误关号码复用后的他人 fd。 */
                if (ev_zfd >= 0) {
                    int reused = 0;
                    for (int si = 0; si < eng->cap; si++) {
                        if (!eng->pr_state[si]) continue;
                        /* 双字段都查：旧 fd 号码可能被新连接用作客户端或上游任一侧 */
                        if (eng->pr_fd_client[si] == ev_zfd ||
                            eng->pr_fd_upstream[si] == ev_zfd) { reused = 1; break; }
                    }
                    if (!reused && epoll_ctl(eng->epfd, EPOLL_CTL_DEL, ev_zfd, NULL) == 0)
                        close(ev_zfd);
                }
                continue;
            }
            if (eng->pr_state[idx] & PR_ST_TLS) continue;   // 已移交隧道，忽略迟到事件
            int first = eng->pr_phase[idx];
            if (first == PR_PHASE_PROXY_SEND || first == PR_PHASE_CONNECT_REPLY || first == PR_PHASE_CONNECT_TAIL) {
                if (is_up == (first != PR_PHASE_CONNECT_REPLY)) {
                    if (events[i].events & (EPOLLHUP | EPOLLERR)) pr_proxy_fail(eng, idx, first == PR_PHASE_PROXY_SEND);
                    else if (events[i].events & EPOLLOUT) pr_first_write(eng, idx, is_up, 1);
                }
                continue;
            }
            /* 第132轮：CONNECTING 阶段单独处理（上游 connect 失败事件常带
             * EPOLLERR/HUP，需回 502 而不是走下方静默断开分支）。
             * 第133轮：RESOLVING 阶段同走该分支（期间仅监听客户端 RDHUP）。 */
            if (eng->pr_phase[idx] == PR_PHASE_PROXY_CONNECTING ||
                eng->pr_phase[idx] == PR_PHASE_CONNECT_CONNECTING ||
                eng->pr_phase[idx] == PR_PHASE_PROXY_RESOLVING ||
                eng->pr_phase[idx] == PR_PHASE_CONNECT_RESOLVING) {
                pr_connect_event(eng, idx, is_up, events[i].events);
                continue;
            }
            /* 第234轮：TLS 握手阶段（引擎事件循环驱动，未移交隧道线程） */
            if (eng->pr_phase[idx] == PR_PHASE_TLS_HS) {
                pr_tls_hs_event_linux(eng, idx, is_up, events[i].events);
                continue;
            }
            /* 6i：TLS 中继事件化阶段（引擎自持双 fd，任一侧事件都推进） */
            if (eng->pr_phase[idx] == PR_PHASE_TLS_RELAY) {
                if (eng->pr_tls_h2ev && eng->pr_tls_h2ev[idx])
                    (void)pr_tls_h2_step(eng, idx);   /* 7b：h2 步进出 */
                else if (events[i].events & (EPOLLHUP | EPOLLERR))
                    pr_tls_relay_close(eng, idx);
                else
                    (void)pr_tls_relay_step(eng, idx);
                continue;
            }
            /* 10c：WS 101 异步发送阶段 —— 等待可写续发，不读取下一请求。 */
            if (!is_up && eng->pr_phase[idx] == PR_PHASE_WS_UPGRADE) {
                if (events[i].events & (EPOLLHUP | EPOLLERR)) {
                    pr_conn_close(eng, idx);
                    continue;
                }
                if (events[i].events & EPOLLOUT) {
                    int fr = pr_flush_local_out(eng, idx);
                    if (fr < 0) { pr_conn_close(eng, idx); continue; }
                    if (fr > 0) pr_ws_begin(eng, idx);
                    else pr_ws_wait_write_only(eng, idx);
                }
                continue;
            }
            /* 10e：裸 TCP 路由 200 包装头异步续发阶段。 */
            if (eng->pr_phase[idx] == PR_PHASE_TCP_REPLY) {
                if (events[i].events & (EPOLLHUP | EPOLLERR)) {
                    pr_conn_close(eng, idx);
                    continue;
                }
                if (!is_up && (events[i].events & EPOLLOUT)) {
                    int r = pr_tcp_reply_try(eng, idx);
                    if (r < 0) pr_conn_close(eng, idx);
                    else if (r > 0) pr_tcp_hdr_done(eng, idx);
                }
                continue;
            }
            /* 11a：解析错误响应异步发送阶段；发完后优雅关闭并回收槽位。 */
            if (eng->pr_phase[idx] == PR_PHASE_ERROR_OUT) {
                if (events[i].events & (EPOLLHUP | EPOLLERR)) {
                    pr_conn_close(eng, idx);
                    continue;
                }
                if (!is_up && (events[i].events & EPOLLOUT)) {
                    int fr = pr_flush_local_out(eng, idx);
                    if (fr < 0) {
                        pr_conn_close(eng, idx);
                    } else if (fr > 0) {
                        int cfd = eng->pr_fd_client[idx];
                        nl_filesrv_close_graceful(cfd);
                        pr_free_slot(eng, idx);
                    } else {
                        struct epoll_event ev;
                        memset(&ev, 0, sizeof(ev));
                        ev.events = EPOLLOUT;
                        ev.data.u64 = pr_ev_pack(idx, 0, eng->pr_fd_client[idx]);
                        (void)epoll_ctl(eng->epfd, EPOLL_CTL_MOD,
                                        eng->pr_fd_client[idx], &ev);
                    }
                }
                continue;
            }

            if (events[i].events & (EPOLLHUP | EPOLLERR)) {
                /* 第204轮：无论事件来自客户端还是上游，两个 fd 都必须摘除并
                 * 关闭 —— 旧代码 is_up=1 时客户端 fd 既不 close 也不 DEL，
                 * fd 泄漏累积到 EMFILE 后 accept 永久失败（缺陷3 死锁）。 */
                int hup_u = eng->pr_fd_upstream[idx];
                int hup_c = eng->pr_fd_client[idx];
                if (hup_u > 0) close(hup_u);
                if (hup_c >= 0) close(hup_c);
                pr_free_slot(eng, idx);
                continue;
            }

            if (!is_up) {
                // 客户端可写：补发上游→客户端方向未发完的余量（客户端写慢导致 send EAGAIN）
                if (events[i].events & EPOLLOUT) {
                    int* remain = eng->pr_remain;
                    int werr = 0;

                    // 第206轮：WS 出帧余量补发（pr_up_buf+pr_remain 复用，见
                    // pr_ws_send_impl）；排空后摘 EPOLLOUT 防可写忙等。
                    if (eng->pr_phase[idx] == PR_PHASE_WS) {
                        while (remain[idx] > 0) {
                            ssize_t w = send(eng->pr_fd_client[idx], eng->pr_up_buf[idx],
                                             (size_t)remain[idx], MSG_NOSIGNAL);
                            if (w < 0) {
                                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                                werr = 1;
                                break;
                            }
                            if (w == 0) break;
                            if (w < remain[idx])
                                memmove(eng->pr_up_buf[idx], eng->pr_up_buf[idx] + w,
                                        (size_t)(remain[idx] - w));
                            remain[idx] -= (int)w;
                        }
                        if (werr) { pr_conn_close(eng, idx); continue; }
                        if (remain[idx] == 0) {   /* 排空：摘 EPOLLOUT 防忙等 */
                            struct epoll_event ouv;
                            memset(&ouv, 0, sizeof(ouv));
                            ouv.events = EPOLLIN | EPOLLRDHUP;
                            ouv.data.u64 = pr_ev_pack(idx, 0, eng->pr_fd_client[idx]);
                            epoll_ctl(eng->epfd, EPOLL_CTL_MOD, eng->pr_fd_client[idx], &ouv);
                            eng->pr_state[idx] &= (uint8_t)~PR_ST_EPOUT;   /* 第211轮 */
                        }
                        continue;
                    }

                    // P3: 本地路由 body 流式推进（pr_role == LOCAL && pr_phase == SERVE_FILE）
                    if (eng->pr_role[idx] == PR_ROLE_LOCAL && eng->pr_phase[idx] == PR_PHASE_SERVE_FILE) {
                        // 仅 outbuf 排空后才拉下一块（上一块 EAGAIN 部分发送时先补发，防覆写未发数据）
                        if (eng->pr_out_off[idx] >= eng->pr_out_len[idx]) {
                            int nc = pr_body_next_chunk(eng, idx);
                            if (nc < 0) {
                                // 拉块失败（sendfile 硬错误/realloc 失败）：关闭
                                pr_conn_close(eng, idx);
                                continue;
                            }
                        }
                        // flush outbuf（SENDFILE 模式下 outbuf 为空，直接返回 1）
                        int fr = pr_flush_local_out(eng, idx);
                        if (fr > 0) {
                            // 该块已发完，判断是否还有剩余
                            if (eng->pr_body_remain[idx] > 0) {
                                // 还有剩余：等下次 EPOLLOUT 继续（已注册）
                                continue;
                            }
                            // 全部读完：按状态机复用/排空/关闭（统一收尾，
                            // 修复缺陷2 —— 流式响应完成后状态残留导致下一请求 400）
                            if (pr_conn_finish(eng, idx) && eng->pr_hdr_len[idx] > 0)
                                pr_parse_dispatch(eng, idx);
                            continue;
                        }
                        if (fr == 0) {
                            // EAGAIN：已注册 EPOLLOUT，等下次事件
                            continue;
                        }
                        // fr == -1：错误，关闭
                        pr_conn_close(eng, idx);
                        continue;
                    }

                    // P3: 本地路由 outbuf 补发（pr_role == LOCAL && pr_phase == SERVE_OUT）
                    if (eng->pr_role[idx] == PR_ROLE_LOCAL && eng->pr_phase[idx] == PR_PHASE_SERVE_OUT) {
                        int fr = pr_flush_local_out(eng, idx);
                        if (fr > 0) {
                            // outbuf 全部发出
                            if (eng->pr_body_remain[idx] > 0) {
                                // 还有 body 剩余（BODY_MEM/BODY_FILE）：进入 SERVE_FILE 阶段分块流式
                                eng->pr_phase[idx] = PR_PHASE_SERVE_FILE;
                                continue;
                            }
                            // 无 body 或已读完：按状态机复用/排空/关闭
                            if (pr_conn_finish(eng, idx) && eng->pr_hdr_len[idx] > 0)
                                pr_parse_dispatch(eng, idx);
                            continue;
                        }
                        if (fr == 0) {
                            // EAGAIN：仍写满，保持 EPOLLOUT 等下次
                            continue;
                        }
                        // fr == -1：写错误，关闭
                        pr_conn_close(eng, idx);
                        continue;
                    }

                    // P1 原有 proxy 路径：补发上游→客户端方向的余量
                    if (eng->pr_role[idx] == PR_ROLE_PROXY) {
                    while (remain && remain[idx] > 0) {
                        ssize_t w = send(eng->pr_fd_client[idx], eng->pr_up_buf[idx], (size_t)remain[idx], MSG_NOSIGNAL);
                        if (w < 0) {
                            if (errno == EAGAIN || errno == EWOULDBLOCK) break;  // 仍写满，保持 EPOLLOUT
                            werr = 1; break;
                        }
                        if (w == 0) break;
                        // 若只发了 w 字节，剩余前移消除空洞（下次 send 从 buf[0] 发新数据）
                        if (w > 0 && w < remain[idx])
                            memmove(eng->pr_up_buf[idx], eng->pr_up_buf[idx] + w, (size_t)(remain[idx] - w));
                        remain[idx] -= (int)w;
                    }
                    if (werr) {
                        // 写错误：连接不可用，关闭两端
                        pr_conn_close(eng, idx);
                        continue;
                    }
                    if (remain[idx] == 0) {
                        // 余量排空：恢复客户端 fd 仅注册可读
                        struct epoll_event rvev;
                        memset(&rvev, 0, sizeof(rvev));
                        rvev.events = EPOLLIN | EPOLLRDHUP;
                        rvev.data.u64 = pr_ev_pack(idx, 0, eng->pr_fd_client[idx]);
                        epoll_ctl(eng->epfd, EPOLL_CTL_MOD, eng->pr_fd_client[idx], &rvev);
                        eng->pr_state[idx] &= (uint8_t)~PR_ST_EPOUT;   /* 第211轮 */
                        // 排空后立即做完成判定：按状态机决定客户端连接复用/关闭
                        //（上游响应 keep-alive 透传给客户端时连接不再被单向关闭，
                        // 修复缺陷1 的"头与行为不一致"）
                        if (eng->pr_up[idx].up_parse == PR_UP_DONE) {
                            if (pr_conn_finish(eng, idx) && eng->pr_hdr_len[idx] > 0)
                                pr_parse_dispatch(eng, idx);
                            continue;
                        }
                    }
                    } // end if (PR_ROLE_PROXY)
                    // 本轮若同时有 EPOLLIN，继续走下面收请求逻辑；否则等下次事件
                    if (eng->pr_role[idx] == PR_ROLE_PROXY &&
                        !(events[i].events & (EPOLLIN | EPOLLRDHUP))) continue;
                }
                // 已建立上游连接（后续 body / 101 升级隧道）：必须先直达转发。
                // 注意：不能先 recv 到 hbuf 再走 pump —— pump 会再次 recv，
                // 非阻塞 socket 返回 EAGAIN 时，刚读到的字节会被直接丢弃。
                if (eng->pr_fd_upstream[idx] > 0) {
                    int rc = pr_pump_once(eng, idx, eng->pr_fd_client[idx],
                                          eng->pr_fd_upstream[idx],
                                          eng->pr_hbuf[idx], 8192, 0);
                    /* 第205轮 CONNECT 隧道：客户端 EOF/错误同样整体关闭 ——
                     * 隧道任一侧结束即关双端回收槽位（普通 proxy body 转发的
                     * rc==0 语义保持不变：等上游响应，不在此关闭）。 */
                    if (rc < 0 ||
                        (rc == 0 && eng->pr_phase[idx] == PR_PHASE_CONNECT_TUNNEL)) {
                        if (eng->pr_fd_upstream[idx] > 0) close(eng->pr_fd_upstream[idx]);
                        epoll_ctl(eng->epfd, EPOLL_CTL_DEL, eng->pr_fd_client[idx], NULL);
                        close(eng->pr_fd_client[idx]);
                        pr_free_slot(eng, idx);
                    }
                    continue;
                }
                // 客户端侧：收请求
                // P2: 本地路由处于 SERVE_OUT/SERVE_FILE 阶段时，不再读请求（请求已处理完）
                if (eng->pr_role[idx] == PR_ROLE_LOCAL &&
                    (eng->pr_phase[idx] == PR_PHASE_SERVE_OUT ||
                     eng->pr_phase[idx] == PR_PHASE_SERVE_FILE))
                    continue;
                /* 第204轮：请求 body 消费阶段 —— 响应已发完，按 Content-Length
                 * 丢弃余量（本地路由 body 无人读）。收完后按 keep-alive 复用或
                 * 关闭；ka=0 也先收完再关，避免带未读数据 close 触发 RST 冲掉
                 * 客户端已收响应。 */
                if (eng->pr_phase[idx] == PR_PHASE_DRAIN_REQ) {
                    char dt[4096];
                    int dead = 0;
                    while (eng->pr_req_drain && eng->pr_req_drain[idx] > 0) {
                        size_t want = (size_t)eng->pr_req_drain[idx];
                        if (want > sizeof(dt)) want = sizeof(dt);
                        ssize_t dn = recv(eng->pr_fd_client[idx], dt, want, 0);
                        if (dn < 0) {
                            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                            dead = 1; break;
                        }
                        if (dn == 0) { dead = 1; break; }
                        eng->pr_req_drain[idx] -= dn;
                        eng->pr_last_active_ms[idx] = pr_pool_now_ms();
                    }
                    if (dead) { pr_conn_close(eng, idx); continue; }
                    if (eng->pr_req_drain && eng->pr_req_drain[idx] > 0) continue;  /* 未收齐等事件 */
                    if (pr_conn_finish(eng, idx) && eng->pr_hdr_len[idx] > 0)
                        pr_parse_dispatch(eng, idx);
                    continue;
                }
                /* 第206轮：WS 帧阶段 —— 脱离 HTTP 解析，按帧头累积/派发；
                 * 槽位被回调关闭时 pr_ws_on_read 返回 -1，直接进入下一轮事件。 */
                if (eng->pr_phase[idx] == PR_PHASE_WS) {
                    (void)pr_ws_on_read(eng, idx);
                    continue;
                }
                char*  hbuf = eng->pr_hbuf[idx];
                int*   hlen = &eng->pr_hdr_len[idx];
                if (!hbuf) {
                    /* 首次收到数据才分配 8KB 首包缓冲（懒分配） */
                    hbuf = (char*)malloc(8193);
                    if (!hbuf) {
                        nl_log(NL_LOG_ERROR,
                               "Linux: request buffer allocation failed (slot %d, fd %d)",
                               idx, eng->pr_fd_client[idx]);
                        pr_conn_close(eng, idx);
                        continue;
                    }
                    eng->pr_hbuf[idx] = hbuf;
                    *hlen = 0;
                }
                // 每连接 8KB 首包缓冲；上限 8KB 足够覆盖绝大多数首行+部分头
                int maxsz = 8192;
                ssize_t nread = recv(eng->pr_fd_client[idx], hbuf + *hlen,
                                      (size_t)(maxsz - *hlen), 0);
                if (nread <= 0) {
                    if (nread < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                    /* 关闭原因日志：半截请求（缓冲有残留）→ 半开警报；
                     * 从未收到完整请求 → 空连接警报；正常 keep-alive 结束不打。 */
                    if (*hlen > 0) {
                        nl_filesrv_log_half_open(eng->pr_fd_client[idx], (size_t)*hlen);
                    } else if (!(eng->pr_state[idx] & PR_ST_SEEN)) {
                        nl_filesrv_log_empty(eng->pr_fd_client[idx]);
                    }
                    pr_conn_close(eng, idx);
                    continue;
                }
                *hlen += (int)nread;
                hbuf[*hlen] = '\0';  // 始终 null 终止，安全做字符串操作
                eng->pr_last_active_ms[idx] = pr_pool_now_ms();  // P7: 刷新空闲时间戳

                // 第204轮：请求头解析与路由分发抽为独立函数（keep-alive 复用 /
                // drain 完成后的管道化残留也会主动调入处理，无需等待新事件）
                pr_parse_dispatch(eng, idx);
                continue;
                /* 第204轮：反代分发（头完整性检查 / h2c 升级 / 上游连接与首包
                 * 转发）已并入 pr_parse_dispatch，此处不再重复。 */
            }

            // 上游侧：读响应 → 写客户端（该方向旁路喂 framing 解析器）
            // 第205轮内存优化：pr_up_buf 按需分配 —— 首次收到上游数据前才 malloc 64KB
            if (!eng->pr_up_buf[idx])
                eng->pr_up_buf[idx] = (char*)malloc(PR_PROXY_BUF_SZ);
            if (!eng->pr_up_buf[idx]) {   // 分配失败：直接关闭回收
                nl_log(NL_LOG_ERROR,
                       "Linux: upstream buffer allocation failed (slot %d, fd %d)",
                       idx, eng->pr_fd_upstream[idx]);
                if (eng->pr_fd_upstream[idx] > 0) close(eng->pr_fd_upstream[idx]);
                epoll_ctl(eng->epfd, EPOLL_CTL_DEL, eng->pr_fd_client[idx], NULL);
                close(eng->pr_fd_client[idx]);
                pr_free_slot(eng, idx);
                continue;
            }
            /* TCP 裸透传路由（分发时 up_key 置空是其标记；HTTPS 也置空，但已
             * 移交隧道线程、引擎收不到其上游事件）：上游回的是原始字节而非
             * HTTP 响应，喂给 framing 解析器会被当非法响应回 502、裸字节直
             *达客户端则触发 HTTP/0.9 拒收。首个数据块前补一个最小 HTTP 响应
             * 头（Connection: close，上游 EOF 即响应结束——TCP 流无长度信息），
             * 其后字节原样转发。 */
            int is_tcp_up = eng->pr_up_key[idx] && eng->pr_up_key[idx][0] == '\0';
            if (is_tcp_up && !(eng->pr_state[idx] & PR_ST_TCP_HDR)) {
                static const char th[] = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n";
                int cfd = eng->pr_fd_client[idx];
                if (!eng->pr_outbuf[idx]) eng->pr_outbuf[idx] = (char*)malloc(8192);
                if (!eng->pr_outbuf[idx]) {
                    int ufd = eng->pr_fd_upstream[idx];
                    if (ufd > 0) close(ufd);
                    close(cfd);
                    pr_free_slot(eng, idx);
                    continue;
                }
                memcpy(eng->pr_outbuf[idx], th, sizeof(th) - 1);
                eng->pr_out_len[idx] = (int)(sizeof(th) - 1);
                eng->pr_out_off[idx] = 0;
                eng->pr_phase[idx] = PR_PHASE_TCP_REPLY;
                pr_acc_status(eng, idx, 200);
                struct epoll_event uev;   /* 暂停上游读关注，等包装头发完再恢复 */
                memset(&uev, 0, sizeof(uev));
                uev.events = 0;
                uev.data.u64 = pr_ev_pack(idx, 1, eng->pr_fd_upstream[idx]);
                (void)epoll_ctl(eng->epfd, EPOLL_CTL_MOD, eng->pr_fd_upstream[idx], &uev);
                int r = pr_tcp_reply_try(eng, idx);
                if (r < 0) {
                    int ufd = eng->pr_fd_upstream[idx];
                    if (ufd > 0) close(ufd);
                    close(cfd);
                    pr_free_slot(eng, idx);
                    continue;
                }
                if (r == 0) {
                    struct epoll_event cev;
                    memset(&cev, 0, sizeof(cev));
                    cev.events = EPOLLOUT;
                    cev.data.u64 = pr_ev_pack(idx, 0, cfd);
                    (void)epoll_ctl(eng->epfd, EPOLL_CTL_MOD, cfd, &cev);
                    eng->pr_state[idx] |= PR_ST_EPOUT;
                    continue;
                }
                pr_tcp_hdr_done(eng, idx);
            }
            int rc = pr_pump_once(eng, idx, eng->pr_fd_upstream[idx], eng->pr_fd_client[idx], eng->pr_up_buf[idx], PR_PROXY_BUF_SZ, is_tcp_up ? 0 : 1);
            if (rc == 0 || rc < 0) {
                // 上游 EOF / 错误：连接已不可复用，关闭两端
                if (rc == 0) eng->pr_state[idx] |= PR_ST_UP_EOF;
                int ufd = eng->pr_fd_upstream[idx];
                int cfd = eng->pr_fd_client[idx];
                close(ufd); close(cfd);
                pr_free_slot(eng, idx);
                continue;
            }
            // 客户端写慢（send EAGAIN）导致仍有未发完的响应余量：
            // 给客户端 fd 补注册 EPOLLOUT，等可写事件唤醒补发（保留 EPOLLIN，避免破坏收请求）
            if (rc == 1 && eng->pr_remain[idx] > 0) {
                struct epoll_event wev;
                memset(&wev, 0, sizeof(wev));
                wev.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
                wev.data.u64 = pr_ev_pack(idx, 0, eng->pr_fd_client[idx]);   // 客户端侧（低32位 0x40000000 为 0）
                epoll_ctl(eng->epfd, EPOLL_CTL_MOD, eng->pr_fd_client[idx], &wev);
                eng->pr_state[idx] |= PR_ST_EPOUT;   /* 第211轮：keep 据此按需摘除 */
            }
            // 响应 framing 判定完成且已全部转发客户端 → 按状态机决定客户端
            // 连接复用/关闭（上游归池由 pr_conn_release_up 统一处理；修复缺陷1：
            // 上游响应 keep-alive 透传给客户端时连接不再被单向关闭）
            if (eng->pr_up[idx].up_parse == PR_UP_DONE && eng->pr_remain[idx] == 0) {
                if (pr_conn_finish(eng, idx) && eng->pr_hdr_len[idx] > 0)
                    pr_parse_dispatch(eng, idx);
            }
        }
        /* 第104轮阶段二：本批事件全部处理完的安全点——迁移源导出 / 目标导入。
         * 此刻同批迟到事件已消费完，P0 兜底对已 DEL 的 fd 返回 ENOENT 不 close
         * （fd 仍由目标实例持有），不存在误关窗口。 */
        if (__atomic_load_n(&eng->mig_to, __ATOMIC_ACQUIRE) >= 0)
            pr_mig_src_flush(eng);
        if (eng->mig_ring_inited && nl_ring_size(&eng->mig_ring) > 0)
            pr_mig_dst_drain(eng);
    }

    /* 第104轮阶段二：退出时清空待导入批次（项未导入，关闭 fd 防泄漏），
     * 再销毁无锁批次环。 */
    if (eng->mig_ring_inited) {
        void* mp = NULL;
        while (nl_ring_pop(&eng->mig_ring, &mp) == NL_RING_OK) {
            pr_mig_batch_t* b = (pr_mig_batch_t*)mp;
            if (!b) continue;
            pr_mig_item_t* mi = b->head;
            while (mi) {
                pr_mig_item_t* nx = mi->next;
                pr_mig_item_drop(mi);
                mi = nx;
            }
            free(b);
        }
        nl_ring_destroy(&eng->mig_ring);
        eng->mig_ring_inited = 0;
    }

    /* TLS/H2 隧道：先 shutdown 双方 fd 并等线程结束，再回收槽位；
     * 必须在“清理所有活动连接”之前执行（否则 state 已清零，找不到 TLS 槽）。 */
    if (__atomic_load_n(&eng->pr_tls_threads, __ATOMIC_ACQUIRE) > 0) {
        for (int i = 0; i < eng->cap; i++) {
            if (!(eng->pr_state[i] & PR_ST_TLS)) continue;
            if (eng->pr_fd_client[i] >= 0) shutdown(eng->pr_fd_client[i], SHUT_RDWR);
            if (eng->pr_fd_upstream[i] > 0) shutdown(eng->pr_fd_upstream[i], SHUT_RDWR);
        }
        for (int w = 0; w < 1000 &&
             __atomic_load_n(&eng->pr_tls_threads, __ATOMIC_ACQUIRE) > 0; w++)
            usleep(10000);
    }

    /* 第234轮：事件循环中未完成握手的 TLS 会话（无隧道线程，直接释放） */
    if (eng->pr_tls_nb) {
        nl_px_tls_api nbapi;
        int has_api = nl_px_tls_contract_get(&nbapi);
        for (int i = 0; i < eng->cap; i++) {
            if (!eng->pr_tls_nb[i]) continue;
            if (has_api && nbapi.conn_free) nbapi.conn_free(eng->pr_tls_nb[i]);
            eng->pr_tls_nb[i] = NULL;
        }
    }
    // 清理所有活动连接
    for (int i = 0; i < eng->cap; i++) {
        /* 6i：事件中继槽的 fd 由引擎自持（非隧道线程），退出时照常 close；
         * 会话已在上方 pr_tls_nb 清理段释放，这里只收 fd 与待写缓冲。 */
        if (eng->pr_tls_pend && eng->pr_tls_pend[i]) {
            free(eng->pr_tls_pend[i]);
            eng->pr_tls_pend[i] = NULL;
        }
        /* 7b：h2 事件会话随槽位释放（fd/tls_conn 由本段与 nb 清理段处理） */
        if (eng->pr_tls_h2ev && eng->pr_tls_h2ev[i]) {
            nl_px_h2u_ev_destroy(eng->pr_tls_h2ev[i]);
            eng->pr_tls_h2ev[i] = NULL;
        }
        if (eng->pr_state[i] & PR_ST_ACTIVE) {
            if (eng->pr_state[i] & PR_ST_TLS) {
                /* fd 由隧道线程关闭，这里只清槽位，避免 close 已关闭/复用的 fd */
                eng->pr_fd_client[i] = -1;
                eng->pr_fd_upstream[i] = 0;
            } else {
                if (eng->pr_fd_client[i] > 0) close(eng->pr_fd_client[i]);
                if (eng->pr_fd_upstream[i] > 0) close(eng->pr_fd_upstream[i]);
            }
            eng->pr_state[i] = 0;
        }
        if (eng->pr_hbuf[i])     free(eng->pr_hbuf[i]);
        if (eng->pr_hbuf_out[i]) free(eng->pr_hbuf_out[i]);
        if (eng->pr_up_buf[i])   free(eng->pr_up_buf[i]);
        if (eng->pr_up_key && eng->pr_up_key[i]) free(eng->pr_up_key[i]);
        // P2/P3: 本地响应缓冲 + 文件句柄（BODY_MEM 指向 route->content 不 free）
        if (eng->pr_outbuf[i])   free(eng->pr_outbuf[i]);
        if (eng->pr_body_src[i]) {
            if (eng->pr_body_kind[i] == PR_BODY_FILE)
                fclose((FILE*)eng->pr_body_src[i]);
        }
    }
    pr_dns_and_wake_close(eng);

    // 第188轮：listen fd 归属清理。engine 0 的 listen fd == server->sock，由
    // nl_web_stop 统一关闭；其余实例此前从未关闭（fd 泄漏），现由本线程关闭。
    if (lfd_open && listen_fd >= 0 && listen_fd != s->sock) {
        epoll_ctl(eng->epfd, EPOLL_CTL_DEL, listen_fd, NULL);
        close(listen_fd);
        lfd_open = 0;
    }
    eng->sock = -1;
    // 销毁上游连接池（关闭全部空闲上游连接）
    if (eng->up_pool) { nl_px_pool_destroy(eng->up_pool); free(eng->up_pool); eng->up_pool = NULL; }
    close(eng->epfd);
    eng->epfd = -1;
    free(eng->pr_fd_client);   free(eng->pr_fd_upstream);   free(eng->pr_route_idx);
    free(eng->pr_route_ptr);
    free(eng->pr_peer_ip);
    free(eng->pr_state);       free(eng->pr_hbuf);          free(eng->pr_hbuf_out);
    free(eng->pr_acc);         free(eng->pr_acc_st);
    free(eng->pr_up_buf);
    free(eng->pr_hdr_len);     free(eng->pr_remain);        free(eng->free);
    free(eng->pr_up);
    free(eng->pr_up_key);
    // P2: 全异步输出数组
    free(eng->pr_role);        free(eng->pr_phase);       free(eng->pr_outbuf);
    free(eng->pr_out_len);    free(eng->pr_out_off);      free(eng->pr_body_src);
    free(eng->pr_body_remain); free(eng->pr_body_kind);
    free(eng->pr_body_offset); free(eng->pr_use_chunked);   /* P10 遗漏补释放（P12 ASan 发现） */
    free(eng->pr_req_drain);
    free(eng->pr_last_active_ms);
    free(eng->pr_tls_done);    eng->pr_tls_done = NULL;
    free(eng->pr_tls_nb);      eng->pr_tls_nb = NULL;
    if (eng->pr_tls_pend) {
        for (int i = 0; i < eng->cap; i++)
            if (eng->pr_tls_pend[i]) free(eng->pr_tls_pend[i]);
        free(eng->pr_tls_pend);
    }
    eng->pr_tls_pend = NULL;
    free(eng->pr_tls_pend_len); eng->pr_tls_pend_len = NULL;
    free(eng->pr_tls_pend_off); eng->pr_tls_pend_off = NULL;
    if (eng->pr_tls_h2ev) {
        for (int i = 0; i < eng->cap; i++)
            if (eng->pr_tls_h2ev[i]) nl_px_h2u_ev_destroy(eng->pr_tls_h2ev[i]);
        free(eng->pr_tls_h2ev);
    }
    eng->pr_tls_h2ev = NULL;
    free(eng->pr_dns_req);     eng->pr_dns_req = NULL;
    if (eng->pr_tls_hdl) {
        int threads_left = __atomic_load_n(&eng->pr_tls_threads, __ATOMIC_ACQUIRE);
        for (int i = 0; i < eng->cap; i++) {
            pr_tls_owner_t* o = eng->pr_tls_hdl[i];
            if (!o) continue;
            if (threads_left <= 0) {
                nl_px_tls_owner_destroy(o);
            } else if (nl_px_tls_owner_orphan(o, &g_pr_tls_ops)) {
                nl_px_tls_owner_destroy(o);
            }
        }
        free(eng->pr_tls_hdl);
        eng->pr_tls_hdl = NULL;
    }
    eng->pr_fd_client = NULL;
    eng->pr_fd_upstream = NULL;
    eng->pr_route_idx = NULL;
    eng->pr_route_ptr = NULL;
    eng->pr_peer_ip = NULL;
    eng->pr_state = NULL;
    eng->pr_hbuf = NULL;
    eng->pr_acc = NULL;
    eng->pr_acc_st = NULL;
    eng->pr_hbuf_out = NULL;
    eng->pr_up_buf = NULL;
    eng->pr_hdr_len = NULL;
    eng->pr_remain = NULL;
    eng->free = NULL;
    eng->pr_up = NULL;
    eng->pr_up_key = NULL;
    // P2
    eng->pr_role = NULL;
    eng->pr_phase = NULL;
    eng->pr_outbuf = NULL;
    eng->pr_out_len = NULL;
    eng->pr_out_off = NULL;
    eng->pr_body_src = NULL;
    eng->pr_body_remain = NULL;
    eng->pr_body_kind = NULL;
    eng->pr_body_offset = NULL;
    eng->pr_use_chunked = NULL;
    eng->pr_req_drain = NULL;
    eng->pr_last_active_ms = NULL;
    __atomic_store_n(&eng->cap, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&eng->count, 0, __ATOMIC_RELAXED);
}

/* 处理一个完整请求：返回 1=已响应且连接可复用（fd 未关）、0=调用方须关闭、
 * -1=fd 已由内部关闭（TLS 隧道）。buffer 内为 received 字节的完整请求。 */
/* 代理双向透传缓冲：线程局部复用。原先每次代理请求 malloc/free 64KB，
 * 分配释放本身有 arena 锁与簿记开销（反代热路径每请求一次）；worker
 * 线程数有界，线程退出后由进程统一回收，不产生累积泄漏。 */
static __thread char* g_legacy_proxy_buf = NULL;
/* 归还线程局部缓冲（不真正释放，下次代理请求直接复用） */
static void nl_legacy_proxy_buf_release(char* p) { (void)p; }

static int nl_handle_request_once(nl_web_server_t* server, int client,
                                  char* buffer, size_t cap, size_t* plen) {
    size_t received = *plen;
    int req_ka = legacy_req_keepalive_buf(buffer, received);

    /* 取长补短：核心库旧路径原先用 sscanf 粗糙解析（无法提取请求头），
     * 此处改用与优化层一致的"首行三段 + 请求头"结构化解析，得到
     * method/path/version 及完整请求头，同时保留核心库特有的
     * 路由表/反代/静态文件优势。解析失败则返回 400。 */
    char method[16], path[4096], protocol[32];
    method[0] = path[0] = protocol[0] = '\0';
    size_t req_line_end_off = 0;   // 首行结束（含换行）在 buffer 中的偏移，供反代透传定位
    {
        char* line_end = memchr(buffer, '\n', (size_t)received);
        if (!line_end || line_end == buffer) {
            send_http_error(client, 400, "Bad Request");
            return 0;
        }
        req_line_end_off = (size_t)(line_end - buffer) + 1;
        /* 首行：METHOD SP PATH SP VERSION（公共层统一解析，不修改 buffer 字节） */
        if (nl_px_parse_request_line(buffer, req_line_end_off - 1,
                                     method, sizeof(method),
                                     path, sizeof(path),
                                     protocol, sizeof(protocol)) != 0) {
            send_http_error(client, 400, "Bad Request");
            return 0;
        }
    }

    /* 第192轮：RFC 3986 端点规范化（剥 query/fragment、percent-decode、
     * dot-segment 归一）。路由查找与本地响应用 norm_path；代理转发
     * （反代请求行 / TCP 透传）保留原始 path（含 query，字节原样）。
     * 第203轮：normalize 失败不再立即拒绝 —— 可能是目录端点的越根 ".."
     * （clamp 语义），先按字面查表；命中非 DIR 路由才按原规则 403/400。 */
    char norm_path[4096];
    int norm_ok = 1;
    int norm_uri_rc = NL_URI_OK;
    if (strcmp(path, "*") == 0) {
        norm_path[0] = '*';        /* OPTIONS *（RFC 7230 §7.1）：无路由，维持 404 */
        norm_path[1] = '\0';
    } else {
        norm_uri_rc = nl_uri_normalize(path, norm_path, sizeof(norm_path));
        if (norm_uri_rc != NL_URI_OK) {
            norm_ok = 0;
            /* 用原始 path 继续查表（DIR 字面前缀可命中；normalize 失败的
             * nl_px_path_match* 返回 0，不会误中其它路由） */
            snprintf(norm_path, sizeof(norm_path), "%s", path);
        }
    }

    /* REST 动态路由优先（路径参数 :id / 方法分发）：命中直接响应回收；
     * 无匹配回退下方静态内容路由（共存，不破坏既有行为）。
     * 注意：本路径为单次 recv 模型（与静态路由一致），请求须一包到齐。 */
    if (server->rest) {
        char* rest_out = NULL;
        size_t rest_len = 0;
        int rrc = nl_rest_serve_from(server->rest, buffer, (size_t)received,
                                     (intptr_t)client, &rest_out, &rest_len);
        /* body 被 TCP 分段截断：单次 recv 模型下同步补收再处理
         * （正常一包到齐时零额外开销）；超出请求缓冲 -> 413 */
        while (rrc == NL_REST_INCOMPLETE && received < cap - 1) {
            ssize_t more = recv(client, buffer + received, cap - 1 - received, 0);
            if (more <= 0) { return 0; }
            received += (size_t)more;
            buffer[received] = '\0';
            rrc = nl_rest_serve_from(server->rest, buffer, received,
                                     (intptr_t)client, &rest_out, &rest_len);
        }
        *plen = received;
        if (rrc == NL_REST_INCOMPLETE) {
            send_http_error(client, 413, "Payload Too Large");
            return 0;
        }
        if (rrc == NL_REST_DONE) {
            if (rest_out && rest_len > 0) {
                ssize_t total = 0;
                while (total < (ssize_t)rest_len) {
                    ssize_t w = send(client, rest_out + total, rest_len - total, 0);
                    if (w <= 0) break;
                    total += w;
                }
            }
            int ka = req_ka && !legacy_resp_declares_close(rest_out, rest_len);
            free(rest_out);
            return ka;   /* nl_rest 响应不带 Connection 头：HTTP/1.1 默认持久 */
        }
        if (rrc == NL_REST_BAD) {
            send_http_error(client, 400, "Bad Request");
            return 0;
        }
        /* NL_REST_NOMATCH：继续静态路由查找 */
    }

    pthread_rwlock_wrlock(&server->mutex);
    // 使用 hash 表 O(1) 查找路由；若 hash 未初始化则回退到线性链表
    nl_web_route_t* route = nl_route_hash_lookup_simple(server, norm_path);
    if (!route) {
        // 回退：hash 未命中时遍历主链表（兼容早期未初始化 hash 的 server）。
        // 第195轮：先精确 strcmp（hash 同款语义），未中再按最长前缀挑目录路由
        // ——"精确 > 最长前缀"与引擎路径 pr_lookup_route 一致。
        // 第203轮：DIR 路由单独按字面前缀（带边界）匹配，优先于其它前缀；
        // 其规范化前缀匹配由 nl_px_path_match_prefix 内部 normalize 失败返回 0 排除。
        // DIR 字面前缀必须试"原始 path 剥 query"—— norm 会吃掉端点前缀
        // （"/web/../p" → "/p"），仅用 norm_path 匹配将漏掉 DIR 端点。
        nl_web_route_t* best = NULL;
        size_t best_len = 0;
        nl_web_route_t* dir_best = NULL;
        size_t dir_len = 0;
        char lit[4096];
        size_t ln = 0;
        while (path[ln] && path[ln] != '?' && path[ln] != '#') ln++;
        if (ln >= sizeof(lit)) ln = sizeof(lit) - 1;
        memcpy(lit, path, ln);
        lit[ln] = '\0';
        for (nl_web_route_t* r = server->routes; r; r = r->next) {
            if (strcmp(r->path, norm_path) == 0) { route = r; break; }
            if (r->type == NL_ROUTE_TYPE_DIR) {
                size_t plen = strlen(r->path);
                if (ln >= plen && memcmp(r->path, lit, plen) == 0 &&
                    (lit[plen] == '\0' || lit[plen] == '/') &&
                    (!dir_best || plen > dir_len)) {
                    dir_best = r; dir_len = plen;
                }
                continue;
            }
            if (r->is_prefix && nl_px_path_match_prefix(r->path, norm_path)) {
                size_t plen = strlen(r->path);
                if (!best || plen > best_len) { best = r; best_len = plen; }
            }
        }
        if (!route) route = dir_best ? dir_best : best;
    }
    if (!norm_ok && (!route || route->type != NL_ROUTE_TYPE_DIR)) {
        /* 非法端点只有目录端点可 clamp 放行；未命中也按 400（与引擎 plan_build 同规则） */
        int esc = (norm_uri_rc == NL_URI_ESCAPES);
        pthread_rwlock_unlock(&server->mutex);
        send_http_error(client, esc ? 403 : 400,
                        esc ? "Forbidden" : "Bad Request");
        return 0;
    }
    if (route) {
        if (route->type == NL_ROUTE_TYPE_REDIRECT) {
                // Send redirect（类型由 redirect_type 决定，默认 302）
                int rcode = (server->redirect_type == NL_REDIRECT_PERMANENT) ? 301 : 302;
                pthread_rwlock_unlock(&server->mutex);
                char redirect_response[1024];
                /* 第205轮：keepalive 按请求传入（持久连接请求不再被 close 头打断） */
                int rn = nl_px_build_redirect_head(redirect_response, sizeof(redirect_response),
                                                   rcode, route->redirect_url, req_ka);
                if (rn > 0) {
                    /* 第100轮：REDIRECT 补宿主响应回调（无 body，headers 即
                     * Location 头块），随后写发送——回调不改变线上字节。 */
                    char rinfo[640];
                    snprintf(rinfo, sizeof(rinfo), "%s %s", path,
                             pr_local_type_name(NL_PX_LOCAL_REDIRECT));
                    pr_notify_host_response(server, path, redirect_response, (size_t)rn,
                                            NULL, 0, "local", rinfo);
                    if (write(client, redirect_response, (size_t)rn) < 0) {
                        return 0;   /* 写失败：连接不可复用 */
                    }
                }
                return req_ka;
            }
            else if (route->type == NL_ROUTE_TYPE_FILE) {
                /* FILE 路由内容缓存（nl_file_cache，契约见 nl_filesrv.h）：
                 * 锁内 stat 判定 mtime/size——命中借引用锁外发送（每请求仅
                 * 1 次 stat，免 fopen/读盘/临时分配）；未命中锁外读盘后回锁
                 * 安装。热 reload 语义保留（mtime 变即重读）。路径与类型锁内
                 * 拷贝：修复旧实现解锁后仍用 route 指针的固有风险。 */
                char fpath[512], fct[64];
                snprintf(fpath, sizeof(fpath), "%s", route->file_path);
                snprintf(fct, sizeof(fct), "%s", route->content_type);
                uint64_t key = 0;
                long long fsz = 0;
                int have_key = nl_file_cache_stat(fpath, &key, &fsz);
                if (!have_key) {
                    pthread_rwlock_unlock(&server->mutex);
                    send_http_error(client, 404, "File Not Found");
                    return 0;
                }
                if (fsz <= 0 || fsz > 10 * 1024 * 1024) {  // Max 10MB
                    pthread_rwlock_unlock(&server->mutex);
                    send_http_error(client, 500, "File Too Large");
                    return 0;
                }
                nl_file_cache_t* fc = route->fcache;
                if (nl_file_cache_hit(fc, key)) {
                    pthread_rwlock_unlock(&server->mutex);
                    legacy_send_with_cb(server, client, path, fct,
                                        fc->buf, fc->len, req_ka, NL_PX_LOCAL_FILE);
                    nl_file_cache_release(fc);
                    return req_ka;
                }
                pthread_rwlock_unlock(&server->mutex);

                /* 未命中：锁外读盘（磁盘 IO 不占全服锁；失败按旧语义 404） */
                size_t rlen = 0;
                char* rbuf = nl_filesrv_read(fpath, &rlen);
                if (!rbuf) {
                    send_http_error(client, 404, "File Not Found");
                    return 0;
                }

                /* 回锁安装（route 期间可能已被移除：重查命中才挂缓存） */
                pthread_rwlock_wrlock(&server->mutex);
                nl_web_route_t* r2 = nl_route_hash_lookup_simple(server, norm_path);
                nl_file_cache_t* neu = NULL;
                if (r2 && r2->type == NL_ROUTE_TYPE_FILE)
                    neu = nl_file_cache_install(&r2->fcache, rbuf, rlen, key, fsz);
                pthread_rwlock_unlock(&server->mutex);

                if (neu) {
                    legacy_send_with_cb(server, client, path, fct,
                                        neu->buf, neu->len, req_ka, NL_PX_LOCAL_FILE);
                    nl_file_cache_release(neu);
                } else {
                    /* 路由已移除或缓存对象分配失败：直接发送并释放，不缓存 */
                    legacy_send_with_cb(server, client, path, fct,
                                        rbuf, rlen, req_ka, NL_PX_LOCAL_FILE);
                    free(rbuf);
                }
                return req_ka;
            }
            else if (route->type == NL_ROUTE_TYPE_DIR) {
                // 第203轮：目录/文件端点 —— 复用公共层 plan（端点即根、../ clamp、
                // MIME 猜测、错误码映射均与引擎路径同一份实现）；
                // keepalive 按请求传入：持久连接的响应头与连接行为一致
                pthread_rwlock_unlock(&server->mutex);
                int is_head = (strcmp(method, "HEAD") == 0);
                nl_px_local_plan plan;
                if (nl_px_local_plan_build(server, &g_pr_local_ops_linux, path,
                                           is_head, req_ka, &plan) != 1 || plan.head_len == 0) {
                    send_http_error(client, 404, "Not Found");
                    return 0;
                }
                /* 第95轮：宿主响应回调——legacy local 响应完成 */
                {
                    char rinfo[640];
                    snprintf(rinfo, sizeof(rinfo), "%s %s", path, pr_local_type_name(plan.type));
                    const char* bptr = NULL;
                    size_t blen = 0;
                    if (plan.type == NL_PX_LOCAL_CONTENT && plan.body && plan.body_len > 0) {
                        bptr = plan.body;
                        blen = (size_t)plan.body_len;
                    } else if (plan.type == NL_PX_LOCAL_FILE) {
                        blen = (size_t)plan.file_size;
                    }
                    pr_notify_host_response(server, path, plan.head, plan.head_len,
                                            bptr, blen, "local", rinfo);
                }
                if (write(client, plan.head, plan.head_len) < 0) {
                    return 0;
                }
                {
                int werr = 0;
                if (plan.status == 200 && plan.type == NL_PX_LOCAL_FILE &&
                    !is_head && plan.file_size > 0) {
                    FILE* fp = fopen(plan.file_path, "rb");
                    if (!fp) { return 0; }
                    char chunk[65536];
                    long long remain = plan.file_size;
                    while (remain > 0) {
                        size_t want = (remain > (long long)sizeof(chunk))
                                      ? sizeof(chunk) : (size_t)remain;
                        size_t got = fread(chunk, 1, want, fp);
                        if (got == 0) { werr = 1; break; }
                        if (write(client, chunk, got) < 0) { werr = 1; break; }
                        remain -= (long long)got;
                    }
                    fclose(fp);
                }
                if (werr) return 0;
                /* 头按 req_ka 生成；plan 错误状态头固定 close（declares_close 兜底关） */
                return req_ka && !legacy_resp_declares_close(plan.head, plan.head_len);
                }
            }
            else if (route->type == NL_ROUTE_TYPE_PROXY) {
                // 反向代理：连接上游并双向透传
                pthread_rwlock_unlock(&server->mutex);

                int up_sock = nl_proxy_connect_upstream(route);
                if (up_sock < 0) {
                    send_http_error(client, 502, "Bad Gateway");
                    return 0;
                }

                // 高压优化：代理双向透传缓冲。线程局部复用（见 g_legacy_proxy_buf），
                // 避免 16KB 栈占用且不再每请求 malloc/free；
                // 两个方向共用同一缓冲（先写完 C->U 再读 U->C，无并发冲突）。
                char* proxy_buf = g_legacy_proxy_buf;
                if (!proxy_buf) {
                    proxy_buf = (char*)malloc(65536);
                    if (proxy_buf) g_legacy_proxy_buf = proxy_buf;
                }
                if (!proxy_buf) {
                    close(up_sock);
                    send_http_error(client, 500, "Memory Error");
                    return 0;
                }

                // 高压优化：TCP 上游加 5s 超时，避免上游无响应/断连时 worker 线程
                // 被无限期阻塞占用（连接失败已释放 worker，可被复用）。
                struct timeval up_tv;
                up_tv.tv_sec = 5;
                up_tv.tv_usec = 0;
                setsockopt(up_sock, SOL_SOCKET, SO_RCVTIMEO, &up_tv, sizeof(up_tv));
                setsockopt(up_sock, SOL_SOCKET, SO_SNDTIMEO, &up_tv, sizeof(up_tv));

                if (route->protocol == NL_PROXY_TCP) {
                    /* 完成反代：纯字节透传（TCP 语义），不构造 HTTP 请求行。
                     * 先把已收到的客户端字节转发上游，再持续双向泵送到
                     * 任一侧 EOF/超时即结束。 */
                    ssize_t sent = send(up_sock, buffer, (size_t)received, 0);
                    if (sent <= 0) {
                        nl_legacy_proxy_buf_release(proxy_buf);
                        close(up_sock);
                        send_http_error(client, 502, "Bad Gateway");
                        return 0;
                    }
                    ssize_t n;
                    while ((n = recv(up_sock, proxy_buf, 65536, 0)) > 0) {
                        if (write(client, proxy_buf, n) < 0) break;
                    }
                    nl_legacy_proxy_buf_release(proxy_buf);
                    close(up_sock);
                    return 0;   /* 透传结束：不复用客户端连接 */
                }

                // HTTP/HTTPS：重组 request line + 重写 Host/Connection + 透传
                // X-Forwarded-For，并原样保留客户端原始请求头与请求体，
                // 使上游看到完整请求上下文。
                char upstream_req_full[12288];
                // 真实客户端 IP（原实现硬编码 127.0.0.1）
                char peer_ip[48];
                peer_ip[0] = '\0';
                struct sockaddr_storage pa;
                socklen_t pa_len2 = sizeof(pa);
                memset(&pa, 0, sizeof(pa));
                if (getpeername(client, (struct sockaddr*)&pa, &pa_len2) == 0)
                    (void)nl_px_sockaddr_ip((const struct sockaddr*)&pa, peer_ip, sizeof(peer_ip));
                /* 第195轮：目录转发改写（nginx proxy_pass URI 拼接）；
                 * up_uri 为空保持原样透传，与引擎路径同一份公共逻辑。 */
                char rpath[4096];
                const char* fwd_path = path;
                if (route->up_uri[0]) {
                    if (nl_px_dir_rewrite(route->path, route->is_prefix,
                                          route->up_uri, path,
                                          rpath, sizeof(rpath)) > 0)
                        fwd_path = rpath;
                }
                int total = snprintf(upstream_req_full, sizeof(upstream_req_full),
                    "%s %s %s\r\nHost: %s\r\n",
                    method, fwd_path, protocol, route->upstream);
                if (total < 0) total = 0;
                if (peer_ip[0] && (size_t)total < sizeof(upstream_req_full)) {
                    int xw = snprintf(upstream_req_full + total,
                                      sizeof(upstream_req_full) - (size_t)total,
                                      "X-Forwarded-For: %s\r\n", peer_ip);
                    if (xw > 0 && (size_t)(total + xw) < sizeof(upstream_req_full)) total += xw;
                }
                // 原始请求头：req_line_end_off 定位首行之后的位置，
                // 按 received 字节界逐行透传（原实现用 while(rest[rest_len])
                // 走 C 字符串，遇到 '\0' 立即停止 → 头与 body 全部丢失）
                size_t hdr_off = req_line_end_off;
                size_t hi = hdr_off;
                while (hi < (size_t)received) {
                    size_t ls = hi;
                    while (hi < (size_t)received && buffer[hi] != '\n') hi++;
                    size_t le = hi;
                    if (hi < (size_t)received) hi++;
                    if (le > ls && buffer[le - 1] == '\r') le--;
                    size_t llen = le - ls;
                    if (llen == 0) break;   // 空行 = 头结束，其后为 body
                    size_t nl = 0;
                    while (nl < llen && buffer[ls + nl] != ':') nl++;
                    if (nl == 0 || nl >= llen) continue;
                    if ((nl == 4 && nl_px_ci_starts(buffer + ls, nl, "host")) ||
                        (nl == 16 && nl_px_ci_starts(buffer + ls, nl, "x-forwarded-for")) ||
                        (nl == 10 && nl_px_ci_starts(buffer + ls, nl, "connection"))) continue;
                    if ((size_t)total + llen + 2 >= sizeof(upstream_req_full)) break;
                    memcpy(upstream_req_full + total, buffer + ls, llen);
                    total += (int)llen;
                    upstream_req_full[total++] = '\r';
                    upstream_req_full[total++] = '\n';
                }
                if ((size_t)total + 19 < sizeof(upstream_req_full)) {
                    memcpy(upstream_req_full + total, "Connection: close\r\n", 19);
                    total += 19;
                }
                if ((size_t)total + 2 < sizeof(upstream_req_full)) {
                    upstream_req_full[total++] = '\r';
                    upstream_req_full[total++] = '\n';
                }
                // body：空行之后的原始字节（按 received 字节界，避免 C 串截断）
                if (hi < (size_t)received) {
                    size_t body_len2 = (size_t)received - hi;
                    if ((size_t)total + body_len2 < sizeof(upstream_req_full)) {
                        memcpy(upstream_req_full + total, buffer + hi, body_len2);
                        total += (int)body_len2;
                    }
                }
                // HTTPS 上游：请求必须经 TLS 会话发送，禁止明文回退
                if (route->protocol == NL_PROXY_HTTPS) {
                    nl_px_tls_api tls_api;
                    char up_host[512];
                    int up_port = 443;
                    up_host[0] = '\0';
                    (void)nl_px_split_hostport(route->upstream, up_host, sizeof(up_host),
                                               &up_port, 443);
                    if (!nl_px_tls_contract_get(&tls_api) || !tls_api.conn_wrap) {
                        nl_log(NL_LOG_ERROR, "proxy: %s", nl_px_tls_contract_missing());
                        nl_legacy_proxy_buf_release(proxy_buf);
                        close(up_sock);
                        send_http_error(client, 502, "Bad Gateway");
                        return 0;
                    }
                    void* tls_conn = tls_api.conn_wrap(up_sock, up_host, NULL);
                    if (!tls_conn) {
                        nl_log(NL_LOG_ERROR,
                                  "proxy: TLS session unavailable for upstream %s (refusing plaintext fallback)",
                                  up_host);
                        nl_legacy_proxy_buf_release(proxy_buf);
                        close(up_sock);
                        send_http_error(client, 502, "Bad Gateway");
                        return 0;
                    }
                    /* 隧道内部完成握手后的双向收发，并负责关闭双方 fd 与释放会话 */
                    (void)nl_px_tls_tunnel_run((intptr_t)client, (intptr_t)up_sock,
                                               tls_conn, &tls_api,
                                               upstream_req_full, total, 60000);
                    nl_legacy_proxy_buf_release(proxy_buf);
                    return -1;   /* client fd 已由隧道关闭：外层不得再 close */
                }
                ssize_t sent2 = send(up_sock, upstream_req_full, total, 0);
                if (sent2 <= 0) {
                    nl_legacy_proxy_buf_release(proxy_buf);
                    close(up_sock);
                    send_http_error(client, 502, "Bad Gateway");
                    return 0;
                }

                // 读取上游响应并透传回客户端
                ssize_t n;
                while ((n = recv(up_sock, proxy_buf, 65536, 0)) > 0) {
                    if (write(client, proxy_buf, n) < 0) break;
                }
                nl_legacy_proxy_buf_release(proxy_buf);
                close(up_sock);
                return 0;   /* 透传结束：不复用客户端连接 */
            }
            else {
                /* 第206轮：legacy 每请求一连接不支持 WS 升级（无状态机可切换），
                 * WS 路由统一回 404 —— 其 content 为 NULL，走默认分支只会
                 * 静默空响应（nl_filesrv_send_response 对 NULL 直接返回）。 */
                if (route->type == NL_ROUTE_TYPE_WS) {
                    pthread_rwlock_unlock(&server->mutex);
                    send_http_error(client, 404, "Not Found");
                    return 0;
                }
                // Static content（Connection 头按请求 keepalive 生成）
                pthread_rwlock_unlock(&server->mutex);
                /* 第100轮：CONTENT 补宿主响应回调（经 legacy_send_with_cb，
                 * 头先构造供回调过滤、发送复用同头单次 writev）。
                 * content 为 NULL（add_web_route malloc 失败）属异常：直接
                 * 报 500，不发空 CL=0 响应。 */
                if (!route->content) {
                    send_http_error(client, 500, "Internal Server Error");
                    return 0;
                }
                legacy_send_with_cb(server, client, path, route->content_type,
                                    route->content, route->content_size,
                                    req_ka, NL_PX_LOCAL_CONTENT);
                return req_ka;
            }
    }
    pthread_rwlock_unlock(&server->mutex);
    
    send_http_error(client, 404, "Not Found");
    return 0;
}

/* legacy worker 池连接级入口：keep-alive 循环 —— 每请求调 once，
 * 返回 1 则复用连接继续收下一请求，0/-1 退出（-1 = fd 已由内部关闭）。
 * 阻塞 recv/send 设 30s 超时：空闲 ka 连接到期回收，worker 不被挂死
 * （与 LEGACY_IDLE_MS 30000 同值）。 */
static void nl_handle_client(nl_web_server_t* server, int client) {
    struct timeval rtv;
    rtv.tv_sec = 30;
    rtv.tv_usec = 0;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &rtv, sizeof(rtv));

    char* buffer = (char*)malloc(8192);
    if (!buffer) {
        close(client);
        return;
    }
    for (;;) {
        ssize_t received = recv(client, buffer, 8192 - 1, 0);
        if (received <= 0) break;              /* EOF / 30s 超时 / 错误 */
        size_t plen = (size_t)received;
        int r = nl_handle_request_once(server, client, buffer, 8192, &plen);
        if (r < 0) { free(buffer); return; }    /* fd 已由内部关闭（TLS 隧道） */
        if (r == 0) break;                     /* 连接不可复用 */
        /* r == 1：keep-alive，等下一请求 */
    }
    free(buffer);
    close(client);
}

/* 第189轮 stop 死锁修复：legacy worker 的 accept 无限阻塞时不检查 running，
 * 而 nl_web_stop 必须先 join 线程才能关 listen fd —— 空闲时 stop 永远卡死
 * （16 worker 全阻塞 inet_csk_accept，主线程 futex_wait）。
 * 改为先 poll(200ms) 等可读再 accept：空闲时最多 200ms 唤醒一次检查 running，
 * 有连接时行为与原阻塞 accept 等价。 */
static int web_worker_accept(nl_web_server_t* server) {
    struct pollfd pfd;
    pfd.fd = server->sock;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int rc = poll(&pfd, 1, 200);
    if (rc <= 0) return -1;              /* 超时/出错：回循环头检查 running */
        int c = accept4(server->sock, NULL, NULL, 0);
        if (c < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            nl_log(NL_LOG_ERROR, "Linux: web accept4 failed: %s (errno=%d)",
                   strerror(errno), errno);   /* 7g：EMFILE 等静默即死，必须可见 */
        if (c >= 0) {
            /* 与 nl_server 路径（第205轮）/engine（第211轮）对齐：web worker 池
         * 此前漏关 Nagle，keep-alive 连接上响应分段发送时第二段被扣住等
         * 对端 delayed-ACK（约 40ms/请求），小响应 QPS 断崖。 */
        set_tcp_nodelay(c, 1);
        set_send_timeout(c, NL_SEND_TIMEOUT_MS);   /* 第108轮：legacy 阻塞 write_full 护栏 */
    }
    return c;
}

    /* worker 扩容互斥：与 nl_web_stop 的 running 置 0 配对——stop 在锁内置 0，
 * grow 在锁内查 running 后创建，保证不漏 join（无锁则存在 create 于 join
 * 结束后落地的窗口 → 线程泄漏）。 */
static pthread_mutex_t g_worker_grow_mu = PTHREAD_MUTEX_INITIALIZER;
static void* nl_worker_thread(void* arg);   /* worker_maybe_grow 前向引用 */

/* 忙碌 worker 数（原子）：grow 仅在全忙时才进入 poll/锁/创建——未全忙时
 * 一次原子读即返回，短连接高 QPS 场景零额外开销（原先每 accept 都
 * poll+抢锁+可能建线程到 64，QPS 腰斩）。 */
static void worker_maybe_grow(nl_web_server_t* server) {
    if (server->worker_count >= server->worker_capacity) return;
    if (__atomic_load_n(&server->active_workers, __ATOMIC_RELAXED) <
        server->worker_count)
        return;                                  /* 有空闲 worker：不扩 */
    struct pollfd p;
    p.fd = server->sock;
    p.events = POLLIN;
    if (poll(&p, 1, 0) <= 0) return;             /* 无积压：不扩 */
    pthread_mutex_lock(&g_worker_grow_mu);
    if (__atomic_load_n(&server->running, __ATOMIC_RELAXED) &&
        server->worker_count < server->worker_capacity) {
        int slot = server->worker_count;
        if (nl_thread_create(&server->workers[slot], nl_worker_thread, server) == 0) {
            server->worker_count++;
        }
    }
    pthread_mutex_unlock(&g_worker_grow_mu);
}

static void* nl_worker_thread(void* arg) {
    nl_web_server_t* server = (nl_web_server_t*)arg;
    // P12 TSan 修复：与 nl_web_stop 的原子写配对（同引擎循环）。
    while (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
        int client = web_worker_accept(server);
        if (client < 0) {
            if (!__atomic_load_n(&server->running, __ATOMIC_RELAXED)) break;
            usleep(10000);
            continue;
        }
        worker_maybe_grow(server);
        __atomic_add_fetch(&server->active_workers, 1, __ATOMIC_RELAXED);
        nl_handle_client(server, client);
        __atomic_sub_fetch(&server->active_workers, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

static void* web_server_thread(void* arg) {
    nl_web_server_t* server = (nl_web_server_t*)arg;

    // 启动 worker 线程池
    for (int i = 0; i < server->worker_count; i++) {
        if (nl_thread_create(&server->workers[i], nl_worker_thread, server) != 0) {
            // worker 启动失败：回退为单线程 accept，保证服务可用
            server->worker_count = i;
            break;
        }
    }
    server->worker_active = 1;

    // 若 worker 全部启动成功，则 accept 线程退出，让 worker 承担所有连接
    if (server->worker_count > 0) {
        // 等待 worker 线程结束
        for (int i = 0; i < server->worker_count; i++) {
            if (server->workers[i]) {
                pthread_join(server->workers[i], NULL);
                server->workers[i] = 0;
            }
        }
        server->worker_active = 0;
        return NULL;
    }

    // 回退：worker 未启动（启动失败或 worker_count=0），accept 线程自己承担主 accept 循环
    // P12 TSan 修复：与 nl_web_stop 的原子写配对。
    while (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
        int client = web_worker_accept(server);
        if (client < 0) {
            if (!__atomic_load_n(&server->running, __ATOMIC_RELAXED)) break;
            usleep(10000);
            continue;
        }
        nl_handle_client(server, client);
    }

    return NULL;
}

nl_web_server_t* nl_web_create(int port) {
    // Check if server already exists on this port
    pthread_mutex_lock(&g_web_servers_mutex);
    struct nl_web_server* existing = g_web_servers;
    while (existing) {
        if (existing->port == port) {
            pthread_mutex_unlock(&g_web_servers_mutex);
            return existing;
        }
        existing = existing->next;
    }
    
    nl_web_server_t* server = (nl_web_server_t*)calloc(1, sizeof(nl_web_server_t));
    if (!server) {
        pthread_mutex_unlock(&g_web_servers_mutex);
        return NULL;
    }
    
    server->port = port;
    server->routes = NULL;
    server->listen_mode = -1;  // 未显式设置：启动时读 NETLEAF_LISTEN_MODE（默认 IPv4 回环）
    server->engines = NULL;
    server->engine_count = 0;
    server->engine_slots = NULL;
    server->engine_threads = NULL;
    // 第188轮：伸缩相关字段初始化（engine_lock 只在 create 里 init 一次，
    // 因为 start/stop 可以反复调用）
    server->engine_max = 0;
    server->engine_autoscale = 0;
    server->scaler_alive = 0;
    pthread_mutex_init(&server->engine_lock, NULL);
    server->engine_threads_ready = 0;
    server->engine_threads_cfg = 0;   // 0 = 自动（逻辑核数）
    server->max_conns_cfg = 0;        // 0 = 自动（ncpu*64）
    server->idle_timeout_ms = 0;      // 0 = 默认 30s
    server->force_legacy_pool = 0;    // 0 = 引擎模式（默认）
    server->redirect_type = NL_REDIRECT_TEMPORARY; // 默认 302
    pthread_rwlock_init(&server->mutex, NULL);
    nl_route_hash_init(server);
    strncpy(server->encoding, "UTF-8", sizeof(server->encoding) - 1);
    server->next = g_web_servers;
    g_web_servers = server;
    pthread_mutex_unlock(&g_web_servers_mutex);
    
    // 懒启动：create 仅注册并初始化，不绑定 socket、不起线程；
    // 由调用方显式调用 nl_web_start 启动，降低服务启动阻塞时间。
    return server;
}

void nl_web_destroy(nl_web_server_t* server) {
    if (!server) return;

    nl_rest_router_destroy(server->rest);   /* REST 路由器随服务销毁 */
    server->rest = NULL;

    // Remove from global list
    pthread_mutex_lock(&g_web_servers_mutex);
    struct nl_web_server** pp = &g_web_servers;
    while (*pp) {
        if (*pp == server) {
            *pp = server->next;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_web_servers_mutex);
    
    if (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
        nl_web_stop(server);
    }
    
    pthread_rwlock_wrlock(&server->mutex);
    nl_web_route_t* route = server->routes;
    while (route) {
        nl_web_route_t* next = route->next;
        if (route->content) free(route->content);
        nl_file_cache_retire(route->fcache);
        free(route);
        route = next;
    }
    pthread_rwlock_unlock(&server->mutex);
    
    pthread_rwlock_destroy(&server->mutex);
    pthread_mutex_destroy(&server->engine_lock);   // 第188轮
    free(server->route_hash);
    free(server->workers);
    // P6: 释放引擎子结构（多实例时遍历所有引擎的 pr_* 数组已由各线程自行释放）
    if (server->engines) { free(server->engines); server->engines = NULL; }
    if (server->engine_slots) { free(server->engine_slots); server->engine_slots = NULL; }
    if (server->engine_threads) { free(server->engine_threads); server->engine_threads = NULL; }
    free(server);
}

// P6: 多实例引擎线程入口（SO_REUSEPORT）
struct pr_engine_thread_arg {
    nl_web_server_t* server;
    int listen_fd;
    int ring_cap;   // >0 时按指定容量初始化 ring；0 时自动
    int index;      // 引擎实例序号（定位 engines[index]）
};

static void* nl_web_proxy_engine_thread_multi(void* arg) {
    struct pr_engine_thread_arg* a = (struct pr_engine_thread_arg*)arg;
    nl_web_server_t* s = a->server;
    nl_web_engine_t* eng = &s->engines[a->index];
    eng->sock = a->listen_fd;
    nl_web_proxy_engine(eng, a->listen_fd, a->ring_cap);
    /* 第188轮：无论正常退出还是初始化失败，都要置 exited，
     * 否则缩容线程对退役槽位的 join 会永远等不到。 */
    __atomic_store_n(&eng->exited, 1, __ATOMIC_RELEASE);
    free(a);   // P6: 线程自释放 arg（start 不持有，避免泄漏）
    return NULL;
}

#include "nl_web_bind.inc.c"

/* 创建并绑定监听 socket；DUAL 创建/绑定失败自动回退 IPv4（*af 同步更新）。 */
static int nl_web_open_listen(nl_web_server_t* server, struct sockaddr_storage* addr,
                              socklen_t* addr_len, int* af, int opt) {
    int mode = server->active_mode;
    for (int attempt = 0; attempt < 2; attempt++) {
        int sk = socket(*af, SOCK_STREAM, 0);
        if (sk >= 0) {
            if (*af == AF_INET6 && !pr_listener_v6(sk, mode)) {
                close(sk);
                return -1;
            }
            setsockopt(sk, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#ifdef SO_REUSEPORT
            // P6: SO_REUSEPORT（多实例共享 4 元组）
            setsockopt(sk, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif
            if (bind(sk, (struct sockaddr*)addr, *addr_len) == 0 &&
                listen(sk, SOMAXCONN) == 0)
                return sk;
            close(sk);
        }
        if (*af != AF_INET6) return -1;
        if (mode != NL_PX_LISTEN_DUAL) return -1;
        // 第188轮：回退 IPv4 必须同时改地址族与地址长度——只改 addr 而 *af 仍是
        // AF_INET6 时，下一轮 socket()/bind() 照样失败，回退分支等于死代码
        // （macOS 版本此处是对的，Linux 漏了这两行）。
        struct sockaddr_in* a4 = (struct sockaddr_in*)addr;
        memset(addr, 0, sizeof(*addr));
        a4->sin_family = AF_INET;
        a4->sin_addr.s_addr = INADDR_ANY;
        a4->sin_port = htons((unsigned short)server->port);
        *addr_len = (socklen_t)sizeof(*a4);
        *af = AF_INET;
    }
    return -1;
}

/* ---------------- 第188轮：引擎实例自动伸缩（auto 模式） ----------------
 * 监督线程每 100ms 采样一次各实例的活跃连接数与 ring 满拒绝计数：
 *   扩容：ring 满发生过，或 每实例平均活跃连接 ≥ NL_ENGINE_SCALE_UP_PER_CONN，
 *         且未达上限、距上次动作 ≥ 500ms；
 *   缩容：ring 满未发生 且 每实例平均活跃连接 ≤ NL_ENGINE_SCALE_DOWN_PER_CONN
 *         连续 10s，且距上次动作 ≥ 3s，缩到下限 1 为止（engine 0 永不退役）。
 * 所有槽位状态变更都在 engine_lock 内完成；nl_web_stop 先 join 本线程，
 * 再统一 join 引擎线程句柄，避免句柄并发变更。 */

static int nl_web_engine_slots_used(nl_web_server_t* s) {
    int n = 0;
    for (int i = 0; i < s->engine_count; i++)
        if (s->engines[i].scale_state != 0) n++;
    return n;
}

/* 为新实例创建 listen socket（复用 nl_web_open_listen 的族回退逻辑） */
static int nl_web_engine_listen(nl_web_server_t* s) {
    int opt = 1;
    struct sockaddr_storage addr;
    socklen_t alen = 0;
    int af = nl_web_listen_addr(s, &addr, &alen);
    if (s->af == AF_INET && af != AF_INET) {
        // 启动时已回退到 IPv4：新实例必须按 IPv4 建地址
        struct sockaddr_in* a4 = (struct sockaddr_in*)&addr;
        memset(&addr, 0, sizeof(addr));
        a4->sin_family = AF_INET;
        a4->sin_addr.s_addr = INADDR_ANY;
        a4->sin_port = htons((unsigned short)s->port);
        alen = (socklen_t)sizeof(*a4);
        af = AF_INET;
    }
    return nl_web_open_listen(s, &addr, &alen, &af, opt);
}

/* 扩容：在空闲槽位上开一个新引擎实例。调用方必须持有 engine_lock。 */
static int nl_web_engine_scale_up(nl_web_server_t* s) {
    if (!s->engines || !s->engine_threads || s->engine_count <= 0) return -1;
    int slot = -1;
    for (int i = 0; i < s->engine_count; i++) {
        if (s->engines[i].scale_state == 0) { slot = i; break; }
    }
    if (slot < 0) return -1;   // 无空闲槽位 = 已到上限

    int sk = nl_web_engine_listen(s);
    if (sk < 0) return -1;

    int total = s->max_conns_cfg > 0 ? s->max_conns_cfg : nl_web_proxy_ring_capacity();
    int per_cap = total / s->engine_count; /* 与首实例按伸缩上限均分 */
    if (per_cap < 64) per_cap = 64;
    if (per_cap > 4096) per_cap = 4096;

    nl_web_engine_t* e = &s->engines[slot];
    memset(e, 0, sizeof(*e));
    e->server = s;
    e->epfd = -1;
    e->sock = sk;
    e->idx = slot;
    e->mig_to = -1;
    e->scale_state = 1;

    struct pr_engine_thread_arg* a =
        (struct pr_engine_thread_arg*)malloc(sizeof(struct pr_engine_thread_arg));
    if (!a) { close(sk); e->sock = -1; e->scale_state = 0; return -1; }
    a->server = s;
    a->listen_fd = sk;
    a->ring_cap = per_cap;
    a->index = slot;
    if (nl_thread_create(&s->engine_threads[slot], nl_web_proxy_engine_thread_multi, a) != 0) {
        free(a); close(sk); e->sock = -1; e->scale_state = 0;
        return -1;
    }
    s->engine_threads_ready++;
    nl_log_localized(NL_LOG_INFO, NL_LOGMSG_SCALE_UP,
                     "Web: engine scale-up -> %d instances (slot %d)",
                     nl_web_engine_slots_used(s), slot);
    /* 第104轮阶段二：扩容成功后，通知连接最多的运行实例把空闲连接迁到新实例
     * （REUSEPORT 只分新连接、ka 长连接全在老实例——迁移让新实例真正分摊）。 */
    {
        int src = -1, best = -1;
        for (int i = 0; i < s->engine_count; i++) {
            if (i == slot) continue;
            if (s->engines[i].scale_state != 1) continue;
            int c = __atomic_load_n(&s->engines[i].count, __ATOMIC_RELAXED);
            if (nl_px_engine_full(c, &s->engines[i].cap)) { best = c; src = i; break; }
            if (c > best) { best = c; src = i; }
        }
        if (src >= 0 && best > 0) {
            __atomic_store_n(&s->engines[src].mig_to, slot, __ATOMIC_RELEASE);
            /* 第109轮：先等新引擎线程完成 init（建好 wake_pipe）—— 新线程
             * init（calloc 槽数组/epfd/pipe）通常 <10ms。无此同步点时目标
             * pipe=-1，源 flush 里 write(dst_wp) 跳过（>0 才写），目标线程
             * 睡在 epoll_wait(1000) 不被唤醒，要到超时才安全点自检导入：
             * 外部复测的 auto 首请求 ~1.01s 长尾即此路径（阶段一记录的
             * "pipe 未就绪双峰 ~1000ms"，本机复现 2/3 扩容轮命中）。
             * 轮询上限 200ms（100µs 步进）；超时仍走原自检兜底。 */
            int dst_wp = -1;
            for (int wait_i = 0; wait_i < 2000; wait_i++) {
                dst_wp = __atomic_load_n(&s->engines[slot].wake_pipe[1], __ATOMIC_ACQUIRE);
                if (dst_wp > 0) break;
                usleep(100);
            }
            /* >0：目标/源线程未建 pipe（-1 初值）时靠各自安全点自检兜底，
             * 不 write(0)（0 是 stdin）；跨线程读一律原子 load */
            int src_wp = __atomic_load_n(&s->engines[src].wake_pipe[1], __ATOMIC_ACQUIRE);
            if (src_wp > 0) {
                char b = 1;
                ssize_t wn = write(src_wp, &b, 1);
                (void)wn;           /* 唤醒失败则源引擎下轮自检 mig_to 兜底 */
                /* 目标 pipe 尚未就绪（新引擎线程 init 未完成）时也要先唤醒源：
                 * 源立即导出到目标队列，目标 init 尾自检消费；否则源只能等
                 * epoll 超时自检，可能错过迁移窗口（如活跃 TLS 隧道）。 */
                /* 第109轮：scaler 同时直接通知目标 —— 源可能在本等待窗口内
                 * 已被连接事件唤醒并抢先完成导出入队，其 flush 时 dst pipe
                 * 未建（0）跳过 write，随后 scaler 迟到的 src write 只会让源
                 * 二次 flush（n_ok=0 早退）不再通知目标 → 目标睡满 epoll 超时。
                 * 这里补一发直达通知（目标 init 尾自检为第二道防线）。 */
                if (dst_wp > 0) {
                    ssize_t wn2 = write(dst_wp, &b, 1);
                    (void)wn2;
                }
            }
        }
    }
    return 0;
}

/* 缩容：请求最高槽位的运行中实例退役。调用方必须持有 engine_lock。 */
static int nl_web_engine_scale_down(nl_web_server_t* s) {
    int slot = -1;
    for (int i = s->engine_count - 1; i >= 1; i--) {   // engine 0 永不退役
        if (s->engines[i].scale_state == 1) { slot = i; break; }
    }
    if (slot < 0) return -1;
    s->engines[slot].scale_state = 2;   // 退役排空中（仍占槽位，回收后释放）
    __atomic_store_n(&s->engines[slot].retire, 1, __ATOMIC_RELEASE);
    pr_wake_locked(&s->engines[slot]);
    nl_log_localized(NL_LOG_INFO, NL_LOGMSG_SCALE_DOWN,
                     "Web: engine scale-down requested -> %d instances (slot %d draining)",
                     nl_web_engine_slots_used(s), slot);
    return 0;
}

/* 回收已退出的退役线程，释放槽位。调用方必须持有 engine_lock。 */
static void nl_web_engine_reap(nl_web_server_t* s) {
    for (int i = 0; i < s->engine_count; i++) {
        nl_web_engine_t* e = &s->engines[i];
        if (e->scale_state == 2 &&
            __atomic_load_n(&e->exited, __ATOMIC_ACQUIRE) &&
            s->engine_threads[i] != 0) {
            pthread_join(s->engine_threads[i], NULL);
            s->engine_threads[i] = 0;
            e->scale_state = 0;
        }
    }
}

static void* nl_web_engine_scaler(void* arg) {
    nl_web_server_t* s = (nl_web_server_t*)arg;
    int64_t last_scale_ms = pr_pool_now_ms();
    int idle_ticks = 0;
    /* TSan 修复：速率快照必须每线程一份。函数级 static 是每进程一个——
     * 同进程多 server 各持自己的 engine_lock 并发读写同一 static 构成数据竞争
     * （速率信号偶发误判扩/缩容）。改为线程局部自动变量，语义不变。 */
    unsigned long ac_prev = 0;
    while (__atomic_load_n(&s->running, __ATOMIC_RELAXED)) {
        usleep(NL_ENGINE_SCALE_SAMPLE_MS * 1000);   // stop 最多等一个采样周期即可 join 本线程
        if (!__atomic_load_n(&s->running, __ATOMIC_RELAXED)) break;

        int64_t now = pr_pool_now_ms();
        pthread_mutex_lock(&s->engine_lock);
        nl_web_engine_reap(s);
        int live = nl_web_engine_slots_used(s);
        if (live <= 0 || s->engine_max <= 0 || !s->engines) {
            pthread_mutex_unlock(&s->engine_lock);
            continue;
        }
        int total = 0, over = 0;
        unsigned long ac_total = 0;
        for (int i = 0; i < s->engine_count; i++) {
            nl_web_engine_t* e = &s->engines[i];
            /* 新连接速率信号：累计计数不看 scale_state——退役/复用槽的
             * 计数仍计入保持单调，配合下方负差钳0 双保险 */
            ac_total += __atomic_load_n(&e->accept_total, __ATOMIC_RELAXED);
            if (e->scale_state != 1) continue;
            int count = __atomic_load_n(&e->count, __ATOMIC_RELAXED);
            total += count;
            if (__atomic_exchange_n(&e->overload, 0, __ATOMIC_RELAXED) ||
                nl_px_engine_full(count, &e->cap)) over = 1;
        }
        /* 第103轮阶段一：扩容信号由"活跃连接总数≥16"改为"新连接到达速率"
         * —— keep-alive 长连接稳态下活跃数恒高但无新连接（旧信号持续误判
         * 扩容，空转实例不参与分摊、auto 落后 fixed1 约15%）；速率=窗口内
         * 新连接数/窗口时长，短连接场景等价保留、ka 稳态自动归零。
         * ring 满背压（over）保留为最强信号；缩容仍按活跃连接数（空闲语义）。 */
        long ac_d = (long)(ac_total - ac_prev);
        double new_rate = ac_d > 0 ? (double)ac_d * 1000.0 / NL_ENGINE_SCALE_SAMPLE_MS : 0;
        ac_prev = ac_total;
        int acted = 0;
        if (over > 0 || new_rate > 0) {
            // 高负载：新连接到达速率>0 或 ring 满背压 → 扩容（500ms 一次）
            idle_ticks = 0;
            if (live < s->engine_max && now - last_scale_ms >= 500) {
                if (nl_web_engine_scale_up(s) == 0) {
                    last_scale_ms = now; acted = 1;
                }
            }
        } else if (total <= live * NL_ENGINE_SCALE_DOWN_PER_CONN) {
            // 持续空闲：累计缩容计数
            idle_ticks++;
            if (idle_ticks >= NL_ENGINE_SCALE_DOWN_TICKS &&
                live > NL_ENGINE_MIN_INSTANCES &&
                now - last_scale_ms >= NL_ENGINE_SCALE_COOLDOWN_MS) {
                if (nl_web_engine_scale_down(s) == 0) {
                    last_scale_ms = now; idle_ticks = 0; acted = 1;
                }
            }
        } else {
            idle_ticks = 0;
        }
        (void)acted;
        pthread_mutex_unlock(&s->engine_lock);
    }
    return NULL;
}

int nl_web_start(nl_web_server_t* server) {
    if (!server || __atomic_load_n(&server->running, __ATOMIC_RELAXED)) return -1;
    signal(SIGPIPE, SIG_IGN);   /* A1 同构：半开对端先关后引擎写响应不再杀死进程 */
    int opt = 1;
    struct sockaddr_storage addr;
    socklen_t addr_len = 0;
    int prepared = pr_prepare_listener(server);
    if (prepared != NL_OK) return prepared;
    int af = nl_web_listen_addr(server, &addr, &addr_len);
    server->af = af;

    // P5/P6: 默认走数据驱动引擎（epoll），除非显式 nl_web_force_legacy_pool(1)
    // 第188轮：engine_threads_cfg > 0 = 固定实例数；<= 0 = auto 模式 ——
    // 初始 1 个实例，由伸缩监督线程按负载在 [1, min(逻辑核数,32)] 间自动增减。
    int n_engines = 0;   // 初始实例数
    int slots = 0;       // 槽位数组容量 = 伸缩上限（固定模式下 == n_engines）
    int autoscale = 0;
    if (server->force_legacy_pool) {
        n_engines = 0;  // legacy worker 池
    } else {
        n_engines = server->engine_threads_cfg;
        if (n_engines <= 0) {
            autoscale = 1;
            n_engines = 1;                       // 起步只开 1 个实例，按需再扩
            long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
            if (ncpu < 1) ncpu = 1;
            int mx = (int)ncpu;
            if (mx > NL_ENGINE_MAX_INSTANCES) mx = NL_ENGINE_MAX_INSTANCES;
            if (mx < NL_ENGINE_MIN_INSTANCES) mx = NL_ENGINE_MIN_INSTANCES;
            slots = mx;                          // 槽位容量 = 伸缩上限
        } else {
            slots = n_engines;
        }
        if (slots < n_engines) slots = n_engines;
        if (slots > 256) slots = 256;            // listen_fds[] 栈数组容量
    }
    server->engine_autoscale = autoscale;
    server->engine_max = slots;

    if (n_engines >= 1) {
        // 重启清理：nl_web_stop 不释放 engines/engine_slots（destroy 才释放），
        // 若上一轮跑过引擎，这里必须先释放，否则覆盖指针造成泄漏。
        if (server->engines)        { free(server->engines);        server->engines = NULL; }
        if (server->engine_slots)   { free(server->engine_slots);   server->engine_slots = NULL; }
        if (server->engine_threads) { free(server->engine_threads); server->engine_threads = NULL; }
        server->engine_count = 0;
        server->engine_threads_ready = 0;   // 第188轮：重启时清零（scaler 启动条件依赖它）

        // P6: 多实例 SO_REUSEPORT 分支
        int listen_fds[256];
        int sock_cnt = 0;
        for (int i = 0; i < n_engines && i < 256; i++) {
            int sk = nl_web_open_listen(server, &addr, &addr_len, &af, opt);
            if (sk < 0) {
                for (int j = 0; j < sock_cnt; j++) close(listen_fds[j]);
                return -1;
            }
            listen_fds[sock_cnt++] = sk;
        }
        server->af = af;
        // 主 sock 记第一个（兜底 nl_web_stop 清理）
        server->sock = listen_fds[0];
        // 槽位按伸缩上限 slots 分配；未启用的槽位 sock/epfd 置 -1，
        // 供伸缩线程按需复用（engine 0 的 sock 即 server->sock，由 stop 关）。
        server->engines = (nl_web_engine_t*)calloc((size_t)slots, sizeof(nl_web_engine_t));
        if (!server->engines) {
            for (int j = 0; j < sock_cnt; j++) close(listen_fds[j]);
            server->sock = -1;
            return -1;
        }
        for (int i = 0; i < slots; i++) {
            nl_web_engine_t* e = &server->engines[i];
            e->server = server;
            e->epfd = -1;
            e->sock = -1;
            e->idx = i;
            e->scale_state = 0;
        }
        for (int i = 0; i < n_engines; i++) {
            // 启动前先记归属（线程创建失败时由 start 关闭）；
            // scale_state=1 必须等线程真的创建成功再置，否则伸缩线程会
            // 把“有 sock 无线程”的槽位当成运行中实例。
            server->engines[i].sock = listen_fds[i];
            server->engines[i].scale_state = 0;
        }
        server->engine_count = slots;
        server->engine_slots = (int*)calloc((size_t)slots, sizeof(int));
        // P7: 空闲超时
        // P6: 总连接预算按实例数均分（auto 模式按伸缩上限 slots 均分，
        //     这样扩容后的实例不会突破 max_conns 预算）
        int total_conns = server->max_conns_cfg;
        if (total_conns <= 0) total_conns = nl_web_proxy_ring_capacity();
        int denom = autoscale ? slots : n_engines;
        if (denom < 1) denom = 1;
        int per_cap = total_conns / denom;
        if (per_cap < 64) per_cap = 64;
        if (per_cap > 4096) per_cap = 4096;

        // calloc：未启用槽位的线程句柄必须为 0（stop 只 join 非 0 句柄）
        server->engine_threads = (pthread_t*)calloc((size_t)slots, sizeof(pthread_t));
        if (!server->engine_threads) {
            free(server->engines);
            free(server->engine_slots);
            server->engines = NULL;
            server->engine_slots = NULL;
            server->engine_count = 0;
            for (int j = 0; j < sock_cnt; j++) close(listen_fds[j]);
            server->sock = -1;
            return -1;
        }
        __atomic_store_n(&server->running, 1, __ATOMIC_RELAXED);  // P6: 先置 running，再创建线程（引擎循环检查 __atomic_load_n(&s->running, __ATOMIC_RELAXED)）
        for (int i = 0; i < n_engines; i++) {
             struct pr_engine_thread_arg* a = (struct pr_engine_thread_arg*)malloc(sizeof(struct pr_engine_thread_arg));
             if (!a) {
                 __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);
                 pr_wake_all(server);
                 for (int j = 0; j < i; j++) pthread_join(server->engine_threads[j], NULL);
                 free(server->engine_threads);
                 free(server->engines);
                 free(server->engine_slots);
                 server->engine_threads = NULL;
                 server->engines = NULL;
                 server->engine_slots = NULL;
                 server->engine_count = 0;
                 /* 已启动的非零实例自行关闭 listen fd。 */
                 for (int j = 0; j < sock_cnt; j++)
                     if (!j || j >= i) close(listen_fds[j]);
                 server->sock = -1;
                 return -1;
             }
             a->server = server;
             a->listen_fd = listen_fds[i];
             a->ring_cap = per_cap;
             a->index = i;
             server->engines[i].mig_to = -1;
             int rc = nl_thread_create(&server->engine_threads[i], (void*(*)(void*))nl_web_proxy_engine_thread_multi, a);
             if (rc != 0) {
                 free(a);
                 // 本槽位及其后未启动实例的 listen fd 一并关闭，槽位回滚为可用
                 for (int k = i; k < sock_cnt; k++) {
                     close(listen_fds[k]);
                     if (k < slots) {
                         server->engines[k].sock = -1;
                         server->engines[k].scale_state = 0;
                     }
                 }
                 if (i == 0) server->sock = -1;
                 nl_log_localized(NL_LOG_ERROR, NL_LOGMSG_ENG_THREAD_FAIL_RC,
                                  "Web: engine thread creation failed(%d), %d instances started", rc, i);
                 break;
             }
             server->engines[i].scale_state = 1;
             server->engine_threads_ready++;
         }
        // 第188轮：auto 模式启动伸缩监督线程（固定实例数不伸缩）。
        // 不再把单实例句柄搬到 server->thread —— 实例数运行时会变，
        // 线程句柄统一由 engine_threads[] 持有、nl_web_stop 统一 join。
        if (autoscale && server->engine_threads_ready > 0) {
            if (nl_thread_create(&server->scaler_thread, nl_web_engine_scaler, server) == 0)
                server->scaler_alive = 1;
        }
        nl_log(NL_LOG_INFO, "Web server started on port %d", server->port);
        return 0;
    }

    // legacy worker 池分支（P5 回退开关 force_legacy_pool=1）
    server->sock = nl_web_open_listen(server, &addr, &addr_len, &af, opt);
    if (server->sock < 0) return -1;
    /* 第189轮：listen 改非阻塞 —— 多 worker 同时 poll 到 POLLIN 后竞争 accept，
     * 输家在阻塞 socket 上永久挂起（stop 依旧死锁）。非阻塞下输家拿 EAGAIN
     * 回循环退避即可。accept 后的新连接 fd 不受此影响（内核会重置为阻塞）。 */
    set_nonblocking(server->sock);
    server->af = af;
    __atomic_store_n(&server->running, 1, __ATOMIC_RELAXED);
    // 全动态化：worker 池容量按需分配。未显式设置时用 WEB_WORKER_DEFAULT。
    // 槽位按上限 64 预留（count 仍为 target）：keep-alive 连接占住 worker 时
    // 由 worker_maybe_grow 按 listen 积压扩容到 64，h1load 类高并发不排队饿死。
    int target = server->worker_count > 0 ? server->worker_count : WEB_WORKER_DEFAULT;
    if (target > 64) target = 64;
    if (server->worker_capacity < 64) {
        pthread_t* new_workers = (pthread_t*)realloc(server->workers,
                                                     (size_t)64 * sizeof(pthread_t));
        if (!new_workers) { close(server->sock); __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED); return -1; }
        server->workers = new_workers;
        server->worker_capacity = 64;
    }
    server->worker_count = target;
    nl_thread_create(&server->thread, web_server_thread, server);
    nl_log(NL_LOG_INFO, "Web server started on port %d", server->port);
    return 0;
}

// 全动态化：运行时调整 worker 池目标容量（0 = 关闭池，回退 accept 线程自处理）。
// 在 nl_web_start 前调用生效；已 start 的服务器下次重启后生效。
int nl_web_set_worker_count(nl_web_server_t* server, int target) {
    if (!server) return -1;
    if (target < 0) target = 0;
    if (target > 64) target = 64;
    server->worker_count = target;
    return 0;
}

// P6: 设置引擎实例数（0 = 自动伸缩：按负载在 [1, min(逻辑核数,32)] 间增减；>0 = 固定实例数）
// 在 nl_web_start 前调用生效；已 start 的服务器下次重启后生效。
int nl_web_set_engine_threads(nl_web_server_t* server, int n) {
    if (!server) return -1;
    if (n < 0) n = 0;
    if (n > 128) n = 128;  // 上限保护
    server->engine_threads_cfg = n;
    return 0;
}

// P6: 设置总连接预算（按 engine_count 均分到每实例 ring cap）
// 0 = 自动（ncpu*64）；在 nl_web_start 前调用生效。
int nl_web_set_max_conns(nl_web_server_t* server, int total) {
    if (!server) return -1;
    if (total < 0) total = 0;
    server->max_conns_cfg = total;
    return 0;
}

// P7: 设置连接空闲超时（ms），防 slowloris；0 = 默认 30s
int nl_web_set_idle_timeout(nl_web_server_t* server, int ms) {
    if (!server) return -1;
    if (ms < 0) ms = 0;
    server->idle_timeout_ms = ms;
    return 0;
}

// P5: 回退到 legacy worker 池（过渡期开关）；enable=1 时 nl_web_start 走 worker 池而非引擎
int nl_web_force_legacy_pool(nl_web_server_t* server, int enable) {
    if (!server) return -1;
    server->force_legacy_pool = enable ? 1 : 0;
    return 0;
}

// 监听地址族模式（须在 nl_web_start 之前设置）。
int nl_web_set_listen_mode(nl_web_server_t* server, nl_web_listen_mode_t mode) {
    if (!server || __atomic_load_n(&server->running, __ATOMIC_ACQUIRE)) return NL_EINVAL;
    if (mode != NL_WEB_LISTEN_DUAL && mode != NL_WEB_LISTEN_V4 &&
        mode != NL_WEB_LISTEN_V6 && mode != NL_WEB_LISTEN_ALL)
        return NL_EINVAL;
    server->listen_mode = (int)mode;   /* 与 NL_PX_LISTEN_* 数值一致 */
    return NL_OK;
}

void nl_web_stop(nl_web_server_t* server) {
    if (!server || !__atomic_load_n(&server->running, __ATOMIC_RELAXED)) return;

    /* running 置 0 与 worker_maybe_grow 互斥（g_worker_grow_mu）：
     * 保证 grow 的 create/count++ 落在 join 读 count 之前，不漏 join */
    pthread_mutex_lock(&g_worker_grow_mu);
    __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_worker_grow_mu);

    // 第188轮：先 join 伸缩监督线程（它会再做最后一轮 reap），再 join 引擎线程
    if (server->scaler_alive) {
        pthread_join(server->scaler_thread, NULL);
        server->scaler_alive = 0;
    }

    pr_wake_all(server); /* scaler 已停止，先唤醒所有实例，再逐个 join */
    if (server->thread) {
        pthread_join(server->thread, NULL);
        server->thread = 0;
    }

    // P6: join 全部引擎线程（含退役排空中实例；已被 reap join 过的句柄为 0，跳过）。
    // P12 TSan 修复：必须先 join 引擎线程，再兜底清理 epfd/up_pool——
    // 原先先 close(epfd)/pool_destroy 再 join，引擎线程仍在 epoll_ctl/pool_reap，
    // 属 use-after-free 竞争（TSan 报 7 处均由此顺序错误 + running 非原子引起）。
    if (server->engine_threads && server->engine_count > 0) {
        for (int i = 0; i < server->engine_count; i++) {
            if (server->engine_threads[i]) {
                pthread_join(server->engine_threads[i], NULL);
                server->engine_threads[i] = 0;
            }
        }
        free(server->engine_threads);
        server->engine_threads = NULL;
    }
    // 数据驱动引擎：epfd 由 nl_web_proxy_engine 自行清理并置 -1
    // P6: 多实例时遍历所有引擎（兜底：若引擎异常未清理，强制关闭）
    if (server->engines && server->engine_count > 0) {
        for (int i = 0; i < server->engine_count; i++) {
            nl_web_engine_t* e = &server->engines[i];
            // 第188轮：兜底关闭本实例独占的 listen socket（engine 0 的归 server->sock 统一关）
            if (e->sock >= 0 && e->sock != server->sock) { close(e->sock); }
            e->sock = -1;
            if (e->epfd > 0) { close(e->epfd); e->epfd = -1; }
            if (e->up_pool) { nl_px_pool_destroy(e->up_pool); free(e->up_pool); e->up_pool = NULL; }
        }
    }

    // 清理 worker 线程（兜底：正常情况下 web_server_thread 内已 join）
    for (int i = 0; i < server->worker_count; i++) {
        if (server->workers && server->workers[i]) {
            pthread_join(server->workers[i], NULL);
            server->workers[i] = 0;
        }
    }

    if (server->sock >= 0) {
        close(server->sock);
        server->sock = -1;
    }
}

static void add_web_route(nl_web_server_t* server, const char* path, const char* content, const char* content_type) {
    if (!server || !path || !content) return;
    // content_type 为空时给出默认类型，避免后续 strncpy 解引用空指针
    const char* ctype = content_type ? content_type : "application/octet-stream";
    
    pthread_rwlock_wrlock(&server->mutex);
    nl_web_route_t* route = (nl_web_route_t*)calloc(1, sizeof(nl_web_route_t));
    if (route) {
        strncpy(route->path, path, sizeof(route->path) - 1);
        route->path[sizeof(route->path) - 1] = '\0';
        route->content_size = strlen(content);
        route->content = (char*)malloc(route->content_size + 1);
        if (route->content) {
            strcpy(route->content, content);
        }
        strncpy(route->content_type, ctype, sizeof(route->content_type) - 1);
        route->content_type[sizeof(route->content_type) - 1] = '\0';
        route->type = NL_ROUTE_TYPE_CONTENT;  // Default: static content
        route->file_path[0] = '\0';
        route->redirect_url[0] = '\0';
        route->next = server->routes;
        server->routes = route;
        nl_route_hash_insert_simple(server, route);
    }
    pthread_rwlock_unlock(&server->mutex);
}

void nl_web_add_html(nl_web_server_t* server, const char* path, const char* html) {
    add_web_route(server, path, html, "text/html");
}

void nl_web_add_vue(nl_web_server_t* server, const char* path, const char* vue_code) {
    char full_html[32768];
    snprintf(full_html, sizeof(full_html),
        "<!DOCTYPE html>\n"
        "<html><head><title>NetLeaf Vue</title>\n"
        "%s"
        "%s"
        "</head><body>\n"
        "<div id=\"app\">\n"
        "%s\n"
        "</div>\n"
        "<script>\n"
        "const { createApp, ref, reactive } = Vue;\n"
        "createApp({\n"
        "  setup() {\n"
        "    return { }\n"
        "  }\n"
        "}).mount('#app');\n"
        "</script>\n"
        "</body></html>",
        nl_responsive_css, nl_vue_cdn, vue_code);
    add_web_route(server, path, full_html, "text/html");
}

void nl_web_set_encoding(nl_web_server_t* server, const char* encoding) {
    if (!server || !encoding) return;
    strncpy(server->encoding, encoding, sizeof(server->encoding) - 1);
}

void nl_web_add_html_with_vars(nl_web_server_t* server, const char* path, const char* html, const char** vars, const char** values, int count) {
    if (!server || !path || !html) return;
    
    char* substituted = nl_substitute_variables(html, vars, values, count);
    if (substituted) {
        add_web_route(server, path, substituted, "text/html");
        free(substituted);
    }
}

void nl_web_add_vue_with_vars(nl_web_server_t* server, const char* path, const char* vue_code, const char** vars, const char** values, int count) {
    if (!server || !path || !vue_code) return;
    
    char* substituted = nl_substitute_variables(vue_code, vars, values, count);
    if (substituted) {
        char full_html[32768];
        snprintf(full_html, sizeof(full_html),
            "<!DOCTYPE html>\n"
            "<html><head><title>NetLeaf Vue</title>\n"
            "%s"
            "%s"
            "</head><body>\n"
            "<div id=\"app\">\n"
            "%s\n"
            "</div>\n"
            "<script>\n"
            "const { createApp, ref, reactive } = Vue;\n"
            "createApp({\n"
            "  setup() {\n"
            "    return { }\n"
            "  }\n"
            "}).mount('#app');\n"
            "</script>\n"
            "</body></html>",
            nl_responsive_css, nl_vue_cdn, substituted);
        add_web_route(server, path, full_html, "text/html");
        free(substituted);
    }
}

void nl_web_add_json(nl_web_server_t* server, const char* path, const char* json) {
    add_web_route(server, path, json, "application/json");
}

// Add HTML from external file (hot reload support)
int nl_web_add_html_file(nl_web_server_t* server, const char* path, const char* file_path) {
    if (!server || !path || !file_path) return NL_EINVAL;

    // Get absolute path（realpath 要求缓冲区 >= PATH_MAX）
    char abs_path[PATH_MAX];
    if (realpath(file_path, abs_path) == NULL) {
        strncpy(abs_path, file_path, sizeof(abs_path) - 1);
    }
    abs_path[sizeof(abs_path) - 1] = '\0';
    
    // Verify file exists
    FILE* fp = fopen(abs_path, "rb");
    if (!fp) {
        nl_log(NL_LOG_ERROR, "Web: file route source not found: %s", abs_path);
        return NL_EFILE;
    }
    fclose(fp);
    
    pthread_rwlock_wrlock(&server->mutex);
    nl_web_route_t* route = (nl_web_route_t*)calloc(1, sizeof(nl_web_route_t));
    if (!route) {
        pthread_rwlock_unlock(&server->mutex);
        return NL_ENOMEM;
    }
    
    strncpy(route->path, path, sizeof(route->path) - 1);
    route->path[sizeof(route->path) - 1] = '\0';
    strncpy(route->file_path, abs_path, sizeof(route->file_path) - 1);
    route->file_path[sizeof(route->file_path) - 1] = '\0';
    strncpy(route->content_type, "text/html", sizeof(route->content_type) - 1);
    route->type = NL_ROUTE_TYPE_FILE;
    route->content = NULL;
    route->content_size = 0;
    route->redirect_url[0] = '\0';
    route->next = server->routes;
    server->routes = route;
    nl_route_hash_insert_simple(server, route);
    pthread_rwlock_unlock(&server->mutex);
    
    nl_log(NL_LOG_INFO, "Web: added HTML file route %s -> %s (hot reload)", path, abs_path);
    return NL_OK;
}

// Add Vue from external file (hot reload support)
int nl_web_add_vue_file(nl_web_server_t* server, const char* path, const char* file_path) {
    if (!server || !path || !file_path) return NL_EINVAL;

    char abs_path[PATH_MAX];
    if (realpath(file_path, abs_path) == NULL) {
        strncpy(abs_path, file_path, sizeof(abs_path) - 1);
    }
    abs_path[sizeof(abs_path) - 1] = '\0';
    
    FILE* fp = fopen(abs_path, "rb");
    if (!fp) {
        nl_log(NL_LOG_ERROR, "Web: file route source not found: %s", abs_path);
        return NL_EFILE;
    }
    fclose(fp);
    
    pthread_rwlock_wrlock(&server->mutex);
    nl_web_route_t* route = (nl_web_route_t*)calloc(1, sizeof(nl_web_route_t));
    if (!route) {
        pthread_rwlock_unlock(&server->mutex);
        return NL_ENOMEM;
    }
    
    strncpy(route->path, path, sizeof(route->path) - 1);
    route->path[sizeof(route->path) - 1] = '\0';
    strncpy(route->file_path, abs_path, sizeof(route->file_path) - 1);
    route->file_path[sizeof(route->file_path) - 1] = '\0';
    strncpy(route->content_type, "text/html", sizeof(route->content_type) - 1);
    route->type = NL_ROUTE_TYPE_FILE;
    route->content = NULL;
    route->content_size = 0;
    route->redirect_url[0] = '\0';
    route->next = server->routes;
    server->routes = route;
    nl_route_hash_insert_simple(server, route);
    pthread_rwlock_unlock(&server->mutex);
    
    nl_log(NL_LOG_INFO, "Web: added Vue file route %s -> %s (hot reload)", path, abs_path);
    return NL_OK;
}

// Add JSON from external file (hot reload support)
int nl_web_add_json_file(nl_web_server_t* server, const char* path, const char* file_path) {
    if (!server || !path || !file_path) return NL_EINVAL;

    char abs_path[PATH_MAX];
    if (realpath(file_path, abs_path) == NULL) {
        strncpy(abs_path, file_path, sizeof(abs_path) - 1);
    }
    abs_path[sizeof(abs_path) - 1] = '\0';
    
    FILE* fp = fopen(abs_path, "rb");
    if (!fp) {
        nl_log(NL_LOG_ERROR, "Web: file route source not found: %s", abs_path);
        return NL_EFILE;
    }
    fclose(fp);
    
    pthread_rwlock_wrlock(&server->mutex);
    nl_web_route_t* route = (nl_web_route_t*)calloc(1, sizeof(nl_web_route_t));
    if (!route) {
        pthread_rwlock_unlock(&server->mutex);
        return NL_ENOMEM;
    }
    
    strncpy(route->path, path, sizeof(route->path) - 1);
    route->path[sizeof(route->path) - 1] = '\0';
    strncpy(route->file_path, abs_path, sizeof(route->file_path) - 1);
    route->file_path[sizeof(route->file_path) - 1] = '\0';
    strncpy(route->content_type, "application/json", sizeof(route->content_type) - 1);
    route->type = NL_ROUTE_TYPE_FILE;
    route->content = NULL;
    route->content_size = 0;
    route->redirect_url[0] = '\0';
    route->next = server->routes;
    server->routes = route;
    nl_route_hash_insert_simple(server, route);
    pthread_rwlock_unlock(&server->mutex);
    
    nl_log(NL_LOG_INFO, "Web: added JSON file route %s -> %s (hot reload)", path, abs_path);
    return NL_OK;
}

// Add HTTP 302 temporary redirect
void nl_web_add_redirect(nl_web_server_t* server, const char* path, const char* target_url) {
    nl_web_add_redirect_302(server, path, target_url);
}

void nl_web_add_redirect_302(nl_web_server_t* server, const char* path, const char* target_url) {
    if (!server || !path || !target_url) return;
    
    pthread_rwlock_wrlock(&server->mutex);
    nl_web_route_t* route = (nl_web_route_t*)calloc(1, sizeof(nl_web_route_t));
    if (route) {
        strncpy(route->path, path, sizeof(route->path) - 1);
        route->path[sizeof(route->path) - 1] = '\0';
        strncpy(route->redirect_url, target_url, sizeof(route->redirect_url) - 1);
        route->redirect_url[sizeof(route->redirect_url) - 1] = '\0';
        strncpy(route->content_type, "text/html", sizeof(route->content_type) - 1);
        route->type = NL_ROUTE_TYPE_REDIRECT;
        route->content = NULL;
        route->content_size = 0;
        route->file_path[0] = '\0';
        route->next = server->routes;
        server->routes = route;
        nl_route_hash_insert_simple(server, route);
    }
    pthread_rwlock_unlock(&server->mutex);
    
    nl_log(NL_LOG_INFO, "Web: added redirect %s -> %s (302)", path, target_url);
}

/* 第206轮：注册 WebSocket 端点（HTTP/WS 同端口）。路径精确匹配（查表时剥
 * query），仅引擎路径支持升级；升级失败按普通路由处理（plan 未命中回 404）。 */
int nl_web_add_ws(nl_web_server_t* server, const char* path,
                  nl_web_ws_on_message on_message, nl_web_ws_on_close on_close,
                  void* user_data) {
    if (!server || !path || !path[0]) return NL_EINVAL;

    pthread_rwlock_wrlock(&server->mutex);
    nl_web_route_t* route = (nl_web_route_t*)calloc(1, sizeof(nl_web_route_t));
    if (!route) {
        pthread_rwlock_unlock(&server->mutex);
        return NL_ENOMEM;
    }
    strncpy(route->path, path, sizeof(route->path) - 1);
    route->path[sizeof(route->path) - 1] = '\0';
    route->type = NL_ROUTE_TYPE_WS;
    route->content = NULL;
    route->content_size = 0;
    route->file_path[0] = '\0';
    route->ws_on_message = on_message;
    route->ws_on_close = on_close;
    route->ws_user_data = user_data;
    route->next = server->routes;
    server->routes = route;
    nl_route_hash_insert_simple(server, route);
    pthread_rwlock_unlock(&server->mutex);
    return NL_OK;
}

void nl_web_set_redirect_type(nl_web_server_t* server, nl_redirect_type_t type) {
    if (!server) return;
    if (type != NL_REDIRECT_PERMANENT && type != NL_REDIRECT_TEMPORARY) {
        nl_log(NL_LOG_WARN, "Web: set_redirect_type invalid %d, keeping %d",
               (int)type, (int)server->redirect_type);
        return;
    }
    pthread_rwlock_wrlock(&server->mutex);
    server->redirect_type = type;
    pthread_rwlock_unlock(&server->mutex);
}

nl_redirect_type_t nl_web_get_redirect_type(nl_web_server_t* server) {
    if (!server) return NL_REDIRECT_TEMPORARY;
    pthread_rwlock_wrlock(&server->mutex);
    nl_redirect_type_t t = server->redirect_type;
    pthread_rwlock_unlock(&server->mutex);
    return t;
}

// 解析 upstream 字符串为 host + port + protocol（支持 scheme 前缀或默认端口）
// 第195轮：新增 uri_out —— authority 之后的第一个 '/' 起为上游 URI 部分
// （如 http://backend/v1/ 的 "/v1/"），供目录转发的 proxy_pass URI 拼接使用。
// 返回 0 成功，-1 失败。host/port/uri 由调用方提供足够缓冲。
static int nl_parse_upstream(const char* upstream, char* host, size_t host_size,
                             int* port_out, nl_proxy_protocol_t* proto_out,
                             char* uri_out, size_t uri_cap) {
    if (!upstream || upstream[0] == '\0') return -1;
    if (uri_out && uri_cap > 0) uri_out[0] = '\0';

    const char* p = upstream;
    nl_proxy_protocol_t proto = NL_PROXY_HTTP;

    if (strncmp(p, "https://", 8) == 0) {
        proto = NL_PROXY_HTTPS;
        p += 8;
    } else if (strncmp(p, "http://", 7) == 0) {
        proto = NL_PROXY_HTTP;
        p += 7;
    } else if (strncmp(p, "tcp://", 6) == 0) {
        proto = NL_PROXY_TCP;
        p += 6;
    }

    // 分离 authority 与 URI（第一个 '/' 起为 URI；IPv6 [::1]:8080 不含 '/' 不受影响）
    const char* slash = strchr(p, '/');
    char host_port[512];
    size_t len = slash ? (size_t)(slash - p) : strlen(p);
    if (len >= sizeof(host_port)) len = sizeof(host_port) - 1;
    memcpy(host_port, p, len);
    host_port[len] = '\0';
    if (slash && uri_out && uri_cap > 0) snprintf(uri_out, uri_cap, "%s", slash);

    int port = 0;
    char* colon = strrchr(host_port, ':');
    char* host_end = host_port;
    if (colon && colon != host_port) {
        *colon = '\0';
        host_end = host_port;
        port = atoi(colon + 1);
        if (port <= 0) port = 0;
    }

    if (port == 0) {
        // 未显式指定端口：按协议取默认端口
        if (proto == NL_PROXY_HTTPS) port = 443;
        else port = 80;
    }

    snprintf(host, host_size, "%s", host_end);
    *port_out = port;
    *proto_out = proto;
    return 0;
}

// 数据驱动反向代理：将 path 路径的请求转发至上游（http/https/tcp）
// 共享的路由创建实现（第195轮抽出，供精确/目录两个 API 复用）
static int nl_web_add_proxy_common(nl_web_server_t* server, const char* path,
                                   const char* upstream, int is_prefix) {
    if (!server || !path || !upstream) return NL_EINVAL;

    char host[512];
    int port = 0;
    nl_proxy_protocol_t proto = NL_PROXY_HTTP;
    char up_uri[256];
    if (nl_parse_upstream(upstream, host, sizeof(host), &port, &proto,
                          up_uri, sizeof(up_uri)) != 0) {
        return NL_EINVAL;
    }

    pthread_rwlock_wrlock(&server->mutex);
    nl_web_route_t* route = (nl_web_route_t*)calloc(1, sizeof(nl_web_route_t));
    if (route) {
        strncpy(route->path, path, sizeof(route->path) - 1);
        route->path[sizeof(route->path) - 1] = '\0';
        // 上游地址统一存 host:port（不带 scheme），protocol 单独存放
        /* 有界拼接（防 -Wformat-truncation）：host 过长放不下时截断 host 段 */
        {
            char hbuf[64];
            int hn = snprintf(hbuf, sizeof(hbuf), "%s", host);
            if (hn < 0) hn = 0;
            if ((size_t)hn >= sizeof(hbuf)) hn = (int)sizeof(hbuf) - 1;
            snprintf(route->upstream, sizeof(route->upstream), "%.*s:%d", hn, hbuf, port);
        }
        route->protocol = proto;
        route->type = NL_ROUTE_TYPE_PROXY;
        route->is_prefix = (unsigned char)(is_prefix ? 1 : 0);
        snprintf(route->up_uri, sizeof(route->up_uri), "%s", up_uri);
        route->content = NULL;
        route->content_size = 0;
        route->file_path[0] = '\0';
        route->redirect_url[0] = '\0';
        route->next = server->routes;
        server->routes = route;
        nl_route_hash_insert_simple(server, route);
        pthread_rwlock_unlock(&server->mutex);
        nl_log(NL_LOG_INFO, "Web: added proxy route %s -> %s%s%s (%d)", path, route->upstream,
               up_uri[0] ? " " : "", up_uri[0] ? up_uri : "", port);
        return NL_OK;
    }
    pthread_rwlock_unlock(&server->mutex);
    return NL_ENOMEM;
}

int nl_web_add_proxy(nl_web_server_t* server, const char* path, const char* upstream) {
    return nl_web_add_proxy_common(server, path, upstream, 0);
}

/* 第205轮 CONNECT：注册允许的隧道目标白名单（host 精确匹配不区分大小写，
 * port=0 任意端口；空名单拒绝所有 CONNECT）。最多 16 条，超出返回 -1。 */
int nl_web_connect_allow(nl_web_server_t* server, const char* host, int port) {
    if (!server || !host || !host[0]) return -1;
    /* 第206轮去重：登记主体统一走 nl_px_connect_allow_add（三平台同一份），锁留平台层 */
    int rc;
    pthread_rwlock_wrlock(&server->mutex);
    rc = nl_px_connect_allow_add(server->connect_allow_host, server->connect_allow_port,
                                 &server->connect_allow_cnt, NL_CONNECT_ALLOW_MAX,
                                 host, port);
    pthread_rwlock_unlock(&server->mutex);
    return rc;
}

// 第195轮：目录（前缀）转发 —— nginx `location <prefix> { proxy_pass ... }` 语义。
// 命中规则：精确匹配优先，其余按最长前缀选择；upstream 可带 URI
// （http://backend/v1/）命中后剥离前缀拼接，不带则完整路径原样透传。
int nl_web_add_proxy_dir(nl_web_server_t* server, const char* prefix, const char* upstream) {
    if (!prefix || prefix[0] != '/') return NL_EINVAL;   // 目录前缀必须是绝对路径
    return nl_web_add_proxy_common(server, prefix, upstream, 1);
}

// 第203轮：目录/文件端点 —— 端点即根。
//   target 为目录：端点下任意路径映射到目录内（端点内 "../" 被 clamp 保持
//     在该目录中，既不逃逸出端点目录，也不允许跳出端点前缀到达全局路径）；
//   target 为文件：端点下任意请求都服务该文件（文件即根）。
// 与 nl_web_add_html_file（精确 FILE 路由）的区别：后者按整条 URL 精确匹配，
// 本 API 按前缀接管端点下所有子路径。
int nl_web_add_dir(nl_web_server_t* server, const char* prefix, const char* target) {
    if (!server || !prefix || !target || !target[0]) return NL_EINVAL;
    if (prefix[0] != '/') return NL_EINVAL;               // 端点前缀必须是绝对路径

    pthread_rwlock_wrlock(&server->mutex);
    nl_web_route_t* route = (nl_web_route_t*)calloc(1, sizeof(nl_web_route_t));
    if (!route) {
        pthread_rwlock_unlock(&server->mutex);
        return NL_ENOMEM;
    }
    // 前缀规范化：去尾部 '/'（"/web/" → "/web"），保证字面前缀匹配与
    // pl_dir_resolve 的字面剥前缀一致；规范化后拒绝根 "/"（会吞掉所有路由）
    snprintf(route->path, sizeof(route->path), "%s", prefix);
    size_t pl = strlen(route->path);
    while (pl > 1 && route->path[pl - 1] == '/') route->path[--pl] = '\0';
    if (route->path[1] == '\0') {
        free(route);
        pthread_rwlock_unlock(&server->mutex);
        return NL_EINVAL;
    }
    snprintf(route->file_path, sizeof(route->file_path), "%s", target);  // 端点根（目录或文件）
    route->type = NL_ROUTE_TYPE_DIR;
    route->is_prefix = 1;                                // 前缀接管端点下子路径
    route->next = server->routes;
    server->routes = route;
    nl_route_hash_insert_simple(server, route);
    pthread_rwlock_unlock(&server->mutex);
    nl_log(NL_LOG_INFO, "Added dir endpoint: %s -> %s", route->path, route->file_path);
    return NL_OK;
}

// Runtime route management APIs (v2.2.2)

int nl_web_add_route(nl_web_server_t* server, const char* path, const char* content, const char* content_type) {
    if (!server || !path || !content) return NL_EINVAL;
    
    pthread_rwlock_wrlock(&server->mutex);
    nl_web_route_t* route = (nl_web_route_t*)calloc(1, sizeof(nl_web_route_t));
    if (route) {
        strncpy(route->path, path, sizeof(route->path) - 1);
        route->path[sizeof(route->path) - 1] = '\0';
        route->content_size = strlen(content);
        route->content = (char*)malloc(route->content_size + 1);
        if (!route->content) {
            free(route);
            pthread_rwlock_unlock(&server->mutex);
            return NL_ENOMEM;
        }
        strcpy(route->content, content);
        strncpy(route->content_type, content_type, sizeof(route->content_type) - 1);
        route->content_type[sizeof(route->content_type) - 1] = '\0';
        route->type = NL_ROUTE_TYPE_CONTENT;
        route->file_path[0] = '\0';
        route->redirect_url[0] = '\0';
        route->next = server->routes;
        server->routes = route;
        nl_route_hash_insert_simple(server, route);
        pthread_rwlock_unlock(&server->mutex);
        nl_log(NL_LOG_INFO, "Web: added route %s", path);
        return NL_OK;
    }
    pthread_rwlock_unlock(&server->mutex);
    return NL_ENOMEM;
}

nl_status_t nl_web_add_route_handler(nl_web_server_t* server, int method,
                                     const char* pattern,
                                     nl_rest_handler_t handler,
                                     void* userdata) {
    if (!server || !pattern || !handler) return NL_EINVAL;
    pthread_rwlock_wrlock(&server->mutex);
    if (!server->rest) {
        server->rest = nl_rest_router_create();
        if (!server->rest) {
            pthread_rwlock_unlock(&server->mutex);
            return NL_ENOMEM;
        }
    }
    nl_status_t rc = nl_rest_add(server->rest, method, pattern, handler, userdata);
    pthread_rwlock_unlock(&server->mutex);
    if (rc == NL_OK) nl_log(NL_LOG_INFO, "Web: REST route %s %s added",
                            method == NL_REST_ANY ? "ANY" : nl_px_method_name(method),
                            pattern);
    return rc;
}

void nl_web_set_access(nl_web_server_t* server, nl_access_t* acc) {
    if (!server) return;
    pthread_rwlock_wrlock(&server->mutex);
    if (!server->rest) server->rest = nl_rest_router_create();
    if (server->rest) nl_rest_set_access(server->rest, acc);
    pthread_rwlock_unlock(&server->mutex);
}

int nl_web_remove_route(nl_web_server_t* server, const char* path) {
    if (!server || !path) return NL_EINVAL;
    
    pthread_rwlock_wrlock(&server->mutex);
    nl_web_route_t** pp = &server->routes;
    while (*pp) {
        if (strcmp((*pp)->path, path) == 0) {
            nl_web_route_t* target = *pp;
            *pp = target->next;
            if (target->content) free(target->content);
            nl_file_cache_retire(target->fcache);
            free(target);
            // 路由已删除，重建 hash 表以剔除指向已释放 route 的指针
            nl_route_hash_rebuild(server);
            pthread_rwlock_unlock(&server->mutex);
            nl_log(NL_LOG_INFO, "Web: removed route %s", path);
            return NL_OK;
        }
        pp = &(*pp)->next;
    }
    pthread_rwlock_unlock(&server->mutex);
    return NL_ENOENT;
}

int nl_web_get_route_count(nl_web_server_t* server) {
    if (!server) return 0;
    
    pthread_rwlock_wrlock(&server->mutex);
    int count = 0;
    nl_web_route_t* route = server->routes;
    while (route) {
        count++;
        route = route->next;
    }
    pthread_rwlock_unlock(&server->mutex);
    return count;
}

int nl_web_list_routes(nl_web_server_t* server, char** paths, int max_paths) {
    if (!server || !paths) return NL_EINVAL;
    
    pthread_rwlock_wrlock(&server->mutex);
    int count = 0;
    nl_web_route_t* route = server->routes;
    while (route) {
        if (count < max_paths && paths[count]) {
            strncpy(paths[count], route->path, 256);
            paths[count][255] = '\0';
        }
        count++;
        route = route->next;
    }
    pthread_rwlock_unlock(&server->mutex);
    return count;
}

int nl_web_update_route(nl_web_server_t* server, const char* path, const char* content, const char* content_type) {
    if (!server || !path || !content) return NL_EINVAL;
    
    pthread_rwlock_wrlock(&server->mutex);
    nl_web_route_t* route = server->routes;
    while (route) {
        if (strcmp(route->path, path) == 0) {
            if (route->type != NL_ROUTE_TYPE_REDIRECT && route->type != NL_ROUTE_TYPE_FILE) {
                if (route->content) free(route->content);
                route->content_size = strlen(content);
                route->content = (char*)malloc(route->content_size + 1);
                if (!route->content) {
                    pthread_rwlock_unlock(&server->mutex);
                    return NL_ERROR;
                }
                strcpy(route->content, content);
                if (content_type) {
                    strncpy(route->content_type, content_type, sizeof(route->content_type) - 1);
                    route->content_type[sizeof(route->content_type) - 1] = '\0';
                }
            }
            pthread_rwlock_unlock(&server->mutex);
            nl_log(NL_LOG_INFO, "Web: updated route %s", path);
            return NL_OK;
        }
        route = route->next;
    }
    pthread_rwlock_unlock(&server->mutex);
    return NL_ENOENT;
}

void nl_web_stop_by_port(int port) {
    pthread_mutex_lock(&g_web_servers_mutex);
    struct nl_web_server* server = g_web_servers;
    while (server) {
        if (server->port == port) {
            pthread_mutex_unlock(&g_web_servers_mutex);
            nl_web_destroy(server);
            return;
        }
        server = server->next;
    }
    pthread_mutex_unlock(&g_web_servers_mutex);
}

static void cleanup_all_web_servers(void) {
    pthread_mutex_lock(&g_web_servers_mutex);
    while (g_web_servers) {
        struct nl_web_server* server = g_web_servers;
        g_web_servers = server->next;
        
        pthread_mutex_unlock(&g_web_servers_mutex);
        
        if (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
            nl_web_stop(server);
        }
        
        pthread_rwlock_wrlock(&server->mutex);
        nl_web_route_t* route = server->routes;
        while (route) {
            nl_web_route_t* next = route->next;
            if (route->content) free(route->content);
            nl_file_cache_retire(route->fcache);
            free(route);
            route = next;
        }
        pthread_rwlock_unlock(&server->mutex);
        
        pthread_rwlock_destroy(&server->mutex);
        free(server->route_hash);
        free(server->workers);
        if (server->engines) { free(server->engines); server->engines = NULL; }
        free(server->engine_slots);
        free(server);
        
        pthread_mutex_lock(&g_web_servers_mutex);
    }
    pthread_mutex_unlock(&g_web_servers_mutex);
}

void nl_web_set_auto_cleanup(int enable) {
    int prev = __atomic_exchange_n(&g_auto_cleanup_enabled, enable ? 1 : 0, __ATOMIC_ACQ_REL);
    if (enable && !prev) {
        atexit(cleanup_all_web_servers);
    }
}

NL_API void nl_web_enable_auto_encoding(nl_web_server_t* server, int enable) {
    if (!server) return;
    server->auto_encoding_enabled = enable;
}

NL_API int nl_web_is_auto_encoding_enabled(nl_web_server_t* server) {
    if (!server) return 0;
    return server->auto_encoding_enabled;
}

NL_API void nl_web_set_fallback_encoding(nl_web_server_t* server, const char* encoding) {
    if (!server || !encoding) return;
    strncpy(server->fallback_encoding, encoding, sizeof(server->fallback_encoding) - 1);
}

NL_API const char* nl_web_get_negotiated_encoding(nl_web_server_t* server) {
    if (!server) return NULL;
    if (server->auto_encoding_enabled && strlen(server->fallback_encoding) > 0) {
        return server->fallback_encoding;
    }
    return server->encoding;
}

// =========================================
// Error Page API (v2.2.0)
// =========================================

NL_API int nl_web_server_set_error_page(nl_web_server_t* server, int status_code, const char* template_path) {
    if (!server || !template_path) return NL_ERROR_PAGE_NOT_FOUND;
    if (status_code < 100 || status_code > 999) return NL_ERROR_PAGE_NOT_FOUND;
    
    int idx = 0;
    if (status_code == 400) idx = 0;
    else if (status_code == 401) idx = 1;
    else if (status_code == 403) idx = 2;
    else if (status_code == 404) idx = 3;
    else if (status_code == 500) idx = 4;
    else if (status_code == 502) idx = 5;
    else if (status_code == 503) idx = 6;
    else idx = 7;
    
    strncpy(server->error_page_templates[idx], template_path, sizeof(server->error_page_templates[idx]) - 1);
    server->error_page_templates[idx][sizeof(server->error_page_templates[idx]) - 1] = '\0';
    
    return NL_ERROR_PAGE_OK;
}

NL_API int nl_web_server_enable_error_suggestions(nl_web_server_t* server, int enable) {
    if (!server) return 0;
    server->error_suggestions_enabled = enable ? 1 : 0;
    return 1;
}

NL_API int nl_web_server_is_error_suggestions_enabled(nl_web_server_t* server) {
    if (!server) return 0;
    return server->error_suggestions_enabled;
}
