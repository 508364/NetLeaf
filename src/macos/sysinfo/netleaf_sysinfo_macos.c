#if defined(_WIN32)
#define NL_EXPORTS
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/utsname.h>
#include <sys/sysctl.h>

#include "netleaf.h"

#include <pthread.h>
static nl_ram_unit_t ram_unit = NL_RAM_UNIT_DECIMAL;
static pthread_mutex_t info_lock = PTHREAD_MUTEX_INITIALIZER;
#define SYS_LOCK() pthread_mutex_lock(&info_lock)
#define SYS_UNLOCK() pthread_mutex_unlock(&info_lock)
#include "common/nl_sysinfo_cache.inc.c"

static void collect_sys_info(nl_sys_snapshot* out) {
    struct utsname uts;
    if (uname(&uts) == 0) {
        snprintf(out->os_name, sizeof(out->os_name), "%s %s", uts.sysname, uts.release);
        snprintf(out->architecture, sizeof(out->architecture), "%s", uts.machine);
    } else {
        snprintf(out->os_name, sizeof(out->os_name), "Darwin");
        snprintf(out->architecture, sizeof(out->architecture), "unknown");
    }

    // macOS 使用 sysctl 获取 CPU 信息
    size_t cpu_brand_len = sizeof(out->cpu_model) - 1;
    if (sysctlbyname("machdep.cpu.brand_string", out->cpu_model, &cpu_brand_len, NULL, 0) != 0) {
        // 备用方案：获取 CPU 类型
        int cpu_type;
        size_t cpu_type_len = sizeof(cpu_type);
        if (sysctlbyname("hw.cputype", &cpu_type, &cpu_type_len, NULL, 0) == 0) {
            if (sysctlbyname("hw.cpu_subtype", &cpu_type, &cpu_type_len, NULL, 0) == 0) {
                snprintf(out->cpu_model, sizeof(out->cpu_model), "Apple Silicon");
            } else {
                snprintf(out->cpu_model, sizeof(out->cpu_model), "Unknown CPU");
            }
        } else {
            snprintf(out->cpu_model, sizeof(out->cpu_model), "unknown");
        }
    }

    // macOS 使用 sysctl 获取总内存
    uint64_t mem_size;
    size_t mem_size_len = sizeof(mem_size);
    if (sysctlbyname("hw.memsize", &mem_size, &mem_size_len, NULL, 0) == 0) {
        out->total_ram = (int64_t)mem_size;
    } else {
        out->total_ram = 0;
    }

    // 获取 macOS 版本信息
    char os_version[64] = {0};
    size_t os_version_len = sizeof(os_version);
    if (sysctlbyname("kern.osproductversion", &os_version, &os_version_len, NULL, 0) == 0) {
        snprintf(out->runtime_version, sizeof(out->runtime_version), "macOS %.57s", os_version);
    } else {
        snprintf(out->runtime_version, sizeof(out->runtime_version), "macOS");
    }
}
