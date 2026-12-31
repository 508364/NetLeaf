#include "netleaf.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <process.h>
#else
#include <pthread.h>
#include <sched.h>
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL %d: %s\n",__LINE__,#x); return 1; } } while (0)
enum { N = 7 };
static int go, failed;
static int clear_mode;

#ifdef _WIN32
static unsigned __stdcall worker(void* arg)
#else
static void* worker(void* arg)
#endif
{
    unsigned i = (unsigned)(uintptr_t)arg;
    nl_lazy_module_t bit = (nl_lazy_module_t)(1u << i);
    while (!__atomic_load_n(&go, __ATOMIC_ACQUIRE)) {
#ifdef _WIN32
        Sleep(1);
#else
        sched_yield();
#endif
    }
    if (clear_mode) {
        if (i == 0) {
            for (int j = 0; j < 128; ++j) nl_lazy_stop_module(NL_LAZY_MODULE_SYSINFO);
        } else {
            for (int j = 0; j < 256; ++j) {
                if (!*nl_sys_info_get_os_name() || !*nl_sys_info_get_architecture() ||
                    !*nl_sys_info_get_runtime_version() || !*nl_sys_info_get_cpu_model())
                    __atomic_store_n(&failed, 1, __ATOMIC_RELAXED);
            }
        }
        return 0;
    }
    /* 每个线程独占一位，同时竞争整个状态字。其他位的变更不能覆盖本位。 */
    for (int j=0; j<2000; ++j) {
        nl_lazy_preload_module(bit);
        if (!nl_lazy_is_module_loaded(bit) || nl_lazy_get_module_status(bit) != NL_LAZY_STATUS_LOADED)
            __atomic_store_n(&failed,1,__ATOMIC_RELAXED);
        if (bit != NL_LAZY_MODULE_SYSINFO) {
            nl_lazy_stop_module(bit);
            if (nl_lazy_is_module_loaded(bit) || nl_lazy_get_module_status(bit) != NL_LAZY_STATUS_STOPPED)
                __atomic_store_n(&failed,1,__ATOMIC_RELAXED);
        }
        nl_lazy_disable_module(bit);
        if (nl_lazy_is_enabled(bit)) __atomic_store_n(&failed,1,__ATOMIC_RELAXED);
        nl_lazy_enable_module(bit);
    }
    nl_lazy_preload_module(bit);
    return 0;
}

static int run_workers(int count) {
    __atomic_store_n(&go,0,__ATOMIC_RELAXED);
#ifdef _WIN32
    HANDLE workers[N];
    for (int i=0; i<count; ++i) {
        workers[i]=(HANDLE)_beginthreadex(NULL,0,worker,(void*)(uintptr_t)i,0,NULL);
        CHECK(workers[i]);
    }
#else
    pthread_t workers[N];
    for (int i=0; i<count; ++i) CHECK(!pthread_create(&workers[i],NULL,worker,(void*)(uintptr_t)i));
#endif
    __atomic_store_n(&go,1,__ATOMIC_RELEASE);
    for (int i=0; i<count; ++i) {
#ifdef _WIN32
        CHECK(WaitForSingleObject(workers[i],10000)==WAIT_OBJECT_0);
        CloseHandle(workers[i]);
#else
        CHECK(!pthread_join(workers[i],NULL));
#endif
    }
    CHECK(!__atomic_load_n(&failed,__ATOMIC_RELAXED));
    return 0;
}

int main(void) {
    CHECK(!run_workers(N));
    for (int i=0; i<N; ++i) CHECK(nl_lazy_is_module_loaded(1u<<i) && nl_lazy_is_enabled(1u<<i));
    CHECK(!nl_lazy_is_module_loaded(0x80));
    nl_lazy_stop_module(NL_LAZY_MODULE_HTTP | NL_LAZY_MODULE_JSON);
    CHECK(nl_lazy_get_module_status(NL_LAZY_MODULE_ALL)==NL_LAZY_STATUS_STOPPED);
    CHECK(!nl_lazy_is_module_loaded(NL_LAZY_MODULE_HTTP | NL_LAZY_MODULE_JSON));
    CHECK(nl_lazy_is_module_loaded(NL_LAZY_MODULE_ALL));
    nl_lazy_enable(0);
    nl_lazy_clear_all_cache();
    nl_lazy_preload_module(NL_LAZY_MODULE_ALL);
    CHECK(!nl_lazy_is_module_loaded(NL_LAZY_MODULE_ALL));
    CHECK(nl_lazy_get_module_status(NL_LAZY_MODULE_ALL)==NL_LAZY_STATUS_UNLOADED);
    nl_lazy_enable(1);
    nl_lazy_preload_module(NL_LAZY_MODULE_ALL);
    for (int i=0; i<N; ++i) CHECK(nl_lazy_get_module_status(1u<<i)==NL_LAZY_STATUS_LOADED);
    CHECK(!nl_lazy_set_thread_count(256) && nl_lazy_set_thread_count(257)==-1);
    CHECK(nl_lazy_set_thread_count(0)==-1 && nl_lazy_get_thread_count()==256);
    puts("PASS: concurrent Lazy preload, stop, enable masks, reset and thread count");
    const char* os = nl_sys_info_get_os_name();
    char saved[256];
    snprintf(saved, sizeof(saved), "%s", os);
    CHECK(saved[0] && nl_sys_info_is_loaded());
    clear_mode = 1;
    CHECK(!run_workers(1));
    CHECK(!nl_sys_info_is_loaded());
    CHECK(!strcmp(os, saved)); /* 另一线程清理不应改写调用者已取得的字符串 */
    CHECK(!run_workers(N));
    CHECK(!strcmp(os, saved));
    nl_lazy_clear_all_cache();
    CHECK(!nl_sys_info_is_loaded());
    CHECK(!strcmp(nl_sys_info_get_os_name(),saved) && nl_sys_info_is_loaded());
    puts("PASS: concurrent system cache invalidation, retained strings and reload");
    return 0;
}
