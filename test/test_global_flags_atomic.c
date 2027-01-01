/* 全局开关并发切换回归：优化开关与 Web 自动清理标志。 */
#include "netleaf.h"
#include <stdio.h>

extern void nl_optimize_enable(void);
extern void nl_optimize_disable(void);
extern int nl_optimize_is_enabled(void);
extern void nl_web_set_auto_cleanup(int enable);

#ifdef _WIN32
#include <windows.h>
static LONG g_go = 0;
static int g_failed = 0;
static DWORD WINAPI worker(LPVOID arg) {
    (void)arg;
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE)) SwitchToThread();
    for (int i = 0; i < 2000; i++) {
        if (i & 1) nl_optimize_disable(); else nl_optimize_enable();
        int v = nl_optimize_is_enabled();
        if (v != 0 && v != 1) __atomic_store_n(&g_failed, 1, __ATOMIC_RELAXED);
        nl_web_set_auto_cleanup((i & 1) ? 0 : 1);
    }
    return 0;
}
#else
#include <pthread.h>
#include <sched.h>
static int g_go = 0;
static int g_failed = 0;
static void* worker(void* arg) {
    (void)arg;
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE)) sched_yield();
    for (int i = 0; i < 2000; i++) {
        if (i & 1) nl_optimize_disable(); else nl_optimize_enable();
        int v = nl_optimize_is_enabled();
        if (v != 0 && v != 1) __atomic_store_n(&g_failed, 1, __ATOMIC_RELAXED);
        nl_web_set_auto_cleanup((i & 1) ? 0 : 1);
    }
    return NULL;
}
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void) {
    enum { N = 8 };
    CHECK(nl_optimize_is_enabled() == 1);
#ifdef _WIN32
    HANDLE th[N];
    for (int i = 0; i < N; i++) {
        th[i] = CreateThread(NULL, 0, worker, NULL, 0, NULL);
        CHECK(th[i] != NULL);
    }
    InterlockedExchange(&g_go, 1);
    for (int i = 0; i < N; i++) {
        CHECK(WaitForSingleObject(th[i], 10000) == WAIT_OBJECT_0);
        CloseHandle(th[i]);
    }
#else
    pthread_t th[N];
    for (int i = 0; i < N; i++) CHECK(pthread_create(&th[i], NULL, worker, NULL) == 0);
    __atomic_store_n(&g_go, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < N; i++) CHECK(pthread_join(th[i], NULL) == 0);
#endif
    CHECK(!__atomic_load_n(&g_failed, __ATOMIC_RELAXED));
    nl_optimize_disable();
    CHECK(nl_optimize_is_enabled() == 0);
    nl_optimize_enable();
    CHECK(nl_optimize_is_enabled() == 1);
    nl_web_set_auto_cleanup(0);
    puts("PASS: concurrent optimization and auto-cleanup flag toggles");
    return 0;
}
