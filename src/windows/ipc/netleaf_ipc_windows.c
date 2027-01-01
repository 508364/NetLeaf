#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include "netleaf_ipc.h"
#include "netleaf_ipc_internal.h"

NL_IPC_API nl_ipc_t* nl_ipc_create(const char* endpoint) {
    if (!endpoint) return NULL;

    // 超长报错而非静默截断（截断会得到错误的管道名），与 Linux/macOS 一致
    if (strlen(endpoint) >= sizeof(((nl_ipc_t*)0)->endpoint)) return NULL;

    nl_ipc_t* ipc = (nl_ipc_t*)calloc(1, sizeof(nl_ipc_t));
    if (!ipc) return NULL;

    memcpy(ipc->endpoint, endpoint, strlen(endpoint) + 1);
    ipc->pipe_handle = INVALID_HANDLE_VALUE;
    __atomic_store_n(&ipc->listening, 0, __ATOMIC_RELEASE);

    return ipc;
}

NL_IPC_API void nl_ipc_destroy(nl_ipc_t* ipc) {
    if (!ipc) return;

    if (ipc->pipe_handle != INVALID_HANDLE_VALUE) {
        /* 停止/销毁路径不能阻塞：跳过 FlushFileBuffers（对端不读时可能卡住），
         * 与 nl_ipc_close_nowait 同策略，CancelIoEx 取消在途连接后断开并关闭。 */
        CancelIoEx(ipc->pipe_handle, NULL);
        DisconnectNamedPipe(ipc->pipe_handle);
        CloseHandle(ipc->pipe_handle);
    }
    free(ipc);
}

#define NL_IPC_PIPE_BUFFER 65536

// 创建命名管道实例：采用字节模式，保证与 Unix socket 相同的“原始字节流”
// 语义（消息模式会受 4KB/64KB 消息上限约束，无法承载大请求体）。
// 使用 FILE_FLAG_OVERLAPPED，使 accept/send/recv 都能按超时等待并可取消。
static HANDLE create_pipe_instance(const char* endpoint) {
    return CreateNamedPipe(
        endpoint,
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        PIPE_UNLIMITED_INSTANCES,
        NL_IPC_PIPE_BUFFER, NL_IPC_PIPE_BUFFER, 0, NULL
    );
}

/* 等待 overlapped 操作：1=完成，0=超时（已尝试取消），-1=错误。
 * 超时后若操作实际已完成（竞争窗口），按成功处理并回填字节数。 */
static int pipe_wait_ov(HANDLE h, OVERLAPPED* ov, DWORD wait_ms,
                        DWORD* bytes_out, DWORD* err_out) {
    DWORD w = WaitForSingleObject(ov->hEvent, wait_ms);
    if (w == WAIT_TIMEOUT) {
        CancelIoEx(h, ov);
        DWORD n = 0;
        if (GetOverlappedResult(h, ov, &n, TRUE)) {
            if (bytes_out) *bytes_out = n;
            return 1;
        }
        if (err_out) *err_out = ERROR_OPERATION_ABORTED;
        return 0;
    }
    if (w != WAIT_OBJECT_0) {
        CancelIoEx(h, ov);
        if (err_out) *err_out = GetLastError();
        return -1;
    }
    DWORD n = 0;
    if (!GetOverlappedResult(h, ov, &n, FALSE)) {
        if (err_out) *err_out = GetLastError();
        return -1;
    }
    if (bytes_out) *bytes_out = n;
    return 1;
}

/* 服务端等待客户端连接：0=已连接，-2=超时，-1=错误。
 * timeout_ms < 0 表示无限等待；0 为非阻塞探测。 */
static int pipe_connect_server(HANDLE h, int timeout_ms) {
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) return -1;

    int rc = -1;
    BOOL ok = ConnectNamedPipe(h, &ov);
    if (ok) {
        rc = 0;
    } else {
        DWORD err = GetLastError();
        if (err == ERROR_PIPE_CONNECTED) {
            rc = 0;
        } else if (err == ERROR_IO_PENDING) {
            DWORD wait_ms = (timeout_ms < 0) ? INFINITE : (DWORD)timeout_ms;
            DWORD n = 0, e = 0;
            int wr = pipe_wait_ov(h, &ov, wait_ms, &n, &e);
            if (wr == 1) rc = 0;
            else if (wr == 0) rc = -2;
            else rc = -1;
        } else {
            rc = -1;
        }
    }
    CloseHandle(ov.hEvent);
    return rc;
}

/* 服务端/客户端管道写入：0=全部写出，-1=失败/超时。 */
static int pipe_write_timeout(HANDLE h, const void* data, size_t len, int timeout_ms) {
    const char* p = (const char*)data;
    size_t sent = 0;
    ULONGLONG deadline = 0;
    if (timeout_ms >= 0) deadline = GetTickCount64() + (ULONGLONG)timeout_ms;

    while (sent < len) {
        DWORD chunk = (DWORD)((len - sent) > 0x7FFFFFFFu ? 0x7FFFFFFFu : (len - sent));
        DWORD written = 0;
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ov.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
        if (!ov.hEvent) return -1;

        BOOL ok = WriteFile(h, p + sent, chunk, &written, &ov);
        if (!ok) {
            DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                CloseHandle(ov.hEvent);
                return -1;
            }
            DWORD wait_ms = INFINITE;
            if (timeout_ms >= 0) {
                ULONGLONG now = GetTickCount64();
                if (now >= deadline) {
                    CancelIoEx(h, &ov);
                    CloseHandle(ov.hEvent);
                    return -1;
                }
                wait_ms = (DWORD)(deadline - now);
            }
            DWORD n = 0, e = 0;
            int wr = pipe_wait_ov(h, &ov, wait_ms, &n, &e);
            CloseHandle(ov.hEvent);
            if (wr != 1) return -1;
            written = n;
        } else {
            CloseHandle(ov.hEvent);
        }
        if (written == 0) return -1;
        sent += written;
    }
    return 0;
}

/* 管道读取：0=成功（含对端关闭，*got=0），-1=失败/超时。 */
static int pipe_read_timeout(HANDLE h, void* buf, size_t buf_len,
                             DWORD* got, int timeout_ms) {
    DWORD read = 0;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) return -1;

    BOOL ok = ReadFile(h, buf, (DWORD)buf_len, &read, &ov);
    if (!ok) {
        DWORD err = GetLastError();
        if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED ||
            err == ERROR_NO_DATA) {
            CloseHandle(ov.hEvent);
            *got = 0;
            return 0;
        }
        if (err != ERROR_IO_PENDING) {
            CloseHandle(ov.hEvent);
            return -1;
        }
        DWORD wait_ms = (timeout_ms < 0) ? INFINITE : (DWORD)timeout_ms;
        DWORD n = 0, e = 0;
        int wr = pipe_wait_ov(h, &ov, wait_ms, &n, &e);
        CloseHandle(ov.hEvent);
        if (wr == 0) return -1;
        if (wr < 0) {
            if (e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED)
                *got = 0;
            else
                return -1;
            return 0;
        }
        read = n;
    } else {
        CloseHandle(ov.hEvent);
    }
    *got = read;
    return 0;
}

/* 客户端连接（含超时重试 ERROR_PIPE_BUSY）：0=成功，-1=失败/超时。 */
static int ipc_client_connect_timeout(nl_ipc_t* ipc, void** conn, int timeout_ms) {
    if (!ipc || !conn) return -1;
    ULONGLONG deadline = 0;
    if (timeout_ms >= 0) deadline = GetTickCount64() + (ULONGLONG)timeout_ms;

    for (;;) {
        DWORD wait = NMPWAIT_WAIT_FOREVER;
        if (timeout_ms >= 0) {
            ULONGLONG now = GetTickCount64();
            wait = (now >= deadline) ? 0 : (DWORD)(deadline - now);
        }
        if (!WaitNamedPipe(ipc->endpoint, wait)) return -1;

        HANDLE h = CreateFile(
            ipc->endpoint,
            GENERIC_READ | GENERIC_WRITE,
            0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL
        );
        if (h != INVALID_HANDLE_VALUE) {
            nl_ipc_conn_t* c = (nl_ipc_conn_t*)calloc(1, sizeof(nl_ipc_conn_t));
            if (!c) {
                CloseHandle(h);
                return -1;
            }
            c->pipe_handle = h;
            c->server_side = 0;
            *conn = c;
            return 0;
        }
        DWORD err = GetLastError();
        if (err == ERROR_PIPE_BUSY && timeout_ms > 0) {
            ULONGLONG now = GetTickCount64();
            if (now < deadline) continue;
        }
        return -1;
    }
}

/* 服务端 accept：timeout_ms < 0 无限等待，0 非阻塞，>0 限时。 */
static int ipc_server_accept(nl_ipc_t* ipc, void** conn, int timeout_ms) {
    if (!ipc || !conn) return -1;
    nl_ipc_conn_t* c = (nl_ipc_conn_t*)calloc(1, sizeof(nl_ipc_conn_t));
    if (!c) return -1;

    HANDLE h = ipc->pipe_handle;
    if (h == INVALID_HANDLE_VALUE) {
        free(c);
        return -1;
    }

    int rc = pipe_connect_server(h, timeout_ms);
    if (rc != 0) {
        /* 超时或错误：放弃当前等待实例，重建一个新实例供下一次 accept。
         * （超时与客户端连接存在竞争窗口，pipe_connect_server 已在取消后
         * 复核完成状态，真正连上的情况会走 rc==0 分支。） */
        CloseHandle(h);
        ipc->pipe_handle = create_pipe_instance(ipc->endpoint);
        free(c);
        return -1;
    }

    // 先创建下一个实例，保证后续 accept 不会因实例耗尽而失败
    ipc->pipe_handle = create_pipe_instance(ipc->endpoint);
    c->pipe_handle = h;
    c->server_side = 1;
    *conn = c;
    return 0;
}

NL_IPC_API int nl_ipc_listen(nl_ipc_t* ipc) {
    if (!ipc) return -1;
    if (__atomic_load_n(&ipc->listening, __ATOMIC_ACQUIRE)) return 0; // Already listening

    ipc->pipe_handle = create_pipe_instance(ipc->endpoint);
    if (ipc->pipe_handle == INVALID_HANDLE_VALUE) return -1;

    __atomic_store_n(&ipc->listening, 1, __ATOMIC_RELEASE);
    return 0;
}

NL_IPC_API int nl_ipc_connect(nl_ipc_t* ipc, void** conn) {
    return ipc_client_connect_timeout(ipc, conn, -1);
}

NL_IPC_API int nl_ipc_connect_timeout(nl_ipc_t* ipc, void** conn, int timeout_ms) {
    if (!ipc || !conn) return -1;
    if (timeout_ms <= 0) return nl_ipc_connect(ipc, conn);
    return ipc_client_connect_timeout(ipc, conn, timeout_ms);
}

NL_IPC_API int nl_ipc_accept(nl_ipc_t* ipc, void** conn) {
    if (!ipc || !conn) return -1;
    if (!__atomic_load_n(&ipc->listening, __ATOMIC_ACQUIRE)) return nl_ipc_connect(ipc, conn);
    return ipc_server_accept(ipc, conn, -1);
}

NL_IPC_API int nl_ipc_accept_timeout(nl_ipc_t* ipc, void** conn, int timeout_ms) {
    if (!ipc || !conn) return -1;
    if (!__atomic_load_n(&ipc->listening, __ATOMIC_ACQUIRE))
        return nl_ipc_connect_timeout(ipc, conn, timeout_ms);
    return ipc_server_accept(ipc, conn, timeout_ms);
}

NL_IPC_API int nl_ipc_send(void* conn, const void* data, size_t len) {
    if (!conn || !data || len == 0) return -1;
    nl_ipc_conn_t* c = (nl_ipc_conn_t*)conn;
    if (pipe_write_timeout(c->pipe_handle, data, len, -1) != 0) return -1;
    return (int)len;
}

NL_IPC_API int nl_ipc_send_timeout(void* conn, const void* data, size_t len, int timeout_ms) {
    if (!conn || !data || len == 0) return -1;
    nl_ipc_conn_t* c = (nl_ipc_conn_t*)conn;
    return pipe_write_timeout(c->pipe_handle, data, len, timeout_ms);
}

NL_IPC_API int nl_ipc_recv_timeout(void* conn, void* buf, size_t buf_len, size_t* out_len, int timeout_ms) {
    if (!conn || !buf) return -1;
    nl_ipc_conn_t* c = (nl_ipc_conn_t*)conn;
    DWORD got = 0;
    int rc = pipe_read_timeout(c->pipe_handle, buf, buf_len, &got, timeout_ms);
    if (rc != 0) return -1;
    if (out_len) *out_len = (size_t)got;
    return 0;
}

NL_IPC_API int nl_ipc_recv(void* conn, void* buf, size_t buf_len, size_t* out_len) {
    return nl_ipc_recv_timeout(conn, buf, buf_len, out_len, -1);
}

NL_IPC_API int nl_ipc_close(void* conn) {
    if (!conn) return -1;

    nl_ipc_conn_t* c = (nl_ipc_conn_t*)conn;
    if (c->pipe_handle != INVALID_HANDLE_VALUE) {
        CancelIoEx(c->pipe_handle, NULL);
        if (c->server_side) {
            // 仅服务端实例需要断开；客户端句柄调用 DisconnectNamedPipe 无效
            FlushFileBuffers(c->pipe_handle);
            DisconnectNamedPipe(c->pipe_handle);
        }
        CloseHandle(c->pipe_handle);
    }
    free(c);
    return 0;
}

NL_IPC_API int nl_ipc_close_nowait(void* conn) {
    if (!conn) return -1;

    nl_ipc_conn_t* c = (nl_ipc_conn_t*)conn;
    if (c->pipe_handle != INVALID_HANDLE_VALUE) {
        CancelIoEx(c->pipe_handle, NULL);
        if (c->server_side) {
            DisconnectNamedPipe(c->pipe_handle);
        }
        CloseHandle(c->pipe_handle);
    }
    free(c);
    return 0;
}
