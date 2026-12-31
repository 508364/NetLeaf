#ifndef NETLEAF_IPC_H
#define NETLEAF_IPC_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>
#include "netleaf_module.h"

// DLL export/import macros
#ifdef _WIN32
    #ifdef NL_IPC_EXPORTS
        #define NL_IPC_API __declspec(dllexport)
    #elif defined(NL_IPC_STATIC)
        #define NL_IPC_API
    #else
        #define NL_IPC_API __declspec(dllimport)
    #endif
#else
    #define NL_IPC_API
#endif

#define NL_IPC_VERSION "3.1.0"
#define NL_IPC_VERSION_MAJOR 3
#define NL_IPC_VERSION_MINOR 1
#define NL_IPC_VERSION_PATCH 0

// =========================================
// Module Information
// =========================================

// IPC module capabilities
#define NL_IPC_CAPABILITIES \
    (NL_CAP_SERVER | NL_CAP_CLIENT | NL_CAP_THREAD_SAFE | \
     NL_CAP_PLATFORM_WIN | NL_CAP_PLATFORM_LINUX | NL_CAP_PLATFORM_MACOS)

// IPC module info structure (defined in implementation)
NL_IPC_API nl_module_info_t* nl_ipc_get_module_info(void);

// IPC extension entry point (for dynamic loading)
NL_IPC_API nl_extension_info_t* nl_ipc_get_extension_info(void);

// Check if IPC is available on current platform
NL_IPC_API int nl_ipc_is_available(void);

// Get IPC version string
NL_IPC_API const char* nl_ipc_version(void);

// =========================================
// IPC Server/Client API
// =========================================

// IPC opaque types
typedef struct nl_ipc nl_ipc_t;
typedef struct nl_ipc_conn nl_ipc_conn_t;

NL_IPC_API nl_ipc_t* nl_ipc_create(const char* endpoint);
NL_IPC_API void nl_ipc_destroy(nl_ipc_t* ipc);
NL_IPC_API int nl_ipc_listen(nl_ipc_t* ipc);

NL_IPC_API int nl_ipc_accept(nl_ipc_t* ipc, void** conn);

/* 带超时的 accept（POSIX 用统一 fd 等待；Windows 用 overlapped ConnectNamedPipe）。
 * timeout_ms < 0 表示阻塞等待；0 表示非阻塞探测。
 * 返回 0 成功，-1 失败或超时无连接。 */
NL_IPC_API int nl_ipc_accept_timeout(nl_ipc_t* ipc, void** conn, int timeout_ms);
NL_IPC_API int nl_ipc_connect(nl_ipc_t* ipc, void** conn);

/* 带超时的 connect（POSIX：非阻塞 connect + 等待可写 + SO_ERROR；
 * Windows：WaitNamedPipe/CreateFile 限时重试）。
 * POSIX：timeout_ms < 0 使用普通阻塞连接，0 立即判断，正数为毫秒预算。
 * 返回 0 成功、-1 失败或超时。 */
NL_IPC_API int nl_ipc_connect_timeout(nl_ipc_t* ipc, void** conn, int timeout_ms);

NL_IPC_API int nl_ipc_send(void* conn, const void* data, size_t len);
NL_IPC_API int nl_ipc_recv(void* conn, void* buf, size_t buf_len, size_t* out_len);

/* 带超时的收发（POSIX 用统一等待接口；Windows 用 overlapped ReadFile/WriteFile）。
 * 返回 0 成功；-1 失败或超时；recv 对端关闭时返回 0 且 *out_len=0。 */
NL_IPC_API int nl_ipc_send_timeout(void* conn, const void* data, size_t len, int timeout_ms);
NL_IPC_API int nl_ipc_recv_timeout(void* conn, void* buf, size_t buf_len, size_t* out_len, int timeout_ms);
NL_IPC_API int nl_ipc_close(void* conn);

/* 立即关闭连接（不走阻塞式刷新；Windows 命名管道跳过 FlushFileBuffers，
 * 未读出的剩余数据可能被丢弃；Linux/macOS 与 nl_ipc_close 等价）。
 * 用于服务停止/错误清理等不需要等待对端读取的路径。 */
NL_IPC_API int nl_ipc_close_nowait(void* conn);

#ifdef __cplusplus
}
#endif

#endif // NETLEAF_IPC_H
