#include "netleaf.h"
#include <stdio.h>
#include <stdint.h>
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

int main(void) {
#ifdef _WIN32
    HANDLE workers[N];
    for (int i=0; i<N; ++i) {
        workers[i]=(HANDLE)_beginthreadex(NULL,0,worker,(void*)(uintptr_t)i,0,NULL);
        CHECK(workers[i]);
    }
#else
    pthread_t workers[N];
    for (int i=0; i<N; ++i) CHECK(!pthread_create(&workers[i],NULL,worker,(void*)(uintptr_t)i));
#endif
    __atomic_store_n(&go,1,__ATOMIC_RELEASE);
    for (int i=0; i<N; ++i) {
#ifdef _WIN32
        CHECK(WaitForSingleObject(workers[i],10000)==WAIT_OBJECT_0);
        CloseHandle(workers[i]);
#else
        CHECK(!pthread_join(workers[i],NULL));
#endif
    }
    CHECK(!__atomic_load_n(&failed,__ATOMIC_RELAXED));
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
    return 0;
}
