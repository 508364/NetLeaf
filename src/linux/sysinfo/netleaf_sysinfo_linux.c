#ifdef _WIN32
    #define NL_EXPORTS
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/utsname.h>
#include <sys/sysinfo.h>

#include "netleaf.h"
#include "common/netleaf_sysinfo_version.h"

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
        snprintf(out->os_name, sizeof(out->os_name), "Linux");
        snprintf(out->architecture, sizeof(out->architecture), "unknown");
    }

    FILE* cpuinfo = fopen("/proc/cpuinfo", "r");
    if (cpuinfo) {
        char line[256];
        while (fgets(line, sizeof(line), cpuinfo)) {
            if (strncmp(line, "model name", 10) == 0) {
                char* colon = strchr(line, ':');
                if (colon) {
                    const char* value = colon + 1;
                    value += strspn(value, " \t");
                    size_t len = strcspn(value, "\r\n");
                    if (!len) continue;
                    memcpy(out->cpu_model, value, len); /* line 与目标同为 256 字节，已清零 */
                    break;
                }
            }
        }
        fclose(cpuinfo);
    } else {
        snprintf(out->cpu_model, sizeof(out->cpu_model), "unknown");
    }

    struct sysinfo info;
    if (sysinfo(&info) == 0) {
        out->total_ram = (int64_t)info.totalram * info.mem_unit;
    } else {
        out->total_ram = 0;
    }

    /* C 运行库版本串由平台后端提供（glibc/Bionic 分支已拆到独立文件） */
    nl_sysinfo_format_runtime(out->runtime_version, sizeof(out->runtime_version));
}
