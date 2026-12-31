/* Lazy 只记录模块状态，不在这里执行动态库加载。所有平台共享静态初始化，
 * 无需在首次并发调用时构造锁。低 8 位为已加载位，次 8 位为已停止位。 */
#include "netleaf.h"

#define LAZY_KNOWN (NL_LAZY_MODULE_HTTP | NL_LAZY_MODULE_WEBSOCKET | NL_LAZY_MODULE_TCP | \
                    NL_LAZY_MODULE_UDP | NL_LAZY_MODULE_TOML | NL_LAZY_MODULE_JSON | NL_LAZY_MODULE_SYSINFO)
#define LAZY_ON (1u << 16)
static unsigned state = LAZY_ON;
static unsigned enabled = NL_LAZY_MODULE_ALL;
static int threads = 4;

NL_API void nl_lazy_enable(int enable) {
    if (enable) __atomic_fetch_or(&state, LAZY_ON, __ATOMIC_ACQ_REL);
    else __atomic_fetch_and(&state, ~LAZY_ON, __ATOMIC_ACQ_REL);
}

NL_API void nl_lazy_enable_module(nl_lazy_module_t module) {
    __atomic_fetch_or(&enabled, (unsigned)module, __ATOMIC_ACQ_REL);
}

NL_API void nl_lazy_disable_module(nl_lazy_module_t module) {
    __atomic_fetch_and(&enabled, ~(unsigned)module, __ATOMIC_ACQ_REL);
}

NL_API int nl_lazy_is_enabled(nl_lazy_module_t module) {
    return (__atomic_load_n(&enabled, __ATOMIC_ACQUIRE) & module) != 0;
}

/* 批量转换一次发布；CAS 失败说明其他写入已推进，重算时保留其余模块位。 */
static void transition(nl_lazy_module_t module, int load) {
    unsigned mask = module & LAZY_KNOWN;
    unsigned old = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    for (;;) {
        if (load && !(old & LAZY_ON)) return;
        unsigned next = (old & ~(mask | (mask << 8))) | (load ? mask : mask << 8);
        if (old == next || __atomic_compare_exchange_n(&state, &old, next, 0,
                                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    }
}

NL_API void nl_lazy_preload_module(nl_lazy_module_t module) {
    transition(module, 1);
}

void nl_lazy_ensure_module(nl_lazy_module_t module) {
    nl_lazy_preload_module(module);
}

NL_API void nl_lazy_stop_module(nl_lazy_module_t module) {
    transition(module, 0);
    if (module & NL_LAZY_MODULE_SYSINFO) nl_sys_info_clear_cache();
}

NL_API void nl_lazy_clear_all_cache(void) {
    __atomic_fetch_and(&state, LAZY_ON, __ATOMIC_ACQ_REL);
    nl_sys_info_clear_cache();
}

NL_API nl_lazy_status_t nl_lazy_get_module_status(nl_lazy_module_t module) {
    /* 保持既有组合掩码查询规则：返回最低有效位的状态。 */
    unsigned bit = (unsigned)module & (0u - (unsigned)module);
    unsigned value = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    if (value & bit) return NL_LAZY_STATUS_LOADED;
    if (value & (bit << 8)) return NL_LAZY_STATUS_STOPPED;
    return NL_LAZY_STATUS_UNLOADED;
}

NL_API int nl_lazy_is_module_loaded(nl_lazy_module_t module) {
    return (__atomic_load_n(&state, __ATOMIC_ACQUIRE) & module) != 0;
}

NL_API int nl_lazy_set_thread_count(int count) {
    if (count < 1 || count > 256) return -1;
    __atomic_store_n(&threads, count, __ATOMIC_RELEASE);
    return 0;
}

NL_API int nl_lazy_get_thread_count(void) {
    return __atomic_load_n(&threads, __ATOMIC_ACQUIRE);
}
