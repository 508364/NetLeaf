/**
 * @file netleaf_linkagg_core.c
 * @brief LinkAgg 共享核心实现（三平台共用一份代码）
 *
 * 反向链路聚合模型：
 *   - 监听端口收到的请求不再由 NetLeaf 主动派发给后端，而是按后端端点放入
 *     数据池（每后端一个 FIFO 队列）。
 *   - 服务端宿主程序通过 nl_lagg_pull()（进程内）或数据池 IPC 服务
 *     （跨进程，FETCH/RESP 文本协议）主动拉取属于自己的请求并回送响应。
 *   - 客户端等待宿主响应：超时后重试一次，仍超时则把该端点标记为异常并
 *     返回 503；宿主成功拉取/响应后自动恢复正常。
 *
 * 平台差异被收敛到本文件顶部的 socket / thread 适配层，不再按平台复制实现。
 */
#define _GNU_SOURCE

#include "netleaf_linkagg.h"
#include "netleaf_linkagg_internal.h"
#include "common/nl_px_io.h"
#include "common/nl_reactor.h"
#include "netleaf.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <time.h>

#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <process.h>
    typedef SOCKET nl_lagg_sock_t;
    #define NL_LAGG_SOCK_INVALID INVALID_SOCKET
    #define NL_LAGG_SOCK_CLOSE(s)  closesocket(s)
#else
    #include <unistd.h>
#include <signal.h>
    #include <errno.h>
    #include <fcntl.h>
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <netinet/tcp.h>
    #include <arpa/inet.h>
    typedef int nl_lagg_sock_t;
    #define NL_LAGG_SOCK_INVALID (-1)
    #define NL_LAGG_SOCK_CLOSE(s)  close(s)
#endif

#define NL_LAGG_MAX_EVENTS 64
#define NL_LAGG_RECV_TIMEOUT_MS 3000
#define NL_LAGG_BACKEND_TIMEOUT_MS 5000
#define NL_LAGG_MAX_HEADER_BYTES 16384
#define NL_LAGG_MAX_REQUEST_LIMIT (8u * 1024u * 1024u)
#define NL_LAGG_MAX_RESPONSE_BYTES (8u * 1024u * 1024u)
#define NL_LAGG_IO_CHUNK 8192

// ------------------------------------------------------------------
// 线程适配
// ------------------------------------------------------------------
#ifdef _WIN32
    typedef LPTHREAD_START_ROUTINE nl_lagg_thread_fn;
    #define NL_LAGG_THREAD_FN(name) static DWORD WINAPI name(LPVOID arg)
    #define NL_LAGG_THREAD_RET return 0
    #define NL_LAGG_THREAD_CALL(name, arg) name(arg)
#else
    typedef void* (*nl_lagg_thread_fn)(void*);
    #define NL_LAGG_THREAD_FN(name) static void* name(void* arg)
    #define NL_LAGG_THREAD_RET return NULL
    #define NL_LAGG_THREAD_CALL(name, arg) name(arg)
#endif

static nl_lagg_thread_t nl_lagg_thread_start(nl_lagg_thread_fn fn, void* arg) {
#ifdef _WIN32
    return CreateThread(NULL, 0, fn, arg, 0, NULL);
#else
    pthread_t t;
    if (pthread_create(&t, NULL, fn, arg) != 0) return NL_LAGG_THREAD_INVALID;
    return t;
#endif
}

static void nl_lagg_thread_detach(nl_lagg_thread_t t) {
    if (t == NL_LAGG_THREAD_INVALID) return;
#ifdef _WIN32
    CloseHandle(t);
#else
    pthread_detach(t);
#endif
}

static void nl_lagg_thread_join(nl_lagg_thread_t t) {
    if (t == NL_LAGG_THREAD_INVALID) return;
#ifdef _WIN32
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
#else
    pthread_join(t, NULL);
#endif
}

static long long nl_lagg_now_ms(void) {
#ifdef _WIN32
    return (long long)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

// 条件变量等待：最多 timeout_ms（WIN 返回 0 成功，POSIX 0 成功）
static int nl_lagg_cond_timedwait(nl_lagg_cond_t* c, nl_lagg_mutex_t* m, int timeout_ms) {
#ifdef _WIN32
    return SleepConditionVariableCS(c, m, (DWORD)timeout_ms) ? 0 : -1;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    return pthread_cond_timedwait(c, m, &ts);
#endif
}

// ------------------------------------------------------------------
// Socket 适配
// ------------------------------------------------------------------
#ifdef _WIN32
/* TSan 同类修复（6a）：static started 无同步，多线程并发首次调用会重复
 * WSAStartup 并竞争标志；改 INIT_ONCE 线程安全一次性初始化。 */
static INIT_ONCE g_lagg_wsa_once = INIT_ONCE_STATIC_INIT;
static LONG g_lagg_wsa_rc = 0;
static BOOL CALLBACK nl_lagg_wsa_init_cb(PINIT_ONCE o, PVOID p, PVOID* c) {
    (void)o; (void)p; (void)c;
    WSADATA wsa;
    g_lagg_wsa_rc = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) ? 0 : -1;
    return TRUE;   /* 失败也标记已执行，保持原"只试一次"语义 */
}
#endif
static int nl_lagg_net_init(void) {
#ifdef _WIN32
    PVOID ctx = NULL;
    (void)InitOnceExecuteOnce(&g_lagg_wsa_once, nl_lagg_wsa_init_cb, NULL, &ctx);
    return (int)g_lagg_wsa_rc;
#else
    return 0;
#endif
}

static int nl_lagg_set_nonblocking(nl_lagg_sock_t s, int enable) {
#ifdef _WIN32
    u_long nb = enable ? 1 : 0;
    return ioctlsocket(s, FIONBIO, &nb);
#else
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) return -1;
    if (enable) flags |= O_NONBLOCK;
    else flags &= ~O_NONBLOCK;
    return fcntl(s, F_SETFL, flags);
#endif
}


static void nl_lagg_set_timeouts(nl_lagg_sock_t s, int recv_ms, int send_ms) {
#ifdef _WIN32
    DWORD v = (DWORD)(recv_ms > 0 ? recv_ms : 0);
    if (recv_ms > 0) setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&v, sizeof(v));
    v = (DWORD)(send_ms > 0 ? send_ms : 0);
    if (send_ms > 0) setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&v, sizeof(v));
#else
    struct timeval tv;
    if (recv_ms > 0) {
        tv.tv_sec = recv_ms / 1000;
        tv.tv_usec = (recv_ms % 1000) * 1000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    if (send_ms > 0) {
        tv.tv_sec = send_ms / 1000;
        tv.tv_usec = (send_ms % 1000) * 1000;
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
#endif
}

/* 空闲超时预算的非阻塞发送：每有进展刷新截止时间，无进展达到预算返回 -1，
 * 不再依赖阻塞 send 可能失控的 SO_SNDTIMEO 语义。返回 0 成功，-1 失败/超时。 */
/* stop 感知（6d）：等待可写切片后检查 server->running；server 可为 NULL。 */
static int nl_lagg_send_all_timeout(nl_lagg_server_t* server, nl_lagg_sock_t s,
                                    const void* data, size_t len, int timeout_ms) {
    const char* p = (const char*)data;
    size_t sent = 0;
    long long deadline = nl_lagg_now_ms() + (timeout_ms > 0 ? timeout_ms : 1);
    while (sent < len) {
        long long remain = deadline - nl_lagg_now_ms();
        if (remain <= 0) return -1;
        int n = (int)send(s, p + sent, (int)(len - sent), 0);
        if (n > 0) {
            sent += (size_t)n;
            deadline = nl_lagg_now_ms() + (timeout_ms > 0 ? timeout_ms : 1);
            continue;
        }
        if (n == 0) return -1;
#ifdef _WIN32
        int err = WSAGetLastError();
        int would_block = (err == WSAEWOULDBLOCK || err == WSAENOBUFS);
#else
        int err = errno;
        int would_block = (err == EAGAIN || err == EWOULDBLOCK || err == EINTR);
#endif
        if (!would_block) return -1;
        if (nl_px_wait_fd((intptr_t)s, NL_PX_WANT_WRITE, (int)remain) <= 0) return -1;
        if (server && !__atomic_load_n(&server->running, __ATOMIC_RELAXED)) return -1;
    }
    return 0;
}

static intptr_t nl_lagg_listen_socket(int port) {
    if (nl_lagg_net_init() != 0) return -1;
    nl_lagg_sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == NL_LAGG_SOCK_INVALID) return -1;

    int opt = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(s, (struct sockaddr*)&addr, sizeof(addr)) != 0 ||
        listen(s, 128) != 0) {
        NL_LAGG_SOCK_CLOSE(s);
        return -1;
    }
    if (nl_lagg_set_nonblocking(s, 1) != 0) { NL_LAGG_SOCK_CLOSE(s); return -1; }
    return (intptr_t)s;
}

// 带 1 秒超时的 accept；返回 -1 表示无连接/停止中
static intptr_t nl_lagg_accept_socket(intptr_t listen_fd, int* running) {
    nl_lagg_sock_t ls = (nl_lagg_sock_t)listen_fd;
    if (nl_px_wait_fd((intptr_t)ls, NL_PX_WANT_READ, 1000) <= 0) {
        return -1;
    }
    if (running && !__atomic_load_n(running, __ATOMIC_RELAXED)) return -1;
    nl_lagg_sock_t c = accept(ls, NULL, NULL);
    if (c == NL_LAGG_SOCK_INVALID) return -1;
    return (intptr_t)c;
}

static intptr_t nl_lagg_connect_to(const char* host, int port, int timeout_ms) {
    if (!host || port <= 0) return -1;
    if (nl_lagg_net_init() != 0) return -1;

    nl_lagg_sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == NL_LAGG_SOCK_INVALID) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        NL_LAGG_SOCK_CLOSE(s);
        return -1;
    }

    nl_lagg_set_nonblocking(s, 1);
    int rc = connect(s, (struct sockaddr*)&addr, sizeof(addr));
    if (rc != 0) {
#ifdef _WIN32
        int in_progress = (WSAGetLastError() == WSAEWOULDBLOCK);
#else
        int in_progress = (errno == EINPROGRESS);
#endif
        if (!in_progress) {
            NL_LAGG_SOCK_CLOSE(s);
            return -1;
        }
        if (nl_px_wait_fd((intptr_t)s, NL_PX_WANT_WRITE, timeout_ms) <= 0) {
            NL_LAGG_SOCK_CLOSE(s);
            return -1;
        }
        int err = 0;
#ifdef _WIN32
        int err_len = sizeof(err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &err_len) != 0 || err != 0) {
#else
        socklen_t err_len = sizeof(err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &err_len) != 0 || err != 0) {
#endif
            NL_LAGG_SOCK_CLOSE(s);
            return -1;
        }
    }
    /* 保持非阻塞：调用方用 nl_px_wait_fd + 空闲超时预算读写，避免阻塞
     * send/recv 在慢对端或大块数据场景失控。 */
    return (intptr_t)s;
}

// 查找一个空闲 TCP 端口（macOS 的 IPC 实现基于 TCP 回环，需要真实端口）
#ifdef __APPLE__
static int nl_lagg_find_free_port(void) {
    if (nl_lagg_net_init() != 0) return 0;
    nl_lagg_sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == NL_LAGG_SOCK_INVALID) return 0;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(s, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        NL_LAGG_SOCK_CLOSE(s);
        return 0;
    }
    int port = 0;
    struct sockaddr_in bound;
#ifdef _WIN32
    int blen = (int)sizeof(bound);
#else
    socklen_t blen = (socklen_t)sizeof(bound);
#endif
    if (getsockname(s, (struct sockaddr*)&bound, &blen) == 0) {
        port = (int)ntohs(bound.sin_port);
    }
    NL_LAGG_SOCK_CLOSE(s);
    return port;
}
#endif // __APPLE__

// ------------------------------------------------------------------
// 小工具
// ------------------------------------------------------------------
static void nl_lagg_copy_str(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static const char* nl_lagg_ci_find(const char* hay, size_t hay_len, const char* needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || hay_len < nlen) return NULL;
    for (size_t i = 0; i + nlen <= hay_len; i++) {
        size_t j = 0;
        while (j < nlen) {
            char a = hay[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            j++;
        }
        if (j == nlen) return hay + i;
    }
    return NULL;
}

// 返回 Content-Length；无该头返回 -1
static long long nl_lagg_parse_content_length(const char* headers, size_t len) {
    const char* p = nl_lagg_ci_find(headers, len, "\r\ncontent-length:");
    if (!p) {
        if (len >= 15 && nl_lagg_ci_find(headers, len, "content-length:") == headers) {
            p = headers; // 极少见：首行即 Content-Length
        } else {
            return -1;
        }
    }
    p = strchr(p, ':');
    if (!p) return -1;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    long long v = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        if (v > (long long)NL_LAGG_MAX_REQUEST_LIMIT) return -1;
        digits++;
        p++;
    }
    return digits ? v : -1;
}

// ------------------------------------------------------------------
// 进程级 ID 注册表互斥量（原先分散在各平台文件中，现共享一份）
// ------------------------------------------------------------------
static nl_lagg_mutex_t g_id_mutex;
static int g_id_mutex_initialized = 0;

/* TSan 同类修复（6a）：原 check-then-init 无同步，多线程并发首次
 * nl_lagg_create/mutex_lock 会双重初始化互斥量（POSIX 下未定义行为）。
 * 改为一次性初始化：Windows 用 INIT_ONCE；POSIX 用 pthread_once。 */
#ifdef _WIN32
static INIT_ONCE g_id_mutex_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK nl_lagg_id_mutex_init_cb(PINIT_ONCE o, PVOID p, PVOID* c) {
    (void)o; (void)p; (void)c;
    NL_LAGG_MUTEX_INIT(&g_id_mutex);
    g_id_mutex_initialized = 1;
    return TRUE;
}
void nl_lagg_init_global_mutex(void) {
    PVOID ctx = NULL;
    (void)InitOnceExecuteOnce(&g_id_mutex_once, nl_lagg_id_mutex_init_cb, NULL, &ctx);
}
#else
static pthread_once_t g_id_mutex_once = PTHREAD_ONCE_INIT;
static void nl_lagg_id_mutex_init_cb(void) {
    NL_LAGG_MUTEX_INIT(&g_id_mutex);
    __atomic_store_n(&g_id_mutex_initialized, 1, __ATOMIC_RELEASE);
}
void nl_lagg_init_global_mutex(void) {
    (void)pthread_once(&g_id_mutex_once, nl_lagg_id_mutex_init_cb);
}
#endif

void nl_lagg_mutex_lock(nl_lagg_mutex_t* m) {
    nl_lagg_init_global_mutex();
    NL_LAGG_MUTEX_LOCK(m);
}

void nl_lagg_mutex_unlock(nl_lagg_mutex_t* m) {
    NL_LAGG_MUTEX_UNLOCK(m);
}

// ------------------------------------------------------------------
// 后端选择 / 健康
// ------------------------------------------------------------------
static int nl_lagg_backend_in_list(nl_lagg_server_t* server, nl_lagg_backend_t* b) {
    nl_lagg_backend_t* it = server->backends;
    while (it) {
        if (it == b) return 1;
        it = it->next;
    }
    return 0;
}

void nl_lagg_backend_mark_healthy(nl_lagg_server_t* server, nl_lagg_backend_t* backend) {
    if (!server || !backend) return;
    NL_LAGG_MUTEX_LOCK(&server->mutex);
    if (nl_lagg_backend_in_list(server, backend)) {
        backend->healthy = 1;
        backend->consecutive_failures = 0;
    }
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
}

void nl_lagg_backend_mark_failed(nl_lagg_server_t* server, nl_lagg_backend_t* backend) {
    if (!server || !backend) return;
    NL_LAGG_MUTEX_LOCK(&server->mutex);
    if (nl_lagg_backend_in_list(server, backend)) {
        backend->healthy = 0;
        backend->consecutive_failures++;
        backend->last_failure_ms = (uint64_t)nl_lagg_now_ms();
    }
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
}

static nl_lagg_backend_t* nl_lagg_select_backend(nl_lagg_server_t* server) {
    if (!server || !server->backends) return NULL;

    NL_LAGG_MUTEX_LOCK(&server->mutex);

    nl_lagg_backend_t* list[NL_LINKAGG_MAX_BACKENDS];
    int n = 0;
    int healthy_count = 0;
    nl_lagg_backend_t* it = server->backends;
    while (it && n < NL_LINKAGG_MAX_BACKENDS) {
        if (it->healthy) healthy_count++;
        list[n++] = it;
        it = it->next;
    }

    // 优先在健康节点中选择；全部异常时仍尝试（否则无法通过流量自愈）
    nl_lagg_backend_t* eligible[NL_LINKAGG_MAX_BACKENDS];
    int m = 0;
    if (healthy_count > 0) {
        for (int i = 0; i < n; i++) {
            if (list[i]->healthy) eligible[m++] = list[i];
        }
    } else {
        for (int i = 0; i < n; i++) eligible[m++] = list[i];
    }

    nl_lagg_backend_t* result = NULL;
    switch (server->policy) {
        case NL_POLICY_ROUND_ROBIN: {
            if (m > 0) {
                int idx = server->current_index % m;
                result = eligible[idx];
                server->current_index = (idx + 1) % m;
            }
            break;
        }
        case NL_POLICY_RANDOM: {
            if (m > 0) result = eligible[(int)(rand() % m)];
            break;
        }
        case NL_POLICY_LEAST_CONNECTIONS: {
            int best = 0x7fffffff;
            for (int i = 0; i < m; i++) {
                int w = eligible[i]->weight > 0 ? eligible[i]->weight : 1;
                int score = eligible[i]->current_connections / w;
                if (score < best) {
                    best = score;
                    result = eligible[i];
                }
            }
            break;
        }
        case NL_POLICY_WEIGHTED_ROUND_ROBIN: {
            long total = 0;
            long best = -1;
            for (int i = 0; i < m; i++) {
                if (eligible[i]->weight > 0) {
                    eligible[i]->current_weight += eligible[i]->weight;
                    total += eligible[i]->weight;
                    if (eligible[i]->current_weight > best) {
                        best = eligible[i]->current_weight;
                        result = eligible[i];
                    }
                }
            }
            if (result) result->current_weight -= total;
            break;
        }
        default:
            if (m > 0) result = eligible[0];
            break;
    }

    if (result) result->current_connections++;
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
    return result;
}

static void nl_lagg_release_backend(nl_lagg_server_t* server, nl_lagg_backend_t* backend) {
    if (!server || !backend) return;
    NL_LAGG_MUTEX_LOCK(&server->mutex);
    if (nl_lagg_backend_in_list(server, backend) && backend->current_connections > 0) {
        backend->current_connections--;
    }
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
}

// ------------------------------------------------------------------
// 请求生命周期（引用计数）
// ------------------------------------------------------------------
static void nl_lagg_request_destroy(nl_lagg_request_t* req) {
    if (!req) return;
    NL_LAGG_COND_DESTROY(&req->cond);
    NL_LAGG_MUTEX_DESTROY(&req->mutex);
    free(req->data);
    free(req->resp);
    free(req);
}

// 调用方不得持有 req->mutex / server->mutex
static void nl_lagg_request_unref(nl_lagg_request_t* req) {
    if (!req) return;
    int destroy = 0;
    NL_LAGG_MUTEX_LOCK(&req->mutex);
    if (--req->refs <= 0) destroy = 1;
    NL_LAGG_MUTEX_UNLOCK(&req->mutex);
    if (destroy) nl_lagg_request_destroy(req);
}

// ------------------------------------------------------------------
// 数据池：入池 / 拉取
// ------------------------------------------------------------------
#ifndef _WIN32
static void nl_lagg_pe_tick(nl_reactor_t* r, void* ud);

/* 新请求入池后立即唤醒等待 ITEM 的池事件 owner；stop/回退由同一把锁
 * 与 running 关闭发布，已入队任务随 pool_reactor 销毁回收。 */
static void nl_lagg_pe_wake(nl_lagg_server_t* s) {
    if (!s || !__atomic_load_n(&s->pool_event_mode, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&s->running, __ATOMIC_RELAXED))
        return;
    NL_LAGG_MUTEX_LOCK(&s->mutex);
    if (__atomic_load_n(&s->pool_event_mode, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&s->running, __ATOMIC_RELAXED) && s->pool_reactor &&
        !__atomic_load_n(&s->pool_wake_pending, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&s->pool_wake_pending, 1, __ATOMIC_RELEASE);
        if (nl_reactor_post(s->pool_reactor, nl_lagg_pe_tick, s) != NL_REACTOR_OK)
            __atomic_store_n(&s->pool_wake_pending, 0, __ATOMIC_RELEASE);
    }
    NL_LAGG_MUTEX_UNLOCK(&s->mutex);
}
#endif

static void nl_lagg_pool_push(nl_lagg_server_t* server, nl_lagg_backend_t* backend,
                              nl_lagg_request_t* req) {
    NL_LAGG_MUTEX_LOCK(&server->mutex);
    req->queued = 1;
    req->backend = backend;
    if (backend->pool_tail) backend->pool_tail->next = req;
    else backend->pool_head = req;
    backend->pool_tail = req;
    backend->pool_count++;
    // 队列引用在入池前已由调用方计入（req->refs = 客户端 + 队列）
    NL_LAGG_COND_SIGNAL(&server->pool_cond);
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
#ifndef _WIN32
    nl_lagg_pe_wake(server);
#endif
}

static int nl_lagg_backend_matches(const nl_lagg_server_t* server,
                                   const nl_lagg_backend_t* backend,
                                   const char* endpoint) {
    if (!endpoint || endpoint[0] == '\0' || strcmp(endpoint, "*") == 0) return 1;
    if (strcmp(backend->endpoint, endpoint) == 0) return 1;
    if (server->port_id[0] && strcmp(server->port_id, endpoint) == 0) return 1;
    return 0;
}

NL_LINKAGG_API nl_lagg_request_t* nl_lagg_pull(nl_lagg_server_t* server,
                                               const char* endpoint,
                                               int timeout_ms) {
    if (!server) return NULL;
    if (timeout_ms < 0) timeout_ms = 0;

    long long start = nl_lagg_now_ms();
    NL_LAGG_MUTEX_LOCK(&server->mutex);
    while (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
        nl_lagg_backend_t* b = server->backends;
        while (b) {
            if (b->type == NL_BACKEND_IPC && b->pool_head &&
                nl_lagg_backend_matches(server, b, endpoint)) {
                nl_lagg_request_t* req = b->pool_head;
                b->pool_head = req->next;
                if (!b->pool_head) b->pool_tail = NULL;
                b->pool_count--;
                req->queued = 0;

                // 已被客户端放弃的条目直接丢弃
                NL_LAGG_MUTEX_LOCK(&req->mutex);
                int aborted = req->aborted;
                NL_LAGG_MUTEX_UNLOCK(&req->mutex);
                if (!aborted) {
                    b->healthy = 1;
                    b->consecutive_failures = 0;
                    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
                    return req;
                }
                // aborted：释放队列引用
                NL_LAGG_MUTEX_UNLOCK(&server->mutex);
                nl_lagg_request_unref(req);
                NL_LAGG_MUTEX_LOCK(&server->mutex);
                break; // 重新扫描
            }
            b = b->next;
        }
        if (b) continue; // 丢弃了一个条目，立即重扫

        long long elapsed = nl_lagg_now_ms() - start;
        if (elapsed >= timeout_ms) break;
        int slice = 100;
        if (timeout_ms - elapsed < slice) slice = (int)(timeout_ms - elapsed);
        nl_lagg_cond_timedwait(&server->pool_cond, &server->mutex, slice > 0 ? slice : 1);
    }
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
    return NULL;
}

static void nl_lagg_fe_tick(nl_reactor_t* r, void* ud);

/* 宿主响应/放弃后立即唤醒事件前端；stop 持有同一把锁禁用发布，
 * 已入队的任务随 reactor 销毁回收，不访问已释放连接。 */
static void nl_lagg_fe_wake(nl_lagg_server_t* s) {
    if (!s || !__atomic_load_n(&s->fe_event_mode, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&s->running, __ATOMIC_RELAXED))
        return;
    NL_LAGG_MUTEX_LOCK(&s->mutex);
    if (__atomic_load_n(&s->fe_event_mode, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&s->running, __ATOMIC_RELAXED) && s->fe_reactor &&
        !__atomic_load_n(&s->fe_wake_pending, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&s->fe_wake_pending, 1, __ATOMIC_RELEASE);
        if (nl_reactor_post(s->fe_reactor, nl_lagg_fe_tick, s) != NL_REACTOR_OK)
            __atomic_store_n(&s->fe_wake_pending, 0, __ATOMIC_RELEASE);
    }
    NL_LAGG_MUTEX_UNLOCK(&s->mutex);
}

NL_LINKAGG_API int nl_lagg_request_get_id(nl_lagg_request_t* req, uint64_t* out_id) {
    if (!req || !out_id) return NL_LINKAGG_ERROR_INVALID_PARAM;
    *out_id = req->id;
    return NL_LINKAGG_OK;
}

NL_LINKAGG_API const char* nl_lagg_request_get_endpoint(nl_lagg_request_t* req) {
    return req ? req->endpoint : NULL;
}

NL_LINKAGG_API const void* nl_lagg_request_get_data(nl_lagg_request_t* req, size_t* out_len) {
    if (!req) return NULL;
    if (out_len) *out_len = req->len;
    return req->data;
}

NL_LINKAGG_API int nl_lagg_request_respond(nl_lagg_request_t* req,
                                           const void* data, size_t len) {
    if (!req) return NL_LINKAGG_ERROR_INVALID_PARAM;
    if (len > NL_LAGG_MAX_RESPONSE_BYTES) return NL_LINKAGG_ERROR_INVALID_PARAM;
    if (len > 0 && !data) return NL_LINKAGG_ERROR_INVALID_PARAM;

    char* copy = NULL;
    if (len > 0) {
        copy = (char*)malloc(len);
        if (!copy) return NL_LINKAGG_ERROR_MEMORY;
        memcpy(copy, data, len);
    }

    int rc = NL_LINKAGG_OK;
    int free_after = 0;
    int notify = 0;
    nl_lagg_server_t* srv = req->server;

    // 先更新健康状态（不持有 req->mutex，避免与拉取路径的加锁顺序冲突）
    if (srv && req->backend) {
        nl_lagg_backend_mark_healthy(srv, req->backend);
    }

    NL_LAGG_MUTEX_LOCK(&req->mutex);
    if (req->responded || req->aborted) {
        rc = req->aborted ? NL_LINKAGG_ERROR_ABORTED : NL_LINKAGG_ERROR;
        free(copy);
        copy = NULL;
    } else {
        free(req->resp);
        req->resp = copy;
        req->resp_len = len;
        req->responded = 1;
        NL_LAGG_COND_SIGNAL(&req->cond);
        if (--req->refs <= 0) free_after = 1;
        notify = 1;
    }
    NL_LAGG_MUTEX_UNLOCK(&req->mutex);
    if (notify) nl_lagg_fe_wake(srv);
    if (free_after) nl_lagg_request_destroy(req);
    return rc;
}

NL_LINKAGG_API void nl_lagg_request_free(nl_lagg_request_t* req) {
    if (!req) return;
    int free_after = 0;
    int aborted_now = 0;
    nl_lagg_server_t* srv = req->server;
    NL_LAGG_MUTEX_LOCK(&req->mutex);
    if (!req->responded && !req->aborted) {
        req->aborted = 1;
        NL_LAGG_COND_SIGNAL(&req->cond);
        aborted_now = 1;
    }
    if (--req->refs <= 0) free_after = 1;
    NL_LAGG_MUTEX_UNLOCK(&req->mutex);
    if (aborted_now) nl_lagg_fe_wake(srv);
    if (free_after) nl_lagg_request_destroy(req);
}

// 客户端等待宿主响应（超时重试 retries 次）
static int nl_lagg_wait_for_response(nl_lagg_request_t* req, int timeout_ms, int retries) {
    if (timeout_ms <= 0) timeout_ms = NL_LINKAGG_PULL_DEFAULT_TIMEOUT_MS;
    if (retries < 0) retries = 0;

    int responded = 0;
    NL_LAGG_MUTEX_LOCK(&req->mutex);
    for (int attempt = 0; attempt <= retries && !req->responded && !req->aborted; attempt++) {
        if (req->server && !__atomic_load_n(&req->server->running, __ATOMIC_RELAXED))
            break;
        long long start = nl_lagg_now_ms();
        while (!req->responded && !req->aborted) {
            if (req->server && !__atomic_load_n(&req->server->running, __ATOMIC_RELAXED))
                break;
            long long elapsed = nl_lagg_now_ms() - start;
            if (elapsed >= timeout_ms) break;
            int slice = timeout_ms - (int)elapsed;
            if (slice > 100) slice = 100;
            nl_lagg_cond_timedwait(&req->cond, &req->mutex, slice > 0 ? slice : 1);
        }
        if (req->server && !__atomic_load_n(&req->server->running, __ATOMIC_RELAXED))
            break;
    }
    responded = req->responded;
    NL_LAGG_MUTEX_UNLOCK(&req->mutex);
    return responded;
}

// 客户端放弃等待：从池中摘除（若仍在队列），设置 aborted 并释放客户端引用
static void nl_lagg_abort_request(nl_lagg_server_t* server, nl_lagg_request_t* req) {
    int pool_ref_released = 0;
    NL_LAGG_MUTEX_LOCK(&server->mutex);
    if (req->queued && req->backend) {
        nl_lagg_backend_t* b = req->backend;
        if (nl_lagg_backend_in_list(server, b) && b->pool_head == req) {
            b->pool_head = req->next;
            if (!b->pool_head) b->pool_tail = NULL;
            b->pool_count--;
            req->queued = 0;
            pool_ref_released = 1;
        } else if (nl_lagg_backend_in_list(server, b)) {
            // 非队首：遍历摘链
            nl_lagg_request_t* prev = b->pool_head;
            while (prev && prev->next != req) prev = prev->next;
            if (prev) {
                prev->next = req->next;
                if (b->pool_tail == req) b->pool_tail = prev;
                b->pool_count--;
                req->queued = 0;
                pool_ref_released = 1;
            }
        } else {
            req->queued = 0; // 后端已被移除，队列随之失效
            pool_ref_released = 1;
        }
    }
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);

    int free_after = 0;
    NL_LAGG_MUTEX_LOCK(&req->mutex);
    if (!req->responded) req->aborted = 1;
    if (pool_ref_released) req->refs--;   // 队列引用
    req->refs--;                          // 客户端引用
    NL_LAGG_COND_BROADCAST(&req->cond);
    if (req->refs <= 0) free_after = 1;
    NL_LAGG_MUTEX_UNLOCK(&req->mutex);
    if (free_after) nl_lagg_request_destroy(req);
}

// ------------------------------------------------------------------
// 前端 HTTP：读取请求 / 转发到 HTTP 后端 / 拉取型后端入池
// ------------------------------------------------------------------
/* stop 感知（6d）：等待切片后检查 server->running，停止时立即结束读取，
 * 不再等满空闲预算；server 可为 NULL（保持独立可用）。 */
static int nl_lagg_read_request(nl_lagg_server_t* server, nl_lagg_sock_t s,
                                char** out_buf, size_t* out_len) {
    size_t cap = NL_LAGG_IO_CHUNK * 2;
    char* buf = (char*)malloc(cap);
    if (!buf) return -1;
    size_t total = 0;
    size_t header_end = 0; // 指向 \r\n\r\n 之后的偏移
    long long body_len = -1;

    /* 非阻塞读 + 空闲超时预算：每轮最多等 500ms，每有进展刷新截止时间；
     * 阻塞对端不再无限占用连接线程。 */
    long long deadline = nl_lagg_now_ms() + NL_LAGG_RECV_TIMEOUT_MS;
    while (1) {
        if (server && !__atomic_load_n(&server->running, __ATOMIC_RELAXED)) break;
        if (total + 1 >= cap) {
            if (cap >= NL_LAGG_MAX_REQUEST_LIMIT) break;
            size_t ncap = cap * 2;
            if (ncap > NL_LAGG_MAX_REQUEST_LIMIT) ncap = NL_LAGG_MAX_REQUEST_LIMIT;
            char* nb = (char*)realloc(buf, ncap);
            if (!nb) break;
            buf = nb;
            cap = ncap;
        }
        int n = (int)recv(s, buf + total, (int)(cap - total - 1), 0);
        if (n <= 0) {
#ifdef _WIN32
            int err = WSAGetLastError();
            int would_block = (n < 0 && (err == WSAEWOULDBLOCK || err == WSAENOBUFS || err == WSAEINTR));
#else
            int err = errno;
            int would_block = (n < 0 && (err == EAGAIN || err == EWOULDBLOCK || err == EINTR));
#endif
            if (!would_block) break;
            long long remain = deadline - nl_lagg_now_ms();
            if (remain <= 0) break;
            int slice = (int)(remain > 500 ? 500 : remain);
            if (nl_px_wait_fd((intptr_t)s, NL_PX_WANT_READ, slice) <= 0) {
                if (nl_lagg_now_ms() >= deadline) break;
            }
            if (server && !__atomic_load_n(&server->running, __ATOMIC_RELAXED)) break;
            continue;
        }
        total += (size_t)n;
        deadline = nl_lagg_now_ms() + NL_LAGG_RECV_TIMEOUT_MS;

        if (header_end == 0) {
            buf[total] = '\0';
            const char* term = nl_lagg_ci_find(buf, total, "\r\n\r\n");
            if (term) {
                header_end = (size_t)(term - buf) + 4;
                if (header_end > NL_LAGG_MAX_HEADER_BYTES) {
                    free(buf);
                    return -1;
                }
                body_len = nl_lagg_parse_content_length(buf, header_end);
            } else if (total > NL_LAGG_MAX_HEADER_BYTES) {
                free(buf);
                return -1;
            }
        }

        if (header_end > 0) {
            if (body_len < 0) break; // 无 Content-Length，视为无 body
            size_t expected = header_end + (size_t)body_len;
            if (total >= expected) break;
        }
    }

    if (total == 0 || header_end == 0) {
        free(buf);
        return -1;
    }
    buf[total] = '\0';
    *out_buf = buf;
    *out_len = total;
    return 0;
}

// 转发请求到 HTTP 后端的监听端口，并把响应流式回传给客户端
/* stop 感知（6d）：转发循环每次等待后检查 server->running，停止时立即收尾。 */
static int nl_lagg_forward_http(nl_lagg_server_t* server, nl_lagg_backend_t* backend,
                                const char* data, size_t len, nl_lagg_sock_t client) {
    if (server && !__atomic_load_n(&server->running, __ATOMIC_RELAXED)) return -1;
    intptr_t fd = nl_lagg_connect_to(backend->host, backend->port, 3000);
    if (fd == -1) return -1;
    nl_lagg_sock_t bs = (nl_lagg_sock_t)fd;

    if (nl_lagg_send_all_timeout(server, bs, data, len, NL_LAGG_BACKEND_TIMEOUT_MS) != 0) {
        NL_LAGG_SOCK_CLOSE(bs);
        return -1;
    }

    size_t header_scan = 0;
    size_t relayed = 0;
    long long content_len = -1;
    size_t header_bytes = 0;
    int header_done = 0;

    char* hdr = (char*)malloc(NL_LAGG_MAX_HEADER_BYTES);
    if (!hdr) {
        NL_LAGG_SOCK_CLOSE(bs);
        return -1;
    }

    char chunk[NL_LAGG_IO_CHUNK];
    long long backend_deadline = nl_lagg_now_ms() + NL_LAGG_BACKEND_TIMEOUT_MS;
    while (1) {
        if (server && !__atomic_load_n(&server->running, __ATOMIC_RELAXED)) break;
        int n = (int)recv(bs, chunk, sizeof(chunk), 0);
        if (n < 0) {
#ifdef _WIN32
            int be = WSAGetLastError();
            int bw = (be == WSAEWOULDBLOCK || be == WSAENOBUFS || be == WSAEINTR);
#else
            int be = errno;
            int bw = (be == EAGAIN || be == EWOULDBLOCK || be == EINTR);
#endif
            if (bw) {
                long long rem = backend_deadline - nl_lagg_now_ms();
                if (rem <= 0) break;
                if (nl_px_wait_fd((intptr_t)bs, NL_PX_WANT_READ,
                                  (int)(rem > 500 ? 500 : rem)) <= 0) {
                    if (nl_lagg_now_ms() >= backend_deadline) break;
                }
                if (server && !__atomic_load_n(&server->running, __ATOMIC_RELAXED)) break;
                continue;
            }
            break;
        }
        if (n == 0) break;
        backend_deadline = nl_lagg_now_ms() + NL_LAGG_BACKEND_TIMEOUT_MS;

        if (!header_done) {
            size_t copy = (size_t)n;
            if (header_scan + copy > NL_LAGG_MAX_HEADER_BYTES) {
                copy = NL_LAGG_MAX_HEADER_BYTES - header_scan;
            }
            memcpy(hdr + header_scan, chunk, copy);
            header_scan += copy;
            const char* term = nl_lagg_ci_find(hdr, header_scan, "\r\n\r\n");
            if (term) {
                header_done = 1;
                header_bytes = (size_t)(term - hdr) + 4;
                content_len = nl_lagg_parse_content_length(hdr, header_bytes);
            }
        }

        if (nl_lagg_send_all_timeout(server, client, chunk, (size_t)n, NL_LAGG_BACKEND_TIMEOUT_MS) != 0) break;
        relayed += (size_t)n;
        if (header_done && content_len >= 0 &&
            relayed >= header_bytes + (size_t)content_len) break;
    }
    free(hdr);
    NL_LAGG_SOCK_CLOSE(bs);
    return relayed > 0 ? 0 : -1;
}

static void nl_lagg_send_status(nl_lagg_sock_t s, int code, const char* reason) {
    char buf[256];
    int n = snprintf(buf, sizeof(buf),
                     "HTTP/1.1 %d %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                     code, reason ? reason : "");
    if (n > 0) nl_lagg_send_all_timeout(NULL, s, buf, (size_t)n, NL_LAGG_RECV_TIMEOUT_MS);
}

// 拉取型后端：入池并等待宿主响应
static void nl_lagg_dispatch_pull(nl_lagg_server_t* server, nl_lagg_backend_t* backend,
                                  char* data, size_t len, nl_lagg_sock_t client) {
    nl_lagg_request_t* req = (nl_lagg_request_t*)calloc(1, sizeof(nl_lagg_request_t));
    if (!req) {
        free(data);
        nl_lagg_send_status(client, 503, "Service Unavailable");
        return;
    }
    NL_LAGG_MUTEX_INIT(&req->mutex);
    NL_LAGG_COND_INIT(&req->cond);
    req->server = server;
    req->backend = backend;
    req->data = data;
    req->len = len;
    req->refs = 2; // 客户端引用 + 队列引用

    NL_LAGG_MUTEX_LOCK(&server->mutex);
    req->id = ++server->next_request_id;
    nl_lagg_copy_str(req->port_id, sizeof(req->port_id), server->port_id);
    nl_lagg_copy_str(req->endpoint, sizeof(req->endpoint), backend->endpoint);
    server->total_requests++;
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);

    nl_lagg_pool_push(server, backend, req);

    int responded = nl_lagg_wait_for_response(req, server->pull_timeout_ms, server->pull_retries);
    if (!responded) {
        nl_lagg_abort_request(server, req);
        nl_lagg_backend_mark_failed(server, backend);
        NL_LAGG_MUTEX_LOCK(&server->mutex);
        server->failed_requests++;
        NL_LAGG_MUTEX_UNLOCK(&server->mutex);
        nl_lagg_send_status(client, 503, "Service Unavailable");
        return;
    }

    // 取走响应并释放客户端引用
    char* resp = NULL;
    size_t resp_len = 0;
    int free_after = 0;
    NL_LAGG_MUTEX_LOCK(&req->mutex);
    resp = req->resp;
    resp_len = req->resp_len;
    req->resp = NULL;
    if (--req->refs <= 0) free_after = 1;
    NL_LAGG_MUTEX_UNLOCK(&req->mutex);
    if (free_after) nl_lagg_request_destroy(req);

    if (resp && resp_len > 0) {
        nl_lagg_send_all_timeout(server, client, resp, resp_len, NL_LAGG_BACKEND_TIMEOUT_MS);
    } else {
        nl_lagg_send_status(client, 502, "Bad Gateway");
    }
    free(resp);
    nl_lagg_backend_mark_healthy(server, backend);
}

typedef struct {
    nl_lagg_server_t* server;
    nl_lagg_sock_t client;
} nl_lagg_conn_arg_t;

NL_LAGG_THREAD_FN(nl_lagg_conn_thread) {
    nl_lagg_conn_arg_t* a = (nl_lagg_conn_arg_t*)arg;
    nl_lagg_server_t* server = a->server;
    nl_lagg_sock_t client = a->client;
    free(a);

    nl_lagg_set_nonblocking(client, 1);
    char* request = NULL;
    size_t request_len = 0;
    if (nl_lagg_read_request(server, client, &request, &request_len) == 0) {
        nl_lagg_backend_t* backend = nl_lagg_select_backend(server);
        if (!backend) {
            free(request);
            nl_lagg_send_status(client, 503, "Service Unavailable");
        } else if (backend->type == NL_BACKEND_HTTP) {
            if (nl_lagg_forward_http(server, backend, request, request_len, client) != 0) {
                nl_lagg_backend_mark_failed(server, backend);
                nl_lagg_send_status(client, 502, "Bad Gateway");
            } else {
                nl_lagg_backend_mark_healthy(server, backend);
            }
            free(request);
            nl_lagg_release_backend(server, backend);
        } else {
            nl_lagg_release_backend(server, backend);
            nl_lagg_dispatch_pull(server, backend, request, request_len, client);
            // request 的所有权已转移给数据池条目
        }
    }

    if (server->on_disconnect) {
        server->on_disconnect((int)client, server->user_data);
    }
    NL_LAGG_SOCK_CLOSE(client);

    NL_LAGG_MUTEX_LOCK(&server->mutex);
    if (server->active_conns > 0) server->active_conns--;
    NL_LAGG_COND_BROADCAST(&server->pool_cond);
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
    NL_LAGG_THREAD_RET;
}

// ------------------------------------------------------------------
// 6h：前端事件化（NETLEAF_LINKAGG_EVENT=1 启用；默认仍每连接线程）。
// accept 线程即 reactor owner：accept/读请求/回响应都在 owner 线程回调，
// 不再为每个前端连接创建线程。拉取型后端等待宿主响应期间连接挂在
// WAIT_RESP 状态，由 100ms 周期定时器检查 responded/aborted/超时，
// 宿主 respond 后下一 tick 即回送（≤100ms 延迟，换零线程）。
// HTTP 后端转发仍走既有阻塞限时实现（在 owner 线程执行会阻塞其他连接，
// 因此 HTTP 后端连接继续交给独立线程处理，与线程模式一致）。
// ------------------------------------------------------------------
NL_LAGG_THREAD_FN(nl_lagg_conn_accept_entry);

typedef struct nl_lagg_fe_conn {
    nl_lagg_server_t* server;
    nl_lagg_sock_t sock;
    int phase;                  // 0=读请求 1=等宿主响应 2=写响应
    char* rbuf; size_t rlen; size_t rcap;
    size_t header_end; long long body_len;
    long long last_ms;          // 最近进展（空闲超时）
    long long wait_start;       // WAIT_RESP 起点
    int attempts;               // 已重试次数
    nl_lagg_request_t* req;     // WAIT_RESP 持有的请求（客户端引用）
    nl_lagg_backend_t* backend;
    char* wbuf; size_t wlen; size_t woff;   // 写响应余量
    struct nl_lagg_fe_conn* next;
} nl_lagg_fe_conn_t;

#define FE_READ 0
#define FE_WAIT_RESP 1
#define FE_WRITE 2

static void nl_lagg_fe_http_thread_start(nl_lagg_server_t* s, nl_lagg_backend_t* b,
                                         char* data, size_t len, nl_lagg_sock_t sock);

static void nl_lagg_fe_close(nl_lagg_fe_conn_t* c) {
    nl_lagg_server_t* s = c->server;
    nl_reactor_del(s->fe_reactor, (nl_reactor_fd_t)c->sock);
    if (c->req) {
        // 放弃等待：摘池 + 释放客户端引用（复用既有 abort 语义）
        nl_lagg_abort_request(s, c->req);
        c->req = NULL;
    }
    if (c->backend) { nl_lagg_release_backend(s, c->backend); c->backend = NULL; }
    if (s->on_disconnect) s->on_disconnect((int)c->sock, s->user_data);
    NL_LAGG_SOCK_CLOSE(c->sock);
    // 摘链（owner 线程私有表，无锁）
    nl_lagg_fe_conn_t** pp = &s->fe_conns;
    while (*pp && *pp != c) pp = &(*pp)->next;
    if (*pp) *pp = c->next;
    s->fe_conn_count--;
    NL_LAGG_MUTEX_LOCK(&s->mutex);
    if (s->active_conns > 0) s->active_conns--;
    NL_LAGG_COND_BROADCAST(&s->pool_cond);
    NL_LAGG_MUTEX_UNLOCK(&s->mutex);
    free(c->rbuf); free(c->wbuf); free(c);
}

static const char nl_lagg_503[] = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
static const char nl_lagg_502[] = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";

/* 停止或超限时不再接纳等待写的连接，不能让慢客户端占住 owner。 */
static void nl_lagg_fe_reject(nl_lagg_sock_t sock) {
    (void)send(sock, nl_lagg_503, (int)sizeof(nl_lagg_503)-1, 0);
}

static void nl_lagg_fe_start_write(nl_lagg_fe_conn_t* c, char* resp, size_t len, int try_now);

/* 接管 c：正常错误响应直接尝试发送，只有写不完才分配余量并挂 WRITE。 */
static void nl_lagg_fe_status(nl_lagg_fe_conn_t* c, int code) {
    const char* buf = code == 502 ? nl_lagg_502 : nl_lagg_503;
    int len = (int)(code == 502 ? sizeof(nl_lagg_502) : sizeof(nl_lagg_503))-1;
    int n = (int)send(c->sock, buf, len, 0);
    if (!n) { nl_lagg_fe_close(c); return; }
    if (n < 0) {
#ifdef _WIN32
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK || err == WSAEINTR) n = 0;
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) n = 0;
#endif
    }
    if (n < 0 || n == len) { nl_lagg_fe_close(c); return; }
    char* rest = (char*)malloc((size_t)(len-n));
    if (!rest) { nl_lagg_fe_close(c); return; }
    memcpy(rest, buf+n, (size_t)(len-n));
    if (c->phase == FE_READ) nl_reactor_del(c->server->fe_reactor, (nl_reactor_fd_t)c->sock);
    nl_lagg_fe_start_write(c, rest, (size_t)(len-n), 0);
}

// 请求读完整后的分派（owner 线程）
static void nl_lagg_fe_dispatch(nl_lagg_fe_conn_t* c) {
    nl_lagg_server_t* s = c->server;
    nl_lagg_backend_t* b = nl_lagg_select_backend(s);
    if (!b) { nl_lagg_fe_status(c, 503); return; }
    if (b->type == NL_BACKEND_HTTP) {
        // HTTP 后端：转发是阻塞限时流程，交给独立线程（与线程模式一致），
        // 连接从事件表摘除但 fd 所有权转交线程。
        nl_reactor_del(s->fe_reactor, (nl_reactor_fd_t)c->sock);
        nl_lagg_fe_conn_t** pp = &s->fe_conns;
        while (*pp && *pp != c) pp = &(*pp)->next;
        if (*pp) *pp = c->next;
        s->fe_conn_count--;
        // 线程版 conn_thread 会重读请求——这里已读完，改用直接转发线程：
        // 复用 forward_http（阻塞限时），请求数据所有权转交。
        nl_lagg_fe_http_thread_start(s, b, c->rbuf, c->rlen, c->sock);
        c->rbuf = NULL;   // 所有权转交
        free(c->wbuf); free(c);
        return;
    }
    // 拉取型：入池等宿主响应（零线程等待）
    nl_lagg_request_t* req = (nl_lagg_request_t*)calloc(1, sizeof(*req));
    if (!req) { nl_lagg_release_backend(s, b); nl_lagg_fe_status(c, 503); return; }
    NL_LAGG_MUTEX_INIT(&req->mutex);
    NL_LAGG_COND_INIT(&req->cond);
    req->server = s; req->backend = b;
    req->data = c->rbuf; req->len = c->rlen;
    c->rbuf = NULL;   // 所有权转交请求
    req->refs = 2;
    NL_LAGG_MUTEX_LOCK(&s->mutex);
    req->id = ++s->next_request_id;
    nl_lagg_copy_str(req->port_id, sizeof(req->port_id), s->port_id);
    nl_lagg_copy_str(req->endpoint, sizeof(req->endpoint), b->endpoint);
    s->total_requests++;
    NL_LAGG_MUTEX_UNLOCK(&s->mutex);
    nl_lagg_pool_push(s, b, req);
    nl_lagg_release_backend(s, b);   // 选择引用即释（与线程版一致）
    c->req = req; c->backend = NULL;
    c->phase = FE_WAIT_RESP;
    c->wait_start = nl_lagg_now_ms();
    c->attempts = 0;
    nl_reactor_del(s->fe_reactor, (nl_reactor_fd_t)c->sock);   // 等待期间不关注 socket
}

// socket 可读回调（owner 线程）：增量读请求
static void nl_lagg_fe_on_read(nl_reactor_t* r, nl_reactor_fd_t fd, void* ud, uint32_t ev) {
    (void)r; (void)fd;
    nl_lagg_fe_conn_t* c = (nl_lagg_fe_conn_t*)ud;
    nl_lagg_server_t* s = c->server;
    if (!__atomic_load_n(&s->running, __ATOMIC_RELAXED) || (ev & NL_REACTOR_ERROR)) { nl_lagg_fe_close(c); return; }
    for (;;) {
        if (c->rlen + 1 >= c->rcap) {
            if (c->rcap >= NL_LAGG_MAX_REQUEST_LIMIT) { nl_lagg_fe_close(c); return; }
            size_t nc = c->rcap * 2;
            if (nc > NL_LAGG_MAX_REQUEST_LIMIT) nc = NL_LAGG_MAX_REQUEST_LIMIT;
            char* nb = (char*)realloc(c->rbuf, nc);
            if (!nb) { nl_lagg_fe_close(c); return; }
            c->rbuf = nb; c->rcap = nc;
        }
        int n = (int)recv(c->sock, c->rbuf + c->rlen, (int)(c->rcap - c->rlen - 1), 0);
        if (n > 0) {
            c->rlen += (size_t)n;
            c->last_ms = nl_lagg_now_ms();
            if (c->header_end == 0) {
                c->rbuf[c->rlen] = '\0';
                const char* term = nl_lagg_ci_find(c->rbuf, c->rlen, "\r\n\r\n");
                if (term) {
                    c->header_end = (size_t)(term - c->rbuf) + 4;
                    if (c->header_end > NL_LAGG_MAX_HEADER_BYTES) { nl_lagg_fe_close(c); return; }
                    c->body_len = nl_lagg_parse_content_length(c->rbuf, c->header_end);
                } else if (c->rlen > NL_LAGG_MAX_HEADER_BYTES) { nl_lagg_fe_close(c); return; }
            }
            if (c->header_end > 0) {
                if (c->body_len < 0) { nl_lagg_fe_dispatch(c); return; }
                if (c->rlen >= c->header_end + (size_t)c->body_len) { nl_lagg_fe_dispatch(c); return; }
            }
            continue;   // 水平触发下继续排空
        }
        if (n == 0) { nl_lagg_fe_close(c); return; }
#ifdef _WIN32
        int e = WSAGetLastError();
        if (e == WSAEWOULDBLOCK || e == WSAEINTR) return;
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
#endif
        nl_lagg_fe_close(c); return;
    }
}

// 写响应可写回调：续发余量
static void nl_lagg_fe_on_write(nl_reactor_t* r, nl_reactor_fd_t fd, void* ud, uint32_t ev) {
    (void)r; (void)fd;
    nl_lagg_fe_conn_t* c = (nl_lagg_fe_conn_t*)ud;
    if ((ev & NL_REACTOR_ERROR) || !__atomic_load_n(&c->server->running, __ATOMIC_RELAXED)) { nl_lagg_fe_close(c); return; }
    while (c->woff < c->wlen) {
        int n = (int)send(c->sock, c->wbuf + c->woff, (int)(c->wlen - c->woff), 0);
        if (n > 0) { c->woff += (size_t)n; c->last_ms = nl_lagg_now_ms(); continue; }
        if (n == 0) { nl_lagg_fe_close(c); return; }
#ifdef _WIN32
        int e = WSAGetLastError();
        if (e == WSAEWOULDBLOCK || e == WSAEINTR) return;
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
#endif
        nl_lagg_fe_close(c); return;
    }
    nl_lagg_fe_close(c);   // 响应发完即关（Connection: close 语义与线程版一致）
}

// 进入写响应阶段
static void nl_lagg_fe_start_write(nl_lagg_fe_conn_t* c, char* resp, size_t len, int try_now) {
    c->wbuf = resp; c->wlen = len; c->woff = 0;
    c->phase = FE_WRITE;
    c->last_ms = nl_lagg_now_ms();
    if (nl_reactor_add(c->server->fe_reactor, (nl_reactor_fd_t)c->sock,
                       NL_REACTOR_WRITE, nl_lagg_fe_on_write, c) != NL_REACTOR_OK) {
        nl_lagg_fe_close(c); return;
    }
    if (try_now) nl_lagg_fe_on_write(c->server->fe_reactor, (nl_reactor_fd_t)c->sock, c, NL_REACTOR_WRITE);
}

// 周期 tick（owner 线程）：检查等待响应/空闲超时/停止
static void nl_lagg_fe_tick(nl_reactor_t* r, void* ud) {
    (void)r;
    nl_lagg_server_t* s = (nl_lagg_server_t*)ud;
    __atomic_store_n(&s->fe_wake_pending, 0, __ATOMIC_RELEASE);
    long long now = nl_lagg_now_ms();
    int running = __atomic_load_n(&s->running, __ATOMIC_RELAXED);
    nl_lagg_fe_conn_t* c = s->fe_conns;
    while (c) {
        nl_lagg_fe_conn_t* nx = c->next;
        if (!running) {
            if (c->phase == FE_WAIT_RESP) nl_lagg_fe_reject(c->sock);
            nl_lagg_fe_close(c); c = nx; continue;
        }
        if (c->phase == FE_WAIT_RESP) {
            nl_lagg_request_t* req = c->req;
            int responded = 0, aborted = 0;
            char* resp = NULL; size_t resp_len = 0; int free_after = 0;
            NL_LAGG_MUTEX_LOCK(&req->mutex);
            responded = req->responded; aborted = req->aborted;
            if (responded) {
                resp = req->resp; resp_len = req->resp_len;
                req->resp = NULL; req->resp_len = 0;
                if (--req->refs <= 0) free_after = 1;
            }
            NL_LAGG_MUTEX_UNLOCK(&req->mutex);
            if (responded) {
                c->req = NULL;
                if (free_after) nl_lagg_request_destroy(req);
                if (resp && resp_len > 0) {
                    nl_lagg_fe_start_write(c, resp, resp_len, 1);
                } else {
                    free(resp);
                    nl_lagg_fe_status(c, 502);
                }
                c = nx; continue;
            }
            if (aborted) { /* fe_close 释放剩余的客户端引用 */
                nl_lagg_fe_status(c, 503); c = nx; continue;
            }
            long long elapsed = now - c->wait_start;
            if (elapsed >= s->pull_timeout_ms) {
                if (c->attempts < s->pull_retries) {
                    c->attempts++; c->wait_start = now;   // 重试：继续等同一请求
                } else {
                    c->req = NULL;
                    if (c->backend == NULL && req->backend) nl_lagg_backend_mark_failed(s, req->backend);
                    nl_lagg_abort_request(s, req); /* 可能释放最后一个引用 */
                    NL_LAGG_MUTEX_LOCK(&s->mutex); s->failed_requests++; NL_LAGG_MUTEX_UNLOCK(&s->mutex);
                    nl_lagg_fe_status(c, 503);
                }
            }
        } else if (now - c->last_ms >= NL_LAGG_RECV_TIMEOUT_MS) {
            nl_lagg_fe_close(c);   // 读/写空闲超时
        }
        c = nx;
    }
    if (!running && s->fe_conn_count == 0) nl_reactor_stop(s->fe_reactor);
}

// HTTP 后端转发线程（事件模式下 HTTP 后端仍用线程，避免阻塞 owner）
typedef struct { nl_lagg_server_t* s; nl_lagg_backend_t* b; char* data; size_t len; nl_lagg_sock_t sock; } nl_lagg_fe_http_arg_t;
NL_LAGG_THREAD_FN(nl_lagg_fe_http_thread) {
    nl_lagg_fe_http_arg_t* a = (nl_lagg_fe_http_arg_t*)arg;
    nl_lagg_server_t* s = a->s; nl_lagg_backend_t* b = a->b;
    char* data = a->data; size_t len = a->len; nl_lagg_sock_t sock = a->sock;
    free(a);
    nl_lagg_set_nonblocking(sock, 1);
    if (nl_lagg_forward_http(s, b, data, len, sock) != 0) {
        nl_lagg_backend_mark_failed(s, b);
        nl_lagg_send_status(sock, 502, "Bad Gateway");
    } else {
        nl_lagg_backend_mark_healthy(s, b);
    }
    free(data);
    nl_lagg_release_backend(s, b);
    if (s->on_disconnect) s->on_disconnect((int)sock, s->user_data);
    NL_LAGG_SOCK_CLOSE(sock);
    NL_LAGG_MUTEX_LOCK(&s->mutex);
    if (s->active_conns > 0) s->active_conns--;
    NL_LAGG_COND_BROADCAST(&s->pool_cond);
    NL_LAGG_MUTEX_UNLOCK(&s->mutex);
    NL_LAGG_THREAD_RET;
}
static void nl_lagg_fe_http_thread_start(nl_lagg_server_t* s, nl_lagg_backend_t* b,
                                         char* data, size_t len, nl_lagg_sock_t sock) {
    nl_lagg_fe_http_arg_t* a = (nl_lagg_fe_http_arg_t*)calloc(1, sizeof(*a));
    if (!a) {
        free(data); nl_lagg_release_backend(s, b);
        if (s->on_disconnect) s->on_disconnect((int)sock, s->user_data);
        NL_LAGG_SOCK_CLOSE(sock);
        NL_LAGG_MUTEX_LOCK(&s->mutex);
        if (s->active_conns > 0) s->active_conns--;
        NL_LAGG_COND_BROADCAST(&s->pool_cond);
        NL_LAGG_MUTEX_UNLOCK(&s->mutex);
        return;
    }
    a->s = s; a->b = b; a->data = data; a->len = len; a->sock = sock;
    nl_lagg_thread_t t = nl_lagg_thread_start(nl_lagg_fe_http_thread, a);
    if (t == NL_LAGG_THREAD_INVALID) {
        free(a); free(data); nl_lagg_release_backend(s, b);
        if (s->on_disconnect) s->on_disconnect((int)sock, s->user_data);
        NL_LAGG_SOCK_CLOSE(sock);
        NL_LAGG_MUTEX_LOCK(&s->mutex);
        if (s->active_conns > 0) s->active_conns--;
        NL_LAGG_COND_BROADCAST(&s->pool_cond);
        NL_LAGG_MUTEX_UNLOCK(&s->mutex);
    } else nl_lagg_thread_detach(t);
}

// 事件模式 accept 回调（owner 线程）
static void nl_lagg_fe_on_accept(nl_reactor_t* r, nl_reactor_fd_t fd, void* ud, uint32_t ev) {
    (void)fd; (void)ev;
    nl_lagg_server_t* s = (nl_lagg_server_t*)ud;
    for (;;) {
        nl_lagg_sock_t cs = accept((nl_lagg_sock_t)s->listen_fd, NULL, NULL);
        if (cs == NL_LAGG_SOCK_INVALID) return;
        if (!__atomic_load_n(&s->running, __ATOMIC_RELAXED)) { NL_LAGG_SOCK_CLOSE(cs); return; }
        // 连接上限（与线程模式同口径）
        const char* capv = getenv("NETLEAF_LINKAGG_MAX_CONNS");
        int cap = (capv && capv[0]) ? atoi(capv) : 0;
        int over = 0;
        if (cap > 0) {
            NL_LAGG_MUTEX_LOCK(&s->mutex);
            over = s->active_conns >= cap; /* 包含已移交 HTTP 转发线程的连接 */
            NL_LAGG_MUTEX_UNLOCK(&s->mutex);
        }
        if (nl_lagg_set_nonblocking(cs, 1) != 0) { NL_LAGG_SOCK_CLOSE(cs); continue; }
        if (over) {
            nl_lagg_fe_reject(cs);
            NL_LAGG_SOCK_CLOSE(cs);
            continue;
        }
        if (s->on_connect) s->on_connect((int)cs, s->user_data);
        nl_lagg_fe_conn_t* c = (nl_lagg_fe_conn_t*)calloc(1, sizeof(*c));
        if (!c) { NL_LAGG_SOCK_CLOSE(cs); continue; }
        c->server = s; c->sock = cs;
        c->rcap = NL_LAGG_IO_CHUNK * 2;
        c->rbuf = (char*)malloc(c->rcap);
        if (!c->rbuf) { free(c); NL_LAGG_SOCK_CLOSE(cs); continue; }
        c->body_len = -1;
        c->last_ms = nl_lagg_now_ms();
        c->next = s->fe_conns; s->fe_conns = c; s->fe_conn_count++;
        NL_LAGG_MUTEX_LOCK(&s->mutex);
        s->active_conns++;
        NL_LAGG_MUTEX_UNLOCK(&s->mutex);
        if (nl_reactor_add(r, (nl_reactor_fd_t)cs, NL_REACTOR_READ, nl_lagg_fe_on_read, c) != NL_REACTOR_OK) {
            nl_lagg_fe_close(c);
        }
    }
}

/* 注册和定时器都成功才发布；stop 在同一把锁内唤醒，join 后才销毁。 */
static int nl_lagg_reactor_start(nl_lagg_server_t* s, nl_reactor_t** slot,
                                 const char* name, size_t capacity, nl_lagg_sock_t fd,
                                 nl_reactor_io_cb accept_cb, nl_reactor_task_cb tick) {
    nl_reactor_t* r = NULL;
    const char* stage = "create";
    if (nl_reactor_create(&r, capacity) != NL_REACTOR_OK) goto fail;
    stage = "register listener";
    if (nl_reactor_add(r, (nl_reactor_fd_t)fd, NL_REACTOR_READ, accept_cb, s) != NL_REACTOR_OK) goto fail;
    stage = "schedule timer";
    if (!nl_reactor_call_every(r, 100, tick, s)) goto fail;
    stage = "set nonblocking";
    if (nl_lagg_set_nonblocking(fd, 1) != 0) goto fail;
    NL_LAGG_MUTEX_LOCK(&s->mutex);
    *slot = r;
    NL_LAGG_MUTEX_UNLOCK(&s->mutex);
    return 1;
fail:
    nl_reactor_destroy(r);
    nl_log(NL_LOG_WARN, "LinkAgg: %s reactor failed to %s (port=%d); falling back to thread mode",
           name, stage, s->port);
    return 0;
}

/* 永久等待错误不能原地重试。由 owner 清理现有连接后切换到线程入口；
 * 已发布 reactor 仍由 stop 在 join 后销毁，避免与并发唤醒竞争。 */
static int nl_lagg_event_loop(nl_lagg_server_t* s, nl_reactor_t* r, const char* name) {
    while (__atomic_load_n(&s->running, __ATOMIC_RELAXED)) {
        int rc = nl_reactor_run_once(r, 200);
        if (rc == NL_REACTOR_OK) continue;
        if (rc == NL_REACTOR_STOPPED || !__atomic_load_n(&s->running, __ATOMIC_RELAXED)) break;
        nl_log(NL_LOG_WARN, "LinkAgg: %s reactor failed to wait (port=%d, rc=%d); falling back to thread mode",
               name, s->port, rc);
        return 1;
    }
    return 0;
}

// 事件模式前端线程入口（替代 nl_lagg_conn_accept_entry）
NL_LAGG_THREAD_FN(nl_lagg_fe_event_entry) {
    nl_lagg_server_t* s = (nl_lagg_server_t*)arg;
    if (!nl_lagg_reactor_start(s, &s->fe_reactor, "frontend", 256,
                               (nl_lagg_sock_t)s->listen_fd, nl_lagg_fe_on_accept, nl_lagg_fe_tick)) {
        __atomic_store_n(&s->fe_event_mode, 0, __ATOMIC_RELEASE);
        nl_lagg_conn_accept_entry(s);
        NL_LAGG_THREAD_RET;
    }
    int fallback = nl_lagg_event_loop(s, s->fe_reactor, "frontend");
    // 收尾：等待宿主响应的连接先补发 503（外部 nl_reactor_stop 会让
    // run_once 直接返回 STOPPED，tick 可能没机会执行——不能依赖 tick），
    // 再统一关闭全部剩余连接。
    for (nl_lagg_fe_conn_t* c = s->fe_conns; c; c = c->next) {
        if (c->phase == FE_WAIT_RESP) nl_lagg_fe_reject(c->sock);
    }
    while (s->fe_conns) nl_lagg_fe_close(s->fe_conns);
    if (fallback) {
        __atomic_store_n(&s->fe_event_mode, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s->fe_wake_pending, 0, __ATOMIC_RELEASE);
        nl_lagg_conn_accept_entry(s);
    }
    NL_LAGG_THREAD_RET;
}

static int nl_lagg_fe_event_enabled(void) {
    const char* v = getenv("NETLEAF_LINKAGG_EVENT");
    return v && v[0] && v[0] != '0';
}

// 监听线程：accept 后交给独立的连接线程处理，避免慢请求阻塞接入
NL_LAGG_THREAD_FN(nl_lagg_conn_accept_entry) {
    nl_lagg_server_t* server = (nl_lagg_server_t*)arg;
    while (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
        intptr_t client = nl_lagg_accept_socket(server->listen_fd, &server->running);
        if (client == -1) continue;

        nl_lagg_sock_t cs = (nl_lagg_sock_t)client;
        /* on_connect 回调期间保持原阻塞+超时语义；进入连接线程后再切非阻塞，
         * 读/写走 nl_px_wait_fd 空闲超时预算，避免慢客户端无限占用连接线程。 */
        nl_lagg_set_timeouts(cs, NL_LAGG_RECV_TIMEOUT_MS, NL_LAGG_RECV_TIMEOUT_MS);

        /* 可选连接上限（NETLEAF_LINKAGG_MAX_CONNS；未设置或 <=0 表示不限）：
         * 活跃连接数达到上限时立即回 503 并关闭，避免每连接线程无限增长
         * （事件化之前的资源保护；默认不限，保持原行为）。 */
        {
            const char* capv = getenv("NETLEAF_LINKAGG_MAX_CONNS");
            int cap = (capv && capv[0]) ? atoi(capv) : 0;
            if (cap > 0) {
                NL_LAGG_MUTEX_LOCK(&server->mutex);
                int over = (server->active_conns >= cap);
                NL_LAGG_MUTEX_UNLOCK(&server->mutex);
                if (over) {
                    nl_lagg_send_status(cs, 503, "Service Unavailable");
                    NL_LAGG_SOCK_CLOSE(cs);
                    continue;
                }
            }
        }

        if (server->on_connect) server->on_connect((int)cs, server->user_data);

        NL_LAGG_MUTEX_LOCK(&server->mutex);
        server->active_conns++;
        NL_LAGG_MUTEX_UNLOCK(&server->mutex);

        nl_lagg_conn_arg_t* a = (nl_lagg_conn_arg_t*)calloc(1, sizeof(nl_lagg_conn_arg_t));
        if (!a) {
            NL_LAGG_SOCK_CLOSE(cs);
            NL_LAGG_MUTEX_LOCK(&server->mutex);
            if (server->active_conns > 0) server->active_conns--;
            NL_LAGG_MUTEX_UNLOCK(&server->mutex);
            continue;
        }
        a->server = server;
        a->client = cs;

        nl_lagg_thread_t t = nl_lagg_thread_start(nl_lagg_conn_thread, a);
        if (t == NL_LAGG_THREAD_INVALID) {
            free(a);
            NL_LAGG_SOCK_CLOSE(cs);
            NL_LAGG_MUTEX_LOCK(&server->mutex);
            if (server->active_conns > 0) server->active_conns--;
            NL_LAGG_MUTEX_UNLOCK(&server->mutex);
        } else {
            nl_lagg_thread_detach(t);
        }
    }
    NL_LAGG_THREAD_RET;
}

// ------------------------------------------------------------------
// 跨进程数据池服务（FETCH/RESP 协议）
// ------------------------------------------------------------------
typedef struct {
    void* conn;
    nl_lagg_server_t* server;
    char buf[NL_LAGG_IO_CHUNK];
    size_t len;
    size_t pos;
} nl_lagg_reader_t;

static int nl_lagg_reader_fill(nl_lagg_reader_t* r) {
    if (r->pos > 0 && r->pos >= r->len) {
        r->len = 0;
        r->pos = 0;
    }
    if (r->len >= sizeof(r->buf)) return -1;
    for (;;) {
        size_t got = 0;
        if (nl_ipc_recv_timeout(r->conn, r->buf + r->len, sizeof(r->buf) - r->len, &got, 500) != 0) {
            if (r->server && __atomic_load_n(&r->server->running, __ATOMIC_RELAXED)) continue;
            return -1;
        }
        if (got == 0) return -1;
        r->len += got;
        return 0;
    }
}

static int nl_lagg_reader_line(nl_lagg_reader_t* r, char* out, size_t cap) {
    size_t n = 0;
    while (1) {
        while (r->pos < r->len) {
            char c = r->buf[r->pos++];
            if (c == '\n') {
                while (n > 0 && (out[n - 1] == '\r' || out[n - 1] == ' ')) n--;
                out[n] = '\0';
                return 0;
            }
            if (n + 1 < cap) out[n++] = c;
        }
        if (nl_lagg_reader_fill(r) != 0) return -1;
    }
}

static int nl_lagg_reader_exact(nl_lagg_reader_t* r, void* dst, size_t n) {
    char* out = (char*)dst;
    size_t done = 0;
    while (done < n) {
        if (r->pos >= r->len) {
            if (nl_lagg_reader_fill(r) != 0) return -1;
        }
        size_t avail = r->len - r->pos;
        size_t take = n - done;
        if (take > avail) take = avail;
        memcpy(out + done, r->buf + r->pos, take);
        r->pos += take;
        done += take;
    }
    return 0;
}

#define NL_LAGG_IPC_SEND_TIMEOUT_MS 500

/* 宿主连接发送限时化：对端不读时最多等待 500ms，避免宿主线程卡在 send 拖住 stop。 */
static int nl_lagg_ipc_send_str(void* conn, const char* s) {
    return nl_ipc_send_timeout(conn, s, strlen(s), NL_LAGG_IPC_SEND_TIMEOUT_MS);
}

static int nl_lagg_ipc_send_data(nl_lagg_server_t* server, void* conn,
                                 const void* data, size_t len) {
    const char* p = (const char*)data;
    size_t off = 0;
    while (off < len) {
        if (server && !__atomic_load_n(&server->running, __ATOMIC_RELAXED)) return -1;
        size_t chunk = len - off;
        if (chunk > NL_LAGG_IO_CHUNK) chunk = NL_LAGG_IO_CHUNK;
        if (nl_ipc_send_timeout(conn, p + off, chunk, NL_LAGG_IPC_SEND_TIMEOUT_MS) != 0)
            return -1;
        off += chunk;
    }
    return 0;
}

static void nl_lagg_pool_conn_handle(nl_lagg_server_t* server, void* conn) {
    nl_lagg_reader_t* r = (nl_lagg_reader_t*)calloc(1, sizeof(nl_lagg_reader_t));
    if (!r) return;
    r->conn = conn;
    r->server = server;

    char line[NL_LAGG_IPC_LINE_MAX];
    while (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
        if (nl_lagg_reader_line(r, line, sizeof(line)) != 0) break;
        if (strcmp(line, "BYE") == 0) break;

        char cmd[32], endpoint[512];
        int timeout_ms = 0;
        if (sscanf(line, "%31s %511s %d", cmd, endpoint, &timeout_ms) < 2) {
            if (nl_lagg_ipc_send_str(conn, "ERR BADLINE\n") != 0) break;
            continue;
        }
        if (strcmp(cmd, "FETCH") != 0) {
            if (nl_lagg_ipc_send_str(conn, "ERR BADCMD\n") != 0) break;
            continue;
        }
        if (timeout_ms < 0) timeout_ms = 0;

        nl_lagg_request_t* req = nl_lagg_pull(server, endpoint, timeout_ms);
        if (!req) {
            if (nl_lagg_ipc_send_str(conn, "NONE\n") != 0) break;
            continue;
        }

        uint64_t id = 0;
        size_t len = 0;
        const void* data = nl_lagg_request_get_data(req, &len);
        nl_lagg_request_get_id(req, &id);
        char head[128];
        snprintf(head, sizeof(head), "ITEM %llu %zu\n", (unsigned long long)id, len);
        if (nl_lagg_ipc_send_str(conn, head) != 0 ||
            (len > 0 && nl_lagg_ipc_send_data(server, conn, data, len) != 0)) {
            nl_lagg_request_free(req);
            break;
        }

        if (nl_lagg_reader_line(r, line, sizeof(line)) != 0) {
            nl_lagg_request_free(req);
            break;
        }
        if (strcmp(line, "BYE") == 0) {
            nl_lagg_request_free(req);
            break;
        }

        char cmd2[32];
        uint64_t rid = 0;
        size_t rlen = 0;
        if (sscanf(line, "%31s %llu %zu", cmd2, (unsigned long long*)&rid, &rlen) < 3) {
            nl_lagg_request_free(req);
            break;
        }
        if (rid != id || rlen > NL_LAGG_MAX_RESPONSE_BYTES) {
            nl_lagg_request_free(req);
            break;
        }
        if (strcmp(cmd2, "DROP") == 0) {
            nl_lagg_request_free(req);
            continue;
        }
        if (strcmp(cmd2, "RESP") != 0) {
            nl_lagg_request_free(req);
            break;
        }

        char* payload = NULL;
        if (rlen > 0) {
            payload = (char*)malloc(rlen);
            if (!payload || nl_lagg_reader_exact(r, payload, rlen) != 0) {
                free(payload);
                nl_lagg_request_free(req);
                break;
            }
        }
        if (nl_lagg_request_respond(req, payload, rlen) != NL_LINKAGG_OK)
            nl_lagg_request_free(req);
        free(payload);
    }
    free(r);
}

// 宿主连接线程上下文（同时携带 server 与节点）
typedef struct {
    nl_lagg_server_t* server;
    nl_lagg_pool_conn_t* node;
} nl_lagg_pool_ctx_t;

NL_LAGG_THREAD_FN(nl_lagg_pool_host_thread) {
    nl_lagg_pool_ctx_t* ctx = (nl_lagg_pool_ctx_t*)arg;
    nl_lagg_server_t* server = ctx->server;
    nl_lagg_pool_conn_t* node = ctx->node;
    free(ctx);

    nl_lagg_pool_conn_handle(server, node->conn);

    NL_LAGG_MUTEX_LOCK(&server->pool_mutex);
    int owned_by_stop = node->owned_by_stop;
    if (!owned_by_stop) {
        nl_lagg_pool_conn_t* prev = NULL;
        nl_lagg_pool_conn_t* it = server->pool_conns;
        while (it) {
            if (it == node) {
                if (prev) prev->next = it->next;
                else server->pool_conns = it->next;
                break;
            }
            prev = it;
            it = it->next;
        }
    }
    NL_LAGG_MUTEX_UNLOCK(&server->pool_mutex);

    if (!owned_by_stop) {
        nl_lagg_thread_detach(node->thread);
        nl_ipc_close_nowait(node->conn);
        node->conn = NULL;
        free(node);
    }
    NL_LAGG_THREAD_RET;
}

NL_LAGG_THREAD_FN(nl_lagg_pool_accept_thread) {
    nl_lagg_server_t* server = (nl_lagg_server_t*)arg;
    while (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
        void* conn = NULL;
        /* 全平台：500ms 超时 accept，循环内可及时观察 running 停止标志 */
        int arc = nl_ipc_accept_timeout(server->pool_ipc, &conn, 500);
        if (arc != 0) {
            if (!__atomic_load_n(&server->running, __ATOMIC_RELAXED)) break;
            continue;
        }
        if (!__atomic_load_n(&server->running, __ATOMIC_RELAXED) || !conn) {
            if (conn) nl_ipc_close_nowait(conn);
            break;
        }

        nl_lagg_pool_conn_t* node = (nl_lagg_pool_conn_t*)calloc(1, sizeof(nl_lagg_pool_conn_t));
        nl_lagg_pool_ctx_t* ctx = (nl_lagg_pool_ctx_t*)calloc(1, sizeof(nl_lagg_pool_ctx_t));
        if (!node || !ctx) {
            /* 7h：分配失败原仅静默关闭，宿主侧表现为"连上即断"无从排查 */
            nl_log(NL_LOG_WARN,
                   "LinkAgg: pool host-conn allocation failed — connection dropped");
            free(node);
            free(ctx);
            nl_ipc_close_nowait(conn);
            continue;
        }
        node->conn = conn;
        ctx->server = server;
        ctx->node = node;

        // 在持有 pool_mutex 的情况下创建线程并挂链：
        // 保证 stop 拿到的节点一定带有有效的线程句柄（避免 join 空句柄的竞态）
        NL_LAGG_MUTEX_LOCK(&server->pool_mutex);
        node->thread = nl_lagg_thread_start(nl_lagg_pool_host_thread, ctx);
        int started = node->thread != NL_LAGG_THREAD_INVALID;
        if (started) {
            node->next = server->pool_conns;
            server->pool_conns = node;
        }
        NL_LAGG_MUTEX_UNLOCK(&server->pool_mutex);

        if (!started) { /* 成功时节点可能已被宿主线程释放 */
            nl_log(NL_LOG_WARN, "LinkAgg: pool host thread creation failed (port=%d)", server->port);
            nl_ipc_close_nowait(conn);
            free(ctx);
            free(node);
        }
    }
    NL_LAGG_THREAD_RET;
}

// ------------------------------------------------------------------
// 6k：池服务宿主连接事件化（NETLEAF_LINKAGG_EVENT=1 且 POSIX）。
// pool 线程即 reactor owner：监听 fd accept 回调建宿主连接状态机，
// FETCH/RESP 协议逐行增量推进，不再每宿主连接建线程。
//   - 读：增量 recv 入行缓冲，凑满一行才解析（FETCH → 非阻塞取池）；
//   - 取池：nl_lagg_pool_try_take（0 超时非阻塞版 pull，复用同一扫描）；
//     空池挂 WAIT_ITEM，100ms tick 重试直到 FETCH 自带 timeout 到期回 NONE；
//   - 写：ITEM 头+数据 / NONE / ERR 全部走写缓冲 + WRITE 关注续发；
//   - RESP：按长度收齐 payload 后 nl_lagg_request_respond（与线程版同语义）；
//   - stop：nl_reactor_stop 唤醒 owner，收尾释放持有请求并关全部连接。
// Windows 命名管道句柄不是 reactor fd，保持线程模式（ fe_event_mode 同理
// 只影响前端；池事件模式由 pool_event_mode 单独判定）。
// ------------------------------------------------------------------
#ifndef _WIN32
#include "ipc/netleaf_ipc_internal.h"

typedef struct nl_lagg_pool_ev {
    nl_lagg_server_t* server;
    nl_ipc_conn_t* conn;            // 底层连接（owner 独占；close 走 nl_ipc_close_nowait）
    int fd;                         // conn->sock_fd 缓存（reactor 注册用）
    // 行缓冲（增量读）
    char line[NL_LAGG_IPC_LINE_MAX];
    size_t line_len;
    // 状态机
    int phase;                      // PE_LINE / PE_WAIT_ITEM / PE_RESP_LINE / PE_PAYLOAD / PE_WRITE
    char endpoint[512];
    long long fetch_deadline;       // WAIT_ITEM 截止（FETCH timeout）
    nl_lagg_request_t* req;         // 已取到的请求（宿主引用）
    uint64_t req_id;
    char* payload; size_t payload_len; size_t payload_got;
    // 写缓冲
    char* wbuf; size_t wlen; size_t woff;
    long long last_ms;
    struct nl_lagg_pool_ev* next;
} nl_lagg_pool_ev_t;

#define PE_LINE       0   // 等 FETCH/BYE 行
#define PE_WAIT_ITEM  1   // 池空，tick 重试取池
#define PE_RESP_LINE  2   // ITEM 已发，等 RESP/DROP/BYE 行
#define PE_PAYLOAD    3   // 收 RESP payload
#define PE_WRITE      4   // 写缓冲续发中

// 非阻塞取池：与 nl_lagg_pull 同一扫描逻辑，timeout=0（不等待）。
static nl_lagg_request_t* nl_lagg_pool_try_take(nl_lagg_server_t* server,
                                                const char* endpoint) {
    return nl_lagg_pull(server, endpoint, 0);
}

static void nl_lagg_pe_close(nl_lagg_pool_ev_t* c) {
    nl_lagg_server_t* s = c->server;
    nl_reactor_del(s->pool_reactor, (nl_reactor_fd_t)c->fd);
    if (c->req) { nl_lagg_request_free(c->req); c->req = NULL; }
    free(c->payload);
    free(c->wbuf);
    if (c->conn) nl_ipc_close_nowait(c->conn);
    nl_lagg_pool_ev_t** pp = &s->pool_evs;
    while (*pp && *pp != c) pp = &(*pp)->next;
    if (*pp) *pp = c->next;
    s->pool_ev_count--;
    free(c);
}

// 进入写阶段：buf 所有权转交（写完自动回到 next_phase）
static int nl_lagg_pe_start_write(nl_lagg_pool_ev_t* c, char* buf, size_t len,
                                   int next_phase) {
    free(c->wbuf);
    c->wbuf = buf; c->wlen = len; c->woff = 0;
    c->phase = PE_WRITE;
    c->payload_got = (size_t)next_phase;   // 复用字段暂存写完后继阶段
    c->last_ms = nl_lagg_now_ms();
    if (nl_reactor_mod(c->server->pool_reactor, (nl_reactor_fd_t)c->fd,
                       NL_REACTOR_WRITE) != NL_REACTOR_OK) {
        nl_lagg_pe_close(c); return 1;
    }
    return 0;
}

static int nl_lagg_pe_send_str(nl_lagg_pool_ev_t* c, const char* s, int next_phase) {
    size_t n = strlen(s);
    char* b = (char*)malloc(n ? n : 1);
    if (!b) { nl_lagg_pe_close(c); return 1; }
    memcpy(b, s, n);
    return nl_lagg_pe_start_write(c, b, n, next_phase);
}

// 取到请求：构造 ITEM 头 + 数据一次性写缓冲
static int nl_lagg_pe_serve_item(nl_lagg_pool_ev_t* c, nl_lagg_request_t* req) {
    size_t len = 0;
    const void* data = nl_lagg_request_get_data(req, &len);
    uint64_t id = 0;
    nl_lagg_request_get_id(req, &id);
    char head[128];
    int hn = snprintf(head, sizeof(head), "ITEM %llu %zu\n",
                      (unsigned long long)id, len);
    if (hn <= 0) { nl_lagg_request_free(req); nl_lagg_pe_close(c); return 1; }
    char* buf = (char*)malloc((size_t)hn + len);
    if (!buf) { nl_lagg_request_free(req); nl_lagg_pe_close(c); return 1; }
    memcpy(buf, head, (size_t)hn);
    if (len > 0) memcpy(buf + hn, data, len);
    c->req = req; c->req_id = id;
    return nl_lagg_pe_start_write(c, buf, (size_t)hn + len, PE_RESP_LINE);
}

// 一行就绪（phase 决定语义）。返回 1=连接已关闭。
static int nl_lagg_pe_on_line(nl_lagg_pool_ev_t* c) {
    nl_lagg_server_t* s = c->server;
    const char* line = c->line;
    if (strcmp(line, "BYE") == 0) { nl_lagg_pe_close(c); return 1; }
    if (c->phase == PE_LINE) {
        char cmd[32], endpoint[512];
        int timeout_ms = 0;
        if (sscanf(line, "%31s %511s %d", cmd, endpoint, &timeout_ms) < 2 ||
            strcmp(cmd, "FETCH") != 0) {
            return nl_lagg_pe_send_str(c, "ERR BADLINE\n", PE_LINE);
        }
        if (timeout_ms < 0) timeout_ms = 0;
        nl_lagg_copy_str(c->endpoint, sizeof(c->endpoint), endpoint);
        nl_lagg_request_t* req = nl_lagg_pool_try_take(s, endpoint);
        if (req) return nl_lagg_pe_serve_item(c, req);
        c->phase = PE_WAIT_ITEM;
        c->fetch_deadline = nl_lagg_now_ms() + timeout_ms;
        if (nl_reactor_mod(s->pool_reactor, (nl_reactor_fd_t)c->fd, 0) != NL_REACTOR_OK) {
            nl_lagg_pe_close(c); return 1;
        }
        return 0;
    }
    if (c->phase == PE_RESP_LINE) {
        char cmd2[32];
        unsigned long long rid = 0;
        size_t rlen = 0;
        if (sscanf(line, "%31s %llu %zu", cmd2, &rid, &rlen) < 3 ||
            (uint64_t)rid != c->req_id || rlen > NL_LAGG_MAX_RESPONSE_BYTES ||
            (strcmp(cmd2, "RESP") != 0 && strcmp(cmd2, "DROP") != 0)) {
            /* 7h：断开原因可见（宿主侧只看到连接断，无从核对协议用法） */
            nl_log(NL_LOG_DEBUG,
                   "LinkAgg: pool protocol mismatch (fd=%d, expected=%llu, received=%llu, length=%zu); disconnected",
                   c->fd, (unsigned long long)c->req_id, rid, rlen);
            nl_lagg_pe_close(c); return 1;   // 协议错序：与线程版一致断开
        }
        if (strcmp(cmd2, "DROP") == 0) {
            nl_lagg_request_free(c->req); c->req = NULL;
            c->phase = PE_LINE;
            return 0;
        }
        if (rlen == 0) {
            if (nl_lagg_request_respond(c->req, NULL, 0) != NL_LINKAGG_OK)
                nl_lagg_request_free(c->req);
            c->req = NULL;
            c->phase = PE_LINE;
            return 0;
        }
        c->payload = (char*)malloc(rlen);
        if (!c->payload) { nl_lagg_pe_close(c); return 1; }
        c->payload_len = rlen; c->payload_got = 0;
        c->phase = PE_PAYLOAD;
        return 0;
    }
    nl_lagg_pe_close(c); return 1;
}

// 可读回调：增量读 → 行/payload 推进
static void nl_lagg_pe_on_read(nl_reactor_t* r, nl_reactor_fd_t fd, void* ud, uint32_t ev) {
    (void)r; (void)fd;
    nl_lagg_pool_ev_t* c = (nl_lagg_pool_ev_t*)ud;
    nl_lagg_server_t* s = c->server;
    if (!__atomic_load_n(&s->running, __ATOMIC_RELAXED) || (ev & NL_REACTOR_ERROR)) {
        nl_lagg_pe_close(c); return;
    }
    /* WRITE 关注下内核可写事件也会投递到同一 watch（dispatch 不分方向）：
     * 无 READ 位直接返回，由 on_write 处理，避免 recv EAGAIN 空转。 */
    if (!(ev & NL_REACTOR_READ)) return;
    for (;;) {
        char buf[NL_LAGG_IO_CHUNK];
        ssize_t n = recv(c->fd, buf, sizeof(buf), 0);
        if (n > 0) {
            c->last_ms = nl_lagg_now_ms();
            size_t off = 0;
            while (off < (size_t)n) {
                if (c->phase == PE_PAYLOAD) {
                    size_t take = c->payload_len - c->payload_got;
                    if (take > (size_t)n - off) take = (size_t)n - off;
                    memcpy(c->payload + c->payload_got, buf + off, take);
                    c->payload_got += take; off += take;
                    if (c->payload_got >= c->payload_len) {
                        if (nl_lagg_request_respond(c->req, c->payload, c->payload_len) != NL_LINKAGG_OK)
                            nl_lagg_request_free(c->req);
                        c->req = NULL;
                        free(c->payload); c->payload = NULL;
                        c->payload_len = c->payload_got = 0;
                        c->phase = PE_LINE;
                    }
                    continue;
                }
                // 行模式：逐字节凑行（协议行 ≤512，开销可忽略）
                char ch = buf[off++];
                if (ch == '\n') {
                    while (c->line_len > 0 &&
                           (c->line[c->line_len - 1] == '\r' || c->line[c->line_len - 1] == ' '))
                        c->line_len--;
                    c->line[c->line_len] = '\0';
                    c->line_len = 0;
                    if (nl_lagg_pe_on_line(c)) return;   // 连接已关
                    continue;
                }
                if (c->line_len + 1 >= sizeof(c->line)) { nl_lagg_pe_close(c); return; }
                c->line[c->line_len++] = ch;
            }
            continue;   // 水平触发排空
        }
        if (n == 0) { nl_lagg_pe_close(c); return; }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
        nl_lagg_pe_close(c); return;
    }
}

// 可写回调：续发写缓冲
static void nl_lagg_pe_on_write(nl_reactor_t* r, nl_reactor_fd_t fd, void* ud, uint32_t ev) {
    (void)r; (void)fd;
    nl_lagg_pool_ev_t* c = (nl_lagg_pool_ev_t*)ud;
    nl_lagg_server_t* s = c->server;
    if ((ev & NL_REACTOR_ERROR) || !__atomic_load_n(&s->running, __ATOMIC_RELAXED)) {
        nl_lagg_pe_close(c); return;
    }
    if (!(ev & NL_REACTOR_WRITE)) return;   // 同上：READ 事件不误入写路径
    while (c->woff < c->wlen) {
        ssize_t n = send(c->fd, c->wbuf + c->woff, c->wlen - c->woff, 0);
        if (n > 0) { c->woff += (size_t)n; c->last_ms = nl_lagg_now_ms(); continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        nl_lagg_pe_close(c); return;
    }
    int next = (int)c->payload_got;   // start_write 暂存的后继阶段
    free(c->wbuf); c->wbuf = NULL; c->wlen = c->woff = 0;
    c->payload_got = 0;
    c->phase = next;
    if (nl_reactor_mod(s->pool_reactor, (nl_reactor_fd_t)c->fd, NL_REACTOR_READ) != NL_REACTOR_OK) {
        nl_lagg_pe_close(c); return;
    }
}

/* 统一 IO 分派：reactor 每 fd 单回调。按当前阶段路由（写阶段只处理
 * WRITE；其余只处理 READ），避免同一事件双路重入导致 use-after-free。
 * 写完成重挂 READ 后水平触发会再投递，不丢数据。 */
static void nl_lagg_pe_on_io(nl_reactor_t* r, nl_reactor_fd_t fd, void* ud, uint32_t ev) {
    nl_lagg_pool_ev_t* c = (nl_lagg_pool_ev_t*)ud;
    if (ev & NL_REACTOR_ERROR) { nl_lagg_pe_close(c); return; }
    if (c->phase == PE_WRITE) {
        if (ev & NL_REACTOR_WRITE) nl_lagg_pe_on_write(r, fd, ud, ev);
        return;
    }
    if (ev & NL_REACTOR_READ) nl_lagg_pe_on_read(r, fd, ud, ev);
}

// accept 回调：建宿主连接状态机
static void nl_lagg_pe_on_accept(nl_reactor_t* r, nl_reactor_fd_t fd, void* ud, uint32_t ev) {
    (void)fd; (void)ev;
    nl_lagg_server_t* s = (nl_lagg_server_t*)ud;
    for (;;) {
        void* conn = NULL;
        if (nl_ipc_accept_timeout(s->pool_ipc, &conn, 0) != 0 || !conn) return;
        if (!__atomic_load_n(&s->running, __ATOMIC_RELAXED)) { nl_ipc_close_nowait(conn); return; }
        nl_ipc_conn_t* ic = (nl_ipc_conn_t*)conn;
        if (nl_lagg_set_nonblocking((nl_lagg_sock_t)ic->sock_fd, 1) != 0) {
            nl_ipc_close_nowait(conn); continue;
        }
        nl_lagg_pool_ev_t* c = (nl_lagg_pool_ev_t*)calloc(1, sizeof(*c));
        if (!c) { nl_ipc_close_nowait(conn); continue; }
        c->server = s; c->conn = ic; c->fd = ic->sock_fd;
        c->phase = PE_LINE;
        c->last_ms = nl_lagg_now_ms();
        c->next = s->pool_evs; s->pool_evs = c; s->pool_ev_count++;
        if (nl_reactor_add(r, (nl_reactor_fd_t)c->fd, NL_REACTOR_READ,
                           nl_lagg_pe_on_io, c) != NL_REACTOR_OK) {
            nl_lagg_pe_close(c);
        }
    }
}

// 周期 tick：WAIT_ITEM 重试取池 / 空闲超时 / 停止收尾
static void nl_lagg_pe_tick(nl_reactor_t* r, void* ud) {
    (void)r;
    nl_lagg_server_t* s = (nl_lagg_server_t*)ud;
    __atomic_store_n(&s->pool_wake_pending, 0, __ATOMIC_RELEASE);
    long long now = nl_lagg_now_ms();
    int running = __atomic_load_n(&s->running, __ATOMIC_RELAXED);
    nl_lagg_pool_ev_t* c = s->pool_evs;
    while (c) {
        nl_lagg_pool_ev_t* nx = c->next;
        if (!running) { nl_lagg_pe_close(c); c = nx; continue; }
        if (c->phase == PE_WAIT_ITEM) {
            nl_lagg_request_t* req = nl_lagg_pool_try_take(s, c->endpoint);
            if (req) {
                nl_lagg_pe_serve_item(c, req);
            } else if (now >= c->fetch_deadline) {
                nl_lagg_pe_send_str(c, "NONE\n", PE_LINE);
            }
        } else if (now - c->last_ms >= NL_LAGG_RECV_TIMEOUT_MS * 10) {
            nl_lagg_pe_close(c);   // 宿主连接空闲 30s 回收（线程版由对端/stop 收）
        }
        c = nx;
    }
    if (!running && s->pool_ev_count == 0) nl_reactor_stop(s->pool_reactor);
}

// 池事件线程入口（替代 nl_lagg_pool_accept_thread）
NL_LAGG_THREAD_FN(nl_lagg_pool_event_entry) {
    nl_lagg_server_t* s = (nl_lagg_server_t*)arg;
    nl_ipc_t* ipc = s->pool_ipc;
    if (!nl_lagg_reactor_start(s, &s->pool_reactor, "pool", 64, ipc->server_fd,
                               nl_lagg_pe_on_accept, nl_lagg_pe_tick)) {
        __atomic_store_n(&s->pool_event_mode, 0, __ATOMIC_RELEASE);
        nl_lagg_pool_accept_thread(s);
        NL_LAGG_THREAD_RET;
    }
    int fallback = nl_lagg_event_loop(s, s->pool_reactor, "pool");
    while (s->pool_evs) nl_lagg_pe_close(s->pool_evs);
    if (fallback) {
        __atomic_store_n(&s->pool_event_mode, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s->pool_wake_pending, 0, __ATOMIC_RELEASE);
        nl_lagg_pool_accept_thread(s);
    }
    NL_LAGG_THREAD_RET;
}
#endif /* !_WIN32 */

// ------------------------------------------------------------------
// 公共 API：创建 / 启停 / 后端管理
// ------------------------------------------------------------------
static void nl_lagg_make_pool_endpoint(nl_lagg_server_t* server) {
#if defined(_WIN32)
    snprintf(server->pool_endpoint, sizeof(server->pool_endpoint),
             "\\\\.\\pipe\\netleaf_lagg_%d", server->port);
#elif defined(__APPLE__)
    if (server->pool_port <= 0) server->pool_port = nl_lagg_find_free_port();
    snprintf(server->pool_endpoint, sizeof(server->pool_endpoint),
             "127.0.0.1:%d", server->pool_port);
#else
    snprintf(server->pool_endpoint, sizeof(server->pool_endpoint),
             "/tmp/netleaf_lagg_%d.sock", server->port);
#endif
}

NL_LINKAGG_API nl_lagg_server_t* nl_lagg_create(int port) {
    if (port <= 0 || port > 65535) return NULL;
    if (nl_lagg_net_init() != 0) return NULL;
    nl_lagg_init_global_mutex();

    nl_lagg_server_t* server = (nl_lagg_server_t*)calloc(1, sizeof(nl_lagg_server_t));
    if (!server) return NULL;

    server->port = port;
    server->policy = NL_POLICY_ROUND_ROBIN;
    __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);
    server->listen_fd = -1;
    server->pull_timeout_ms = NL_LINKAGG_PULL_DEFAULT_TIMEOUT_MS;
    server->pull_retries = NL_LINKAGG_PULL_DEFAULT_RETRIES;
    server->pool_service_enabled = NL_LAGG_POOL_SERVICE_DEFAULT;
    NL_LAGG_MUTEX_INIT(&server->mutex);
    NL_LAGG_MUTEX_INIT(&server->pool_mutex);
    NL_LAGG_COND_INIT(&server->pool_cond);
    nl_lagg_make_pool_endpoint(server);
    return server;
}

NL_LINKAGG_API void nl_lagg_destroy(nl_lagg_server_t* server) {
    if (!server) return;
    nl_lagg_stop(server);

    nl_lagg_backend_t* b = server->backends;
    while (b) {
        nl_lagg_backend_t* next = b->next;
        free(b);
        b = next;
    }
    NL_LAGG_COND_DESTROY(&server->pool_cond);
    NL_LAGG_MUTEX_DESTROY(&server->pool_mutex);
    NL_LAGG_MUTEX_DESTROY(&server->mutex);
    free(server);
}

NL_LINKAGG_API int nl_lagg_start(nl_lagg_server_t* server) {
    if (!server || __atomic_load_n(&server->running, __ATOMIC_RELAXED)) return NL_LINKAGG_ERROR;
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);   /* 客户端断开时写回不触发 SIGPIPE */
#endif

    intptr_t fd = nl_lagg_listen_socket(server->port);
    if (fd == -1) return NL_LINKAGG_ERROR_PORT_BIND_FAILED;
    server->listen_fd = fd;
    __atomic_store_n(&server->running, 1, __ATOMIC_RELAXED);
    server->active_conns = 0;

    // 跨进程数据池服务（失败时降级为仅进程内拉取）
    if (server->pool_service_enabled) {
        nl_ipc_t* ipc = nl_ipc_create(server->pool_endpoint);
        if (ipc && nl_ipc_listen(ipc) == 0) {
            server->pool_ipc = ipc;
#ifndef _WIN32
            /* 6k：与前端同一开关联动（POSIX）；Windows 命名管道保持线程 */
            int pool_ev = nl_lagg_fe_event_enabled();
            __atomic_store_n(&server->pool_event_mode, pool_ev, __ATOMIC_RELEASE);
            __atomic_store_n(&server->pool_wake_pending, 0, __ATOMIC_RELEASE);
            server->pool_thread = nl_lagg_thread_start(
                pool_ev ? nl_lagg_pool_event_entry : nl_lagg_pool_accept_thread, server);
#else
            __atomic_store_n(&server->pool_event_mode, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&server->pool_wake_pending, 0, __ATOMIC_RELEASE);
            server->pool_thread = nl_lagg_thread_start(nl_lagg_pool_accept_thread, server);
#endif
            if (server->pool_thread == NL_LAGG_THREAD_INVALID) {
                nl_ipc_destroy(ipc);
                server->pool_ipc = NULL;
                __atomic_store_n(&server->pool_event_mode, 0, __ATOMIC_RELEASE);
            } else {
                server->pool_thread_valid = 1;
            }
        } else if (ipc) {
            nl_ipc_destroy(ipc);
        }
        if (!server->pool_ipc)
            nl_log(NL_LOG_WARN, "LinkAgg: IPC pool unavailable (port=%d); in-process pull only", server->port);
    }

    int fe_ev = nl_lagg_fe_event_enabled();
    __atomic_store_n(&server->fe_event_mode, fe_ev, __ATOMIC_RELEASE);
    __atomic_store_n(&server->fe_wake_pending, 0, __ATOMIC_RELEASE);
    server->accept_thread = nl_lagg_thread_start(
        fe_ev ? nl_lagg_fe_event_entry : nl_lagg_conn_accept_entry, server);
    if (server->accept_thread == NL_LAGG_THREAD_INVALID) {
        nl_lagg_stop(server); /* 池服务可能已启动 */
        nl_log(NL_LOG_ERROR, "LinkAgg: frontend thread creation failed (port=%d)", server->port);
        return NL_LINKAGG_ERROR;
    }
    server->accept_thread_valid = 1;
    return NL_LINKAGG_OK;
}

NL_LINKAGG_API void nl_lagg_stop(nl_lagg_server_t* server) {
    if (!server) return;
    if (!__atomic_load_n(&server->running, __ATOMIC_RELAXED) && !server->accept_thread_valid) return;

    __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);
    NL_LAGG_MUTEX_LOCK(&server->mutex);
    NL_LAGG_COND_BROADCAST(&server->pool_cond);
    if (server->fe_reactor) nl_reactor_stop(server->fe_reactor);
    if (server->pool_reactor) nl_reactor_stop(server->pool_reactor);
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
    if (server->accept_thread_valid) {
        nl_lagg_thread_join(server->accept_thread);
        server->accept_thread_valid = 0;
    }
    if (server->listen_fd != -1) {
        NL_LAGG_SOCK_CLOSE((nl_lagg_sock_t)server->listen_fd);
        server->listen_fd = -1;
    }

    // 回收池服务线程：全平台 500ms 超时 accept，无需自连接唤醒。
    if (server->pool_thread_valid && server->pool_ipc) {
        nl_lagg_thread_join(server->pool_thread);
        server->pool_thread_valid = 0;
    }

    nl_reactor_destroy(server->fe_reactor);
    nl_reactor_destroy(server->pool_reactor);
    server->fe_reactor = server->pool_reactor = NULL;

    // 通知并回收所有宿主连接线程
    while (1) {
        NL_LAGG_MUTEX_LOCK(&server->pool_mutex);
        nl_lagg_pool_conn_t* node = server->pool_conns;
        if (node) {
            server->pool_conns = node->next;
            node->owned_by_stop = 1;
        }
        NL_LAGG_MUTEX_UNLOCK(&server->pool_mutex);
        if (!node) break;
        /* 全平台：宿主读线程 500ms 超时检查 running，直接 join 即可，
         * 不做阻塞 BYE 发送（对端不读时 send 可能阻塞在 stop 路径）。 */
        nl_lagg_thread_join(node->thread);
        if (node->conn) nl_ipc_close_nowait(node->conn);
        free(node);
    }

    if (server->pool_ipc) {
        nl_ipc_destroy(server->pool_ipc);
        server->pool_ipc = NULL;
    }

    // 等待在途客户端连接处理完毕（读取/等待均有上限）
    NL_LAGG_MUTEX_LOCK(&server->mutex);
    while (server->active_conns > 0) {
        nl_lagg_cond_timedwait(&server->pool_cond, &server->mutex, 100);
    }
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
}

NL_LINKAGG_API int nl_lagg_add_http_backend(nl_lagg_server_t* server, const char* host,
                                            int port, int weight) {
    if (!server || !host || port <= 0) return NL_LINKAGG_ERROR_INVALID_PARAM;
    if (server->backend_count >= NL_LINKAGG_MAX_BACKENDS) return NL_LINKAGG_ERROR_TOO_MANY_BACKENDS;

    nl_lagg_backend_t* b = (nl_lagg_backend_t*)calloc(1, sizeof(nl_lagg_backend_t));
    if (!b) return NL_LINKAGG_ERROR_MEMORY;

    b->type = NL_BACKEND_HTTP;
    nl_lagg_copy_str(b->host, sizeof(b->host), host);
    b->port = port;
    snprintf(b->endpoint, sizeof(b->endpoint), "%s:%d", host, port);
    b->weight = weight > 0 ? weight : 1;
    b->healthy = 1;

    NL_LAGG_MUTEX_LOCK(&server->mutex);
    b->next = server->backends;
    server->backends = b;
    server->backend_count++;
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
    return NL_LINKAGG_OK;
}

NL_LINKAGG_API int nl_lagg_add_ipc_backend(nl_lagg_server_t* server, const char* endpoint,
                                           int weight) {
    if (!server || !endpoint) return NL_LINKAGG_ERROR_INVALID_PARAM;
    if (server->backend_count >= NL_LINKAGG_MAX_BACKENDS) return NL_LINKAGG_ERROR_TOO_MANY_BACKENDS;

    nl_lagg_backend_t* b = (nl_lagg_backend_t*)calloc(1, sizeof(nl_lagg_backend_t));
    if (!b) return NL_LINKAGG_ERROR_MEMORY;

    b->type = NL_BACKEND_IPC;
    nl_lagg_copy_str(b->endpoint, sizeof(b->endpoint), endpoint);
    b->weight = weight > 0 ? weight : 1;
    b->healthy = 1;

    NL_LAGG_MUTEX_LOCK(&server->mutex);
    b->next = server->backends;
    server->backends = b;
    server->backend_count++;
    NL_LAGG_COND_BROADCAST(&server->pool_cond);
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
#ifndef _WIN32
    nl_lagg_pe_wake(server);
#endif
    return NL_LINKAGG_OK;
}

NL_LINKAGG_API int nl_lagg_remove_backend(nl_lagg_server_t* server, const char* endpoint) {
    if (!server || !endpoint) return NL_LINKAGG_ERROR_INVALID_PARAM;
    int found = 0;
    NL_LAGG_MUTEX_LOCK(&server->mutex);
    nl_lagg_backend_t* prev = NULL;
    nl_lagg_backend_t* b = server->backends;
    while (b) {
        if (strcmp(b->endpoint, endpoint) == 0) {
            if (prev) prev->next = b->next;
            else server->backends = b->next;
            server->backend_count--;
            free(b);
            found = 1;
            break;
        }
        prev = b;
        b = b->next;
    }
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
    return found ? NL_LINKAGG_OK : NL_LINKAGG_ERROR;
}

NL_LINKAGG_API void nl_lagg_set_policy(nl_lagg_server_t* server, nl_lagg_policy_t policy) {
    if (!server) return;
    NL_LAGG_MUTEX_LOCK(&server->mutex);
    server->policy = (int)policy;
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
}

NL_LINKAGG_API void nl_lagg_set_on_connect(nl_lagg_server_t* server,
                                           nl_lagg_on_connect_cb cb, void* user_data) {
    if (!server) return;
    server->on_connect = cb;
    server->user_data = user_data;
}

NL_LINKAGG_API void nl_lagg_set_on_disconnect(nl_lagg_server_t* server,
                                              nl_lagg_on_disconnect_cb cb, void* user_data) {
    if (!server) return;
    server->on_disconnect = cb;
    server->user_data = user_data;
}

// ------------------------------------------------------------------
// 拉取参数 / 状态查询 / 跨进程端点
// ------------------------------------------------------------------
NL_LINKAGG_API void nl_lagg_set_pull_timeout(nl_lagg_server_t* server,
                                             int timeout_ms, int retries) {
    if (!server) return;
    NL_LAGG_MUTEX_LOCK(&server->mutex);
    server->pull_timeout_ms = timeout_ms > 0 ? timeout_ms : NL_LINKAGG_PULL_DEFAULT_TIMEOUT_MS;
    server->pull_retries = retries >= 0 ? retries : NL_LINKAGG_PULL_DEFAULT_RETRIES;
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
}

NL_LINKAGG_API int nl_lagg_get_pull_timeout(nl_lagg_server_t* server) {
    if (!server) return 0;
    return server->pull_timeout_ms;
}

NL_LINKAGG_API int nl_lagg_get_backend_health(nl_lagg_server_t* server, const char* endpoint) {
    if (!server || !endpoint) return -1;
    int health = -1;
    NL_LAGG_MUTEX_LOCK(&server->mutex);
    nl_lagg_backend_t* b = server->backends;
    while (b) {
        if (strcmp(b->endpoint, endpoint) == 0) {
            health = b->healthy ? 1 : 0;
            break;
        }
        b = b->next;
    }
    NL_LAGG_MUTEX_UNLOCK(&server->mutex);
    return health;
}

NL_LINKAGG_API const char* nl_lagg_get_pool_endpoint(nl_lagg_server_t* server,
                                                     char* buf, size_t buf_len) {
    if (!server) return NULL;
    if (buf && buf_len > 0) {
        nl_lagg_copy_str(buf, buf_len, server->pool_endpoint);
        return buf;
    }
    return server->pool_endpoint;
}

NL_LINKAGG_API int nl_lagg_set_pool_service(nl_lagg_server_t* server, int enable) {
    if (!server) return NL_LINKAGG_ERROR_INVALID_PARAM;
    if (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) return NL_LINKAGG_ERROR;
    server->pool_service_enabled = enable ? 1 : 0;
    return NL_LINKAGG_OK;
}
