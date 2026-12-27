#ifdef _WIN32

#include "netleaf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* 无锁状态表：以下变量与 g_module_status[] 一律经 __atomic_* 读写，
 * 查询/快路径（is_enabled/is_module_loaded/get_module_status/preload 首查）
 * 不取锁；g_lazy_mutex 仅串行化加载/卸载的状态转换与 clear_all_cache。 */
static int g_lazy_enabled = 1;
static unsigned char g_loaded_modules = 0;
static unsigned char g_enabled_modules = NL_LAZY_MODULE_ALL;
static unsigned char g_module_status[8] = {0};
static int g_thread_count = 4;
static CRITICAL_SECTION g_lazy_mutex;
static int g_mutex_initialized = 0;

static void ensure_mutex(void) {
    if (!g_mutex_initialized) {
        InitializeCriticalSection(&g_lazy_mutex);
        g_mutex_initialized = 1;
    }
}

static void set_module_status(nl_lazy_module_t module, nl_lazy_status_t status) {
    unsigned char idx = 0;
    nl_lazy_module_t m = 1;
    while (m <= module && idx < 8) {
        if (module & m) {
            __atomic_store_n(&g_module_status[idx], (unsigned char)status, __ATOMIC_RELEASE);
        }
        m <<= 1;
        idx++;
    }
}

static nl_lazy_status_t get_module_status(nl_lazy_module_t module) {
    unsigned char idx = 0;
    nl_lazy_module_t m = 1;
    while (m <= module && idx < 8) {
        if (module & m) {
            return (nl_lazy_status_t)__atomic_load_n(&g_module_status[idx], __ATOMIC_ACQUIRE);
        }
        m <<= 1;
        idx++;
    }
    return NL_LAZY_STATUS_UNLOADED;
}

static void load_http_module(void) {
    if (__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_HTTP) return;
    
    ensure_mutex();
    EnterCriticalSection(&g_lazy_mutex);
    if (!(__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_HTTP)) {
        set_module_status(NL_LAZY_MODULE_HTTP, NL_LAZY_STATUS_LOADING);
        __atomic_fetch_or(&g_loaded_modules, (unsigned char)(NL_LAZY_MODULE_HTTP), __ATOMIC_ACQ_REL);
        set_module_status(NL_LAZY_MODULE_HTTP, NL_LAZY_STATUS_LOADED);
    }
    LeaveCriticalSection(&g_lazy_mutex);
}

static void load_websocket_module(void) {
    if (__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_WEBSOCKET) return;
    
    ensure_mutex();
    EnterCriticalSection(&g_lazy_mutex);
    if (!(__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_WEBSOCKET)) {
        set_module_status(NL_LAZY_MODULE_WEBSOCKET, NL_LAZY_STATUS_LOADING);
        __atomic_fetch_or(&g_loaded_modules, (unsigned char)(NL_LAZY_MODULE_WEBSOCKET), __ATOMIC_ACQ_REL);
        set_module_status(NL_LAZY_MODULE_WEBSOCKET, NL_LAZY_STATUS_LOADED);
    }
    LeaveCriticalSection(&g_lazy_mutex);
}

static void load_tcp_module(void) {
    if (__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_TCP) return;
    
    ensure_mutex();
    EnterCriticalSection(&g_lazy_mutex);
    if (!(__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_TCP)) {
        set_module_status(NL_LAZY_MODULE_TCP, NL_LAZY_STATUS_LOADING);
        __atomic_fetch_or(&g_loaded_modules, (unsigned char)(NL_LAZY_MODULE_TCP), __ATOMIC_ACQ_REL);
        set_module_status(NL_LAZY_MODULE_TCP, NL_LAZY_STATUS_LOADED);
    }
    LeaveCriticalSection(&g_lazy_mutex);
}

static void load_udp_module(void) {
    if (__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_UDP) return;
    
    ensure_mutex();
    EnterCriticalSection(&g_lazy_mutex);
    if (!(__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_UDP)) {
        set_module_status(NL_LAZY_MODULE_UDP, NL_LAZY_STATUS_LOADING);
        __atomic_fetch_or(&g_loaded_modules, (unsigned char)(NL_LAZY_MODULE_UDP), __ATOMIC_ACQ_REL);
        set_module_status(NL_LAZY_MODULE_UDP, NL_LAZY_STATUS_LOADED);
    }
    LeaveCriticalSection(&g_lazy_mutex);
}

static void load_toml_module(void) {
    if (__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_TOML) return;
    
    ensure_mutex();
    EnterCriticalSection(&g_lazy_mutex);
    if (!(__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_TOML)) {
        set_module_status(NL_LAZY_MODULE_TOML, NL_LAZY_STATUS_LOADING);
        __atomic_fetch_or(&g_loaded_modules, (unsigned char)(NL_LAZY_MODULE_TOML), __ATOMIC_ACQ_REL);
        set_module_status(NL_LAZY_MODULE_TOML, NL_LAZY_STATUS_LOADED);
    }
    LeaveCriticalSection(&g_lazy_mutex);
}

static void load_json_module(void) {
    if (__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_JSON) return;
    
    ensure_mutex();
    EnterCriticalSection(&g_lazy_mutex);
    if (!(__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_JSON)) {
        set_module_status(NL_LAZY_MODULE_JSON, NL_LAZY_STATUS_LOADING);
        __atomic_fetch_or(&g_loaded_modules, (unsigned char)(NL_LAZY_MODULE_JSON), __ATOMIC_ACQ_REL);
        set_module_status(NL_LAZY_MODULE_JSON, NL_LAZY_STATUS_LOADED);
    }
    LeaveCriticalSection(&g_lazy_mutex);
}

static void load_sysinfo_module(void) {
    if (__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_SYSINFO) return;
    
    ensure_mutex();
    EnterCriticalSection(&g_lazy_mutex);
    if (!(__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & NL_LAZY_MODULE_SYSINFO)) {
        set_module_status(NL_LAZY_MODULE_SYSINFO, NL_LAZY_STATUS_LOADING);
        __atomic_fetch_or(&g_loaded_modules, (unsigned char)(NL_LAZY_MODULE_SYSINFO), __ATOMIC_ACQ_REL);
        set_module_status(NL_LAZY_MODULE_SYSINFO, NL_LAZY_STATUS_LOADED);
    }
    LeaveCriticalSection(&g_lazy_mutex);
}

static void unload_module(nl_lazy_module_t module) {
    ensure_mutex();
    EnterCriticalSection(&g_lazy_mutex);
    set_module_status(module, NL_LAZY_STATUS_STOPPING);
    __atomic_fetch_and(&g_loaded_modules, (unsigned char)~module, __ATOMIC_ACQ_REL);
    set_module_status(module, NL_LAZY_STATUS_STOPPED);
    LeaveCriticalSection(&g_lazy_mutex);
}

NL_API void nl_lazy_enable(int enable) {
    ensure_mutex();
    EnterCriticalSection(&g_lazy_mutex);
    __atomic_store_n(&g_lazy_enabled, enable, __ATOMIC_RELEASE);
    LeaveCriticalSection(&g_lazy_mutex);
}

NL_API void nl_lazy_enable_module(nl_lazy_module_t module) {
    ensure_mutex();
    EnterCriticalSection(&g_lazy_mutex);
    __atomic_fetch_or(&g_enabled_modules, (unsigned char)module, __ATOMIC_ACQ_REL);
    LeaveCriticalSection(&g_lazy_mutex);
}

NL_API void nl_lazy_disable_module(nl_lazy_module_t module) {
    ensure_mutex();
    EnterCriticalSection(&g_lazy_mutex);
    __atomic_fetch_and(&g_enabled_modules, (unsigned char)~module, __ATOMIC_ACQ_REL);
    LeaveCriticalSection(&g_lazy_mutex);
}

NL_API int nl_lazy_is_enabled(nl_lazy_module_t module) {
    return (__atomic_load_n(&g_enabled_modules, __ATOMIC_ACQUIRE) & module) != 0;
}

NL_API void nl_lazy_clear_all_cache(void) {
    ensure_mutex();
    EnterCriticalSection(&g_lazy_mutex);
    __atomic_store_n(&g_loaded_modules, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < 8; i++)
        __atomic_store_n(&g_module_status[i], 0, __ATOMIC_RELEASE);
    LeaveCriticalSection(&g_lazy_mutex);
    
    nl_sys_info_clear_cache();
}

NL_API void nl_lazy_preload_module(nl_lazy_module_t module) {
    if (!__atomic_load_n(&g_lazy_enabled, __ATOMIC_ACQUIRE)) return;
    
    if (module & NL_LAZY_MODULE_HTTP) load_http_module();
    if (module & NL_LAZY_MODULE_WEBSOCKET) load_websocket_module();
    if (module & NL_LAZY_MODULE_TCP) load_tcp_module();
    if (module & NL_LAZY_MODULE_UDP) load_udp_module();
    if (module & NL_LAZY_MODULE_TOML) load_toml_module();
    if (module & NL_LAZY_MODULE_JSON) load_json_module();
    if (module & NL_LAZY_MODULE_SYSINFO) load_sysinfo_module();
}

NL_API void nl_lazy_stop_module(nl_lazy_module_t module) {
    if (module & NL_LAZY_MODULE_HTTP) unload_module(NL_LAZY_MODULE_HTTP);
    if (module & NL_LAZY_MODULE_WEBSOCKET) unload_module(NL_LAZY_MODULE_WEBSOCKET);
    if (module & NL_LAZY_MODULE_TCP) unload_module(NL_LAZY_MODULE_TCP);
    if (module & NL_LAZY_MODULE_UDP) unload_module(NL_LAZY_MODULE_UDP);
    if (module & NL_LAZY_MODULE_TOML) unload_module(NL_LAZY_MODULE_TOML);
    if (module & NL_LAZY_MODULE_JSON) unload_module(NL_LAZY_MODULE_JSON);
    if (module & NL_LAZY_MODULE_SYSINFO) {
        unload_module(NL_LAZY_MODULE_SYSINFO);
        nl_sys_info_clear_cache();
    }
}

NL_API nl_lazy_status_t nl_lazy_get_module_status(nl_lazy_module_t module) {
    return get_module_status(module);
}

NL_API int nl_lazy_is_module_loaded(nl_lazy_module_t module) {
    return (__atomic_load_n(&g_loaded_modules, __ATOMIC_ACQUIRE) & module) != 0;
}

NL_API int nl_lazy_set_thread_count(int count) {
    if (count < 1 || count > 256) return -1;
    ensure_mutex();
    EnterCriticalSection(&g_lazy_mutex);
    __atomic_store_n(&g_thread_count, count, __ATOMIC_RELEASE);
    LeaveCriticalSection(&g_lazy_mutex);
    return 0;
}

NL_API int nl_lazy_get_thread_count(void) {
    return __atomic_load_n(&g_thread_count, __ATOMIC_ACQUIRE);
}

void nl_lazy_ensure_module(nl_lazy_module_t module) {
    if (!__atomic_load_n(&g_lazy_enabled, __ATOMIC_ACQUIRE)) return;
    
    nl_lazy_preload_module(module);
}

#endif
