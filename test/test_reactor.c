/*
 * test_reactor.c - 无锁 MPMC 环与跨平台 reactor 回归测试
 *
 * 覆盖：有界/FIFO/空满语义、4 生产者压力与唯一性、socket 读事件、
 * 一次性/周期定时器、owner 线程取消、跨线程 post、跨线程 stop。
 */
#ifndef _GNU_SOURCE   /* c99 严格模式下暴露 socketpair/usleep/sched_yield */
#define _GNU_SOURCE
#endif

#include "../src/common/nl_mpmc_ring.h"
#include "../src/common/nl_reactor.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <process.h>
typedef HANDLE test_thread_t;
#define TEST_SLEEP_MS(ms) Sleep((DWORD)(ms))
#else
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/time.h>
typedef pthread_t test_thread_t;
#define TEST_SLEEP_MS(ms) usleep((useconds_t)(ms) * 1000u)
#endif

static int g_total;
static int g_pass;

static void expect(const char* name, int ok) {
    g_total++;
    if (ok) {
        g_pass++;
        printf("  PASS: %s\n", name);
    } else {
        printf("  FAIL: %s\n", name);
    }
}

/* ---------------- 无锁环 ---------------- */
static void test_ring_basic(void) {
    nl_mpmc_ring_t q;
    expect("ring init", nl_ring_init(&q, 2) == NL_RING_OK);
    expect("容量取 2 的幂", nl_ring_capacity(&q) == 2);
    int a = 1, b = 2, c = 3;
    expect("push a", nl_ring_push(&q, &a) == NL_RING_OK);
    expect("push b", nl_ring_push(&q, &b) == NL_RING_OK);
    expect("满时拒绝", nl_ring_push(&q, &c) == NL_RING_FULL);
    void* out = NULL;
    expect("FIFO pop a", nl_ring_pop(&q, &out) == NL_RING_OK && out == &a);
    expect("push c 恢复", nl_ring_push(&q, &c) == NL_RING_OK);
    expect("FIFO pop b", nl_ring_pop(&q, &out) == NL_RING_OK && out == &b);
    expect("FIFO pop c", nl_ring_pop(&q, &out) == NL_RING_OK && out == &c);
    expect("空时 EMPTY", nl_ring_pop(&q, &out) == NL_RING_EMPTY);
    nl_ring_close(&q);
    expect("关闭后 push 拒绝", nl_ring_push(&q, &a) == NL_RING_CLOSED);
    nl_ring_destroy(&q);
}

#define PRODUCERS 4
#define PER_PRODUCER 10000
static nl_mpmc_ring_t g_q;
static unsigned char g_seen[PRODUCERS * PER_PRODUCER];

#ifdef _WIN32
static unsigned __stdcall producer_main(void* arg)
#else
static void* producer_main(void* arg)
#endif
{
    int id = (int)(intptr_t)arg;
    for (int i = 0; i < PER_PRODUCER; i++) {
        int* v = (int*)malloc(sizeof(*v));
        if (!v) return 0;
        *v = id * PER_PRODUCER + i;
        while (nl_ring_push(&g_q, v) != NL_RING_OK) {
#ifdef _WIN32
            Sleep(0);
#else
            sched_yield();
#endif
        }
    }
    return 0;
}

static void test_ring_mpsc(void) {
    expect("压力队列初始化", nl_ring_init(&g_q, 64) == NL_RING_OK);
    memset(g_seen, 0, sizeof(g_seen));
    test_thread_t threads[PRODUCERS];
    for (int i = 0; i < PRODUCERS; i++) {
#ifdef _WIN32
        threads[i] = (HANDLE)_beginthreadex(NULL, 0, producer_main,
                                            (void*)(intptr_t)i, 0, NULL);
#else
        pthread_create(&threads[i], NULL, producer_main, (void*)(intptr_t)i);
#endif
    }
    int received = 0;
    int duplicates = 0;
    int64_t deadline = nl_reactor_now_ms() + 15000;
    while (received < PRODUCERS * PER_PRODUCER && nl_reactor_now_ms() < deadline) {
        void* item = NULL;
        if (nl_ring_pop(&g_q, &item) == NL_RING_OK) {
            int* v = (int*)item;
            if (*v >= 0 && *v < PRODUCERS * PER_PRODUCER) {
                if (g_seen[*v]) duplicates++;
                g_seen[*v] = 1;
            }
            received++;
            free(v);
        }
    }
    for (int i = 0; i < PRODUCERS; i++) {
#ifdef _WIN32
        WaitForSingleObject(threads[i], INFINITE);
        CloseHandle(threads[i]);
#else
        pthread_join(threads[i], NULL);
#endif
    }
    int missing = 0;
    for (int i = 0; i < PRODUCERS * PER_PRODUCER; i++)
        if (!g_seen[i]) missing++;
    expect("MPSC 4x10000 全量收到", received == PRODUCERS * PER_PRODUCER);
    expect("MPSC 无重复", duplicates == 0);
    expect("MPSC 无丢失", missing == 0);
    nl_ring_destroy(&g_q);
}

/* ---------------- reactor ---------------- */
static int g_read_events;
static char g_read_data[32];
static void on_read(nl_reactor_t* r, nl_reactor_fd_t fd, void* ud, uint32_t ev) {
    (void)r; (void)ud;
    if (ev & NL_REACTOR_READ) {
        g_read_events++;
#ifdef _WIN32
        int n = recv((SOCKET)fd, g_read_data, sizeof(g_read_data) - 1, 0);
#else
        ssize_t n = read((int)fd, g_read_data, sizeof(g_read_data) - 1);
#endif
        if (n > 0) g_read_data[n] = '\0';
    }
}

static int g_once_count;
static int g_every_count;
static uint64_t g_periodic_id;
static int g_thread_match = 1;
#ifdef _WIN32
static DWORD g_owner_tid;
#else
static pthread_t g_owner_tid;
#endif

static void once_cb(nl_reactor_t* r, void* ud) {
    (void)r; (void)ud;
    g_once_count++;
#ifdef _WIN32
    if (GetCurrentThreadId() != g_owner_tid) g_thread_match = 0;
#else
    if (!pthread_equal(pthread_self(), g_owner_tid)) g_thread_match = 0;
#endif
}

static void every_cb(nl_reactor_t* r, void* ud) {
    (void)ud;
    g_every_count++;
    if (g_every_count == 3) nl_reactor_cancel_timer(r, g_periodic_id);
}

static void post_cb(nl_reactor_t* r, void* ud) {
    (void)r;
    int* n = (int*)ud;
    (*n)++;
}

static int g_post_count;
static int g_post_fail;

#ifdef _WIN32
static unsigned __stdcall poster_main(void* arg)
#else
static void* poster_main(void* arg)
#endif
{
    nl_reactor_t* r = (nl_reactor_t*)arg;
    for (int i = 0; i < 1000; i++) {
        if (nl_reactor_post(r, post_cb, &g_post_count) != NL_REACTOR_OK) {
            g_post_fail = 1;
            break;
        }
    }
    return 0;
}

#ifdef _WIN32
static unsigned __stdcall stopper_main(void* arg)
#else
static void* stopper_main(void* arg)
#endif
{
    nl_reactor_t* r = (nl_reactor_t*)arg;
    TEST_SLEEP_MS(20);
    nl_reactor_stop(r);
    return 0;
}

#ifdef _WIN32
static int make_test_socketpair(SOCKET sv[2]) {
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr*)&a, sizeof(a)) == SOCKET_ERROR ||
        listen(ls, 1) == SOCKET_ERROR) {
        closesocket(ls);
        return -1;
    }
    socklen_t alen = sizeof(a);
    getsockname(ls, (struct sockaddr*)&a, &alen);
    sv[1] = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sv[1] == INVALID_SOCKET ||
        connect(sv[1], (struct sockaddr*)&a, sizeof(a)) == SOCKET_ERROR) {
        if (sv[1] != INVALID_SOCKET) closesocket(sv[1]);
        closesocket(ls);
        return -1;
    }
    sv[0] = accept(ls, NULL, NULL);
    closesocket(ls);
    if (sv[0] == INVALID_SOCKET) {
        closesocket(sv[1]);
        return -1;
    }
    u_long nb = 1;
    ioctlsocket(sv[0], FIONBIO, &nb);
    ioctlsocket(sv[1], FIONBIO, &nb);
    return 0;
}
#endif

static void test_reactor(void) {
    nl_reactor_t* r = NULL;
    expect("reactor create", nl_reactor_create(&r, 16) == NL_REACTOR_OK && r != NULL);
    if (!r) return;
#ifdef _WIN32
    g_owner_tid = GetCurrentThreadId();
#else
    g_owner_tid = pthread_self();
#endif

#ifdef _WIN32
    SOCKET sv[2] = {INVALID_SOCKET, INVALID_SOCKET};
    int paired = make_test_socketpair(sv) == 0;
    expect("测试 socketpair", paired);
    if (!paired) { nl_reactor_destroy(r); return; }
#else
    int sv[2];
    expect("测试 socketpair", socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
#endif
    expect("注册读事件", nl_reactor_add(r, (nl_reactor_fd_t)sv[0],
                                      NL_REACTOR_READ, on_read, NULL) == 0);
    expect("重复注册拒绝", nl_reactor_add(r, (nl_reactor_fd_t)sv[0],
                                      NL_REACTOR_READ, on_read, NULL) != 0);
#ifdef _WIN32
    send(sv[1], "hello", 5, 0);
#else
    expect("写入测试数据", write(sv[1], "hello", 5) == 5);
#endif
    expect("读事件触发", nl_reactor_run_once(r, 500) == NL_REACTOR_OK);
    expect("读回调一次", g_read_events == 1);
    expect("读数据正确", strcmp(g_read_data, "hello") == 0);
    expect("删除事件", nl_reactor_del(r, (nl_reactor_fd_t)sv[0]) == 0);
#ifdef _WIN32
    closesocket(sv[0]); closesocket(sv[1]);
#else
    close(sv[0]); close(sv[1]);
#endif

    expect("注册一次性定时器", nl_reactor_call_later(r, 10, once_cb, NULL) != 0);
    expect("一次性定时器触发", nl_reactor_run_once(r, 500) == NL_REACTOR_OK);
    expect("一次性计数=1", g_once_count == 1);
    expect("回调在 owner 线程", g_thread_match == 1);

    g_periodic_id = nl_reactor_call_every(r, 5, every_cb, NULL);
    expect("周期定时器创建", g_periodic_id != 0);
    int ticks = 0;
    while (g_every_count < 3 && ticks++ < 100) nl_reactor_run_once(r, 50);
    expect("周期回调三次后自取消", g_every_count == 3);
    expect("取消已不存在返回错误", nl_reactor_cancel_timer(r, g_periodic_id) != 0);

    test_thread_t poster;
#ifdef _WIN32
    poster = (HANDLE)_beginthreadex(NULL, 0, poster_main, r, 0, NULL);
    WaitForSingleObject(poster, INFINITE);
    CloseHandle(poster);
#else
    pthread_create(&poster, NULL, poster_main, r);
    pthread_join(poster, NULL);
#endif
    expect("跨线程 post 唤醒并执行", nl_reactor_run_once(r, 100) == NL_REACTOR_OK);
    expect("跨线程 post 无投递失败", g_post_fail == 0);
    expect("跨线程 post 全部执行", g_post_count == 1000);

    /* 上面覆盖先入队再驱动；这里让消费者与生产者同时运行，检验合并通知。 */
    g_post_count = 0;
#ifdef _WIN32
    poster = (HANDLE)_beginthreadex(NULL, 0, poster_main, r, 0, NULL);
    int started = poster != NULL;
#else
    int started = pthread_create(&poster, NULL, poster_main, r) == 0;
#endif
    int64_t deadline = nl_reactor_now_ms() + 2000;
    while (started && g_post_count < 1000 && nl_reactor_now_ms() < deadline)
        if (nl_reactor_run_once(r, 250) != NL_REACTOR_OK) break;
    if (started) {
#ifdef _WIN32
        WaitForSingleObject(poster, INFINITE);
        CloseHandle(poster);
#else
        pthread_join(poster, NULL);
#endif
    }
    expect("并发消费与合并唤醒不丢任务", started && !g_post_fail && g_post_count == 1000);

    test_thread_t stopper;
#ifdef _WIN32
    stopper = (HANDLE)_beginthreadex(NULL, 0, stopper_main, r, 0, NULL);
#else
    pthread_create(&stopper, NULL, stopper_main, r);
#endif
    int64_t before = nl_reactor_now_ms();
    int rc = nl_reactor_run_once(r, 5000);
    int64_t elapsed = nl_reactor_now_ms() - before;
#ifdef _WIN32
    WaitForSingleObject(stopper, INFINITE);
    CloseHandle(stopper);
#else
    pthread_join(stopper, NULL);
#endif
    expect("跨线程 stop 返回 STOPPED", rc == NL_REACTOR_STOPPED);
    expect("stop 不等待完整 5s", elapsed < 1000);
    nl_reactor_destroy(r);
}

#ifndef _WIN32
typedef struct { int a, b, first, replaced, failed, modify; } reuse_ctx;
static void replacement(nl_reactor_t* r, nl_reactor_fd_t fd, void* data, uint32_t events) {
    (void)r; (void)fd; (void)events;
    ((reuse_ctx*)data)->replaced++;
}
static void replace_peer(nl_reactor_t* r, nl_reactor_fd_t fd, void* data, uint32_t events) {
    (void)events;
    reuse_ctx* ctx = data;
    int peer = fd == ctx->a ? ctx->b : ctx->a;
    char c;
    if (ctx->modify && ctx->first) {
        if (events != NL_REACTOR_WRITE) ctx->failed = 1;
        ctx->replaced++;
        return;
    }
    ctx->first++;
    if (recv((int)fd, &c, 1, MSG_DONTWAIT) != 1) ctx->failed = 1;
    if (ctx->modify) {
        if (nl_reactor_mod(r, peer, NL_REACTOR_WRITE)) ctx->failed = 1;
    } else if (nl_reactor_del(r, peer) ||
               nl_reactor_add(r, peer, NL_REACTOR_READ, replacement, ctx)) ctx->failed = 1;
}
static void test_watch_reuse(int modify) {
    nl_reactor_t* r = NULL;
    int a[2] = {-1,-1}, b[2] = {-1,-1};
    int ok = !nl_reactor_create(&r, 8) && !socketpair(AF_UNIX,SOCK_STREAM,0,a) &&
             !socketpair(AF_UNIX,SOCK_STREAM,0,b);
    reuse_ctx ctx = {a[0], b[0], 0, 0, 0, modify};
    expect("同批两个可读连接", ok && !nl_reactor_add(r,a[0],NL_REACTOR_READ,replace_peer,&ctx) &&
           !nl_reactor_add(r,b[0],NL_REACTOR_READ,replace_peer,&ctx) &&
           write(a[1],"a",1)==1 && write(b[1],"b",1)==1);
    if (ok) {
        expect(modify ? "切换方向不接收旧读事件" : "重注册不接收旧批次事件",
               !nl_reactor_run_once(r,200) && !ctx.failed && ctx.first==1 && !ctx.replaced);
        expect("下一轮新关注可正常接收", !nl_reactor_run_once(r,200) && !ctx.failed && ctx.replaced==1);
    }
    nl_reactor_destroy(r);
    for (int i=0;i<2;i++) { if(a[i]>=0) close(a[i]); if(b[i]>=0) close(b[i]); }
}
#endif

static void repost_cb(nl_reactor_t* r, void* data) {
    int* count = data;
    if (++*count < 8192 && nl_reactor_post(r, repost_cb, data) != NL_REACTOR_OK)
        *count = -1;
}

static void stop_cb(nl_reactor_t* r, void* unused) {
    (void)unused;
    nl_reactor_stop(r);
}

static void test_fairness(void) {
    nl_reactor_t* r = NULL;
    int count = 0, fired = 0;
    expect("公平性 reactor 创建", nl_reactor_create(&r, 8) == NL_REACTOR_OK);
    if (!r) return;
    expect("注册零延时定时器", nl_reactor_call_later(r, 0, post_cb, &fired) != 0);
    expect("启动有限自投递链", nl_reactor_post(r, repost_cb, &count) == NL_REACTOR_OK);
    expect("自投递未耗尽前已让出执行权并处理定时器",
           nl_reactor_run_once(r, 0) == NL_REACTOR_OK && count > 0 && count < 8192 && fired == 1);
    for (int i = 0; i < 32 && count > 0 && count < 8192; ++i)
        if (nl_reactor_run_once(r, 0) != NL_REACTOR_OK) break;
    expect("跨轮自投递不丢失且定时器不重复", count == 8192 && fired == 1);
    nl_reactor_post(r, stop_cb, NULL);
    nl_reactor_post(r, post_cb, &fired);
    expect("回调停止后不再执行排队任务", nl_reactor_run_once(r, 100) == NL_REACTOR_STOPPED && fired == 1);
    expect("停止后拒绝新定时器", !nl_reactor_call_later(r, 0, post_cb, &fired) &&
           !nl_reactor_call_every(r, 10, post_cb, &fired));
    nl_reactor_destroy(r);
}

int main(void) {
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    printf("=== Reactor/Ring Test ===\n");
    test_ring_basic();
    test_ring_mpsc();
    test_reactor();
#ifndef _WIN32
    test_watch_reuse(0);
    test_watch_reuse(1);
#endif
    test_fairness();
    printf("\n汇总: %d/%d 通过\n", g_pass, g_total);
    return g_pass == g_total ? 0 : 1;
}
