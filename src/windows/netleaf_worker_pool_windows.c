/**
 * netleaf_worker_pool_windows.c
 *
 * 旧版阻塞式 worker 线程池实现。仅在 NETLEAF_LEGACY_WORKER_POOL=ON 时编译。
 * 默认构建不包含本文件，主路径为 IOCP 引擎。
 */
#include "netleaf_worker_pool_windows.h"

/* worker 扩容互斥锁：扩容（grow）在锁内查 running 后创建线程，stop
 * （nl_web_stop → nl_worker_pool_mark_stopped）在锁内置 running=0 ——
 * 保证扩容句柄在 join 读 count 前全部落地，不漏 join。 */
static CRITICAL_SECTION g_grow_cs;
static INIT_ONCE g_grow_cs_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK nl_grow_cs_init(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_grow_cs);
    return TRUE;
}
static void grow_cs_enter(void) {
    InitOnceExecuteOnce(&g_grow_cs_once, nl_grow_cs_init, NULL, NULL);
    EnterCriticalSection(&g_grow_cs);
}
static void grow_cs_leave(void) { LeaveCriticalSection(&g_grow_cs); }

static void nl_worker_pool_maybe_grow(nl_worker_pool_ctx_t* ctx);

static DWORD WINAPI nl_worker_thread(LPVOID arg) {
    nl_worker_pool_ctx_t* ctx = (nl_worker_pool_ctx_t*)arg;
    if (!ctx) return 0;

    /* 第189轮 stop 死锁修复：同 Linux —— 阻塞 accept 不检查 running，
     * 调用方必须先 join 再 closesocket → 空闲时 stop 永远卡死。
     * 先 WSAPoll(200ms) 等可读再 accept，空闲时最多 200ms 唤醒一次。
     * listen 已被调用方设为非阻塞：竞争输家拿 WSAEWOULDBLOCK 回循环退避。 */
    while (__atomic_load_n(ctx->running, __ATOMIC_RELAXED)) {
        WSAPOLLFD pfd;
        pfd.fd = ctx->sock;
        pfd.events = POLLRDNORM;
        pfd.revents = 0;
        int rc = WSAPoll(&pfd, 1, 200);
        if (rc <= 0) {
            if (!__atomic_load_n(ctx->running, __ATOMIC_RELAXED)) break;
            Sleep(10);
            continue;
        }
        SOCKET client = accept(ctx->sock, NULL, NULL);
        if (client == INVALID_SOCKET) {
            // accept 失败（wouldblock/fd 耗尽/被中断）时退避，避免 tight loop 空转
            Sleep(10);
            continue;
        }
        /* Windows：accept 的新 socket 继承 listening socket 的阻塞模式，恢复阻塞 */
        u_long nb = 0;
        ioctlsocket(client, FIONBIO, &nb);
        nl_worker_pool_maybe_grow(ctx);
        InterlockedIncrement(&ctx->busy);
        ctx->handle_client(ctx->owner, client);
        InterlockedDecrement(&ctx->busy);
    }
    return 0;
}

/* listen 积压且**全部 worker 忙碌**时才补建 worker：keep-alive 连接会持续
 * 占用 worker（阻塞 recv 等下一请求），固定槽位下高并发 ka 连接会令多余
 * 连接排队饿死。未全忙时一次原子读即返回（短连接高 QPS 零额外开销——
 * 早期每 accept 都 WSAPoll+抢锁的版本实测 QPS 腰斩）。 */
static void nl_worker_pool_maybe_grow(nl_worker_pool_ctx_t* ctx) {
    if (!ctx || ctx->count >= ctx->capacity) return;
    if (InterlockedCompareExchange(&ctx->busy, 0, 0) < ctx->count)
        return;                                  /* 有空闲 worker：不扩 */
    WSAPOLLFD p;
    p.fd = ctx->sock;
    p.events = POLLRDNORM;
    p.revents = 0;
    if (WSAPoll(&p, 1, 0) <= 0) return;          /* 无积压：不扩 */
    grow_cs_enter();
    if (__atomic_load_n(ctx->running, __ATOMIC_RELAXED) && ctx->count < ctx->capacity) {
        int slot = ctx->count;
        HANDLE h = CreateThread(NULL, 0, nl_worker_thread, ctx, 0, NULL);
        if (h) {
            /* 先落句柄再递增：join 按 count 取句柄不会读到空槽 */
            ctx->handles[slot] = h;
            ctx->count++;
        }
    }
    grow_cs_leave();
}

int nl_worker_pool_start(nl_worker_pool_ctx_t* ctx, int target) {
    if (!ctx || !ctx->handles || ctx->capacity <= 0 || target <= 0) {
        if (ctx) { ctx->count = 0; ctx->active = 0; }
        return 0;
    }
    if (target > ctx->capacity) target = ctx->capacity;

    int started = 0;
    for (int i = 0; i < target; i++) {
        ctx->handles[i] = CreateThread(NULL, 0, nl_worker_thread, ctx, 0, NULL);
        if (!ctx->handles[i]) break;
        started++;
    }
    ctx->count  = started;
    ctx->active = 1;
    return started;
}

void nl_worker_pool_join(nl_worker_pool_ctx_t* ctx, int started) {
    if (!ctx) return;
    if (started > ctx->capacity) started = ctx->capacity;
    for (;;) {
        grow_cs_enter();
        int n = ctx->count;
        grow_cs_leave();
        if (n < started) n = started;
        for (int i = 0; i < n; i++) {
            if (ctx->handles && ctx->handles[i]) {
                WaitForSingleObject(ctx->handles[i], INFINITE);
                CloseHandle(ctx->handles[i]);
                ctx->handles[i] = NULL;
            }
        }
        /* 等待期间扩容可能新增句柄：加锁复核（已知句柄全部退出 ⇒ running
         * 已为 0 ⇒ grow 不再创建，复核通过即终态） */
        grow_cs_enter();
        int n2 = ctx->count;
        grow_cs_leave();
        if (n2 <= n) break;
    }
    ctx->count  = 0;
    ctx->active = 0;
}

void nl_worker_pool_mark_stopped(long* running) {
    grow_cs_enter();
    if (running) __atomic_store_n(running, 0, __ATOMIC_RELAXED);
    grow_cs_leave();
}
