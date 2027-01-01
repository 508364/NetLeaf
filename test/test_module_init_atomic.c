/* 模块注册表一次性初始化的并发回归：nl_modules_init 被多线程同时首次调用。 */
#include "netleaf.h"
#include "netleaf_module.h"
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
static LONG g_go = 0;
static int g_failed = 0;
static DWORD WINAPI worker(LPVOID arg) {
    (void)arg;
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE)) SwitchToThread();
    for (int i = 0; i < 32; i++) {
        if (nl_modules_init() != 0 ||
            !nl_module_get_info(NL_MODULE_CORE) ||
            strcmp(nl_module_get_name(NL_MODULE_CORE), "netleaf") != 0)
            __atomic_store_n(&g_failed, 1, __ATOMIC_RELAXED);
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
    for (int i = 0; i < 32; i++) {
        if (nl_modules_init() != 0 ||
            !nl_module_get_info(NL_MODULE_CORE) ||
            strcmp(nl_module_get_name(NL_MODULE_CORE), "netleaf") != 0)
            __atomic_store_n(&g_failed, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void) {
    enum { N = 8 };
    CHECK(!nl_module_get_info(NL_MODULE_CORE));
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
    CHECK(nl_module_get_info(NL_MODULE_CORE) != NULL);
    CHECK(nl_module_get_info_by_name("netleaf") == nl_module_get_info(NL_MODULE_CORE));
    CHECK(nl_module_get_count() >= 1);
    CHECK(nl_modules_shutdown() == 0);
    CHECK(nl_module_get_info(NL_MODULE_CORE) == NULL);
    CHECK(nl_modules_init() == 0);
    CHECK(nl_module_get_info(NL_MODULE_CORE) != NULL);
    nl_modules_shutdown();
    puts("PASS: concurrent module initialization is serialized and restartable");
    return 0;
}
