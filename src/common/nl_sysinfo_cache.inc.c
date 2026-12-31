/* 系统信息由平台采集。共享快照只在冷路径的锁内读写，已返回的指针不指向
 * 共享缓冲。清理只推进代号；若采集过程中又被清理，则下一次查询重新采集。 */
typedef struct {
    char os_name[256];
    char architecture[64];
    char cpu_model[256];
    char runtime_version[64];
    int64_t total_ram;
    uint64_t generation;
} nl_sys_snapshot;

static void collect_sys_info(nl_sys_snapshot* out);
static nl_sys_snapshot shared_info;
static uint64_t requested_generation = 1;
static uint64_t published_generation;
#ifdef _MSC_VER
static __declspec(thread) nl_sys_snapshot local_info;
#else
static __thread nl_sys_snapshot local_info;
#endif

static const nl_sys_snapshot* sys_snapshot(void) {
    uint64_t gen = __atomic_load_n(&requested_generation, __ATOMIC_ACQUIRE);
    if (local_info.generation == gen) return &local_info;
    SYS_LOCK();
    gen = __atomic_load_n(&requested_generation, __ATOMIC_ACQUIRE);
    if (shared_info.generation != gen) {
        memset(&shared_info, 0, sizeof(shared_info));
        collect_sys_info(&shared_info);
        if (!shared_info.cpu_model[0]) strcpy(shared_info.cpu_model, "unknown");
        shared_info.generation = gen;
        __atomic_store_n(&published_generation, gen, __ATOMIC_RELEASE);
    }
    local_info = shared_info;
    SYS_UNLOCK();
    return &local_info;
}

NL_API void nl_sys_info_clear_cache(void) {
    __atomic_fetch_add(&requested_generation, 1, __ATOMIC_ACQ_REL);
}

NL_API int nl_sys_info_is_loaded(void) {
    uint64_t ready = __atomic_load_n(&published_generation, __ATOMIC_ACQUIRE);
    return ready == __atomic_load_n(&requested_generation, __ATOMIC_ACQUIRE);
}

NL_API void nl_sys_info_set_ram_unit(nl_ram_unit_t unit) {
    __atomic_store_n(&ram_unit, unit, __ATOMIC_RELEASE);
}

NL_API nl_ram_unit_t nl_sys_info_get_ram_unit(void) {
    return __atomic_load_n(&ram_unit, __ATOMIC_ACQUIRE);
}

NL_API const char* nl_sys_info_get_os_name(void) { return sys_snapshot()->os_name; }
NL_API const char* nl_sys_info_get_architecture(void) { return sys_snapshot()->architecture; }
NL_API const char* nl_sys_info_get_cpu_model(void) { return sys_snapshot()->cpu_model; }
NL_API const char* nl_sys_info_get_runtime_version(void) { return sys_snapshot()->runtime_version; }
NL_API int64_t nl_sys_info_get_total_ram(void) { return sys_snapshot()->total_ram; }
