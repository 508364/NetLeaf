#include "netleaf_ipc.h"
#include "netleaf_ipc_internal.h"
#include "netleaf_module.h"
#include "netleaf_ipc_lang.h"
#include "nl_util.h"
#include <string.h>
#include <ctype.h>

// Module state
/* TSan 同类修复（5l）：开关由配置线程写、业务线程读，改原子访问。 */
static int g_ipc_enabled = 0;
/* -1 表示"未显式设置"，此时按平台能力给出默认可用性 */
static int g_ipc_available = -1;

// Language (error code) registration for the IPC module
static int ipc_module_init(void) {
    NL_IPC_REGISTER_LANG();
    return 0;
}

// Module info structure
static nl_module_info_t g_ipc_module_info = {
    .type = NL_MODULE_IPC,
    .name = "ipc",
    .version = NL_IPC_VERSION,
    .capabilities = NL_CAP_SERVER | NL_CAP_CLIENT | NL_CAP_THREAD_SAFE |
                    NL_CAP_PLATFORM_WIN | NL_CAP_PLATFORM_LINUX | NL_CAP_PLATFORM_MACOS,
    .status = NL_MODULE_STATUS_UNINITIALIZED,
    .platform_windows = 1,
    .platform_linux = 1,
    .platform_macos = 1,
    .platform_android = 1,
    .init = ipc_module_init,
    .shutdown = NULL,
    .is_available = nl_ipc_is_available,
    .get_version = nl_ipc_version,
    .description = "Inter-process communication (Named Pipe/Unix Socket)",
    .author = "508364",
    .next = NULL
};

nl_module_info_t* nl_ipc_get_module_info(void) {
    return &g_ipc_module_info;
}

// Internal helper: case-insensitive string comparison (收敛至公共工具层 nl_util)
static int strncasecmp_custom(const char* s1, const char* s2, size_t n) {
    return nl_strncasecmp(s1, s2, n);
}

void nl_ipc_enable_ex(const char* enable_str) {
    if (!enable_str) return;
    const char* s = enable_str;
    if (strncasecmp_custom(s, "true", 4) == 0) {
        __atomic_store_n(&g_ipc_enabled, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ipc_available, 1, __ATOMIC_RELAXED);
    } else if (strncasecmp_custom(s, "false", 5) == 0) {
        __atomic_store_n(&g_ipc_enabled, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ipc_available, 0, __ATOMIC_RELAXED);
    } else if (strncasecmp_custom(s, "on", 2) == 0 || strncasecmp_custom(s, "yes", 3) == 0) {
        __atomic_store_n(&g_ipc_enabled, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ipc_available, 1, __ATOMIC_RELAXED);
    } else if (strncasecmp_custom(s, "off", 3) == 0 || strncasecmp_custom(s, "no", 2) == 0) {
        __atomic_store_n(&g_ipc_enabled, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ipc_available, 0, __ATOMIC_RELAXED);
    } else if (s[0] == '1') {
        __atomic_store_n(&g_ipc_enabled, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ipc_available, 1, __ATOMIC_RELAXED);
    } else if (s[0] == '0') {
        __atomic_store_n(&g_ipc_enabled, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ipc_available, 0, __ATOMIC_RELAXED);
    }
}

int nl_ipc_is_enabled(void) {
    return __atomic_load_n(&g_ipc_enabled, __ATOMIC_RELAXED);
}

void nl_ipc_enable(int enable) {
    __atomic_store_n(&g_ipc_enabled, enable ? 1 : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ipc_available, enable ? 1 : 0, __ATOMIC_RELAXED);
}

int nl_ipc_is_available(void) {
#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__) || defined(__ANDROID__)
    /* 默认可用（模块本就是平台自带实现）；仅当显式关闭时才返回 0 */
    int av = __atomic_load_n(&g_ipc_available, __ATOMIC_RELAXED);
    return av < 0 ? 1 : av;
#else
    return 0;
#endif
}

const char* nl_ipc_version(void) {
    return NL_IPC_VERSION;
}

// =========================================
// Extension Definition (for dynamic loading)
// =========================================

NL_EXTENSION_DEFINE(ipc, "IPC Communication", NL_IPC_VERSION, "508364",
    "Inter-process communication (Named Pipe/Unix Socket)",
    "Windows,Linux,macOS,Android",
    NL_CAP_SERVER | NL_CAP_CLIENT | NL_CAP_THREAD_SAFE,
    NULL, NULL, nl_ipc_is_available, nl_ipc_version);

nl_extension_info_t* nl_ipc_get_extension_info(void) {
    return &nl_extension_info_ipc;
}
