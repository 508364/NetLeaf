#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <winsock2.h>
#include <windows.h>

#include "netleaf_websocket.h"
#include "common/nl_ws_tls.h"   /* 第205轮 WSS：TLS 运行时后端（三平台共用） */
#include "common/nl_ws_frame.h" /* 第206轮去重：握手/帧纯逻辑公共层（三平台共用） */

#define MAX_CLIENTS 256
#define BUFFER_SIZE 16384

#if defined(_MSC_VER)
#pragma comment(lib, "ws2_32.lib")
#endif

typedef struct ws_client {
    SOCKET fd;
    int active;
    CRITICAL_SECTION mutex;
    struct ws_client* next;
} ws_client_t;

struct nl_websocket_server {
    SOCKET fd;
    int port;
    int running;
    HANDLE thread;
    ws_client_t* clients;
    CRITICAL_SECTION clients_mutex;

    nl_ws_connect_handler on_connect;
    nl_ws_message_handler on_message;
    nl_ws_close_handler on_close;
    void* user_data;

    /* 第205轮 WSS：TLS 配置（enable_tls 在 start 前设置；cert/key 为
     * 调用方传入的 PEM 文件路径拷贝，不硬编码任何密钥） */
    int tls_enabled;
    char* tls_cert_file;
    char* tls_key_file;
};

/* 第206轮去重：recv/send IO（含 TLS 接线）留平台侧；升级请求解析与 101
 * 响应构造走公共层 nl_ws_frame.c（纯内存，行为与原实现字节级一致）。 */
static int websocket_handshake(SOCKET client_fd, nl_ws_tls_conn_t* tls) {
    char buffer[BUFFER_SIZE];
    /* 升级请求可能被 TCP/TLS 分片（一次 recv 只拿到部分字节）：
     * 循环拼接到空行结束或缓冲上限，再做 101 响应解析。 */
    int bytes = 0;
    while (bytes < BUFFER_SIZE - 1) {
        int n = nl_ws_io_recv(tls, (uintptr_t)client_fd, buffer + bytes,
                              BUFFER_SIZE - 1 - bytes);
        if (n <= 0) break;
        bytes += n;
        buffer[bytes] = '\0';
        if (strstr(buffer, "\r\n\r\n") != NULL) break;
    }
    if (bytes <= 0) return -1;
    buffer[bytes] = '\0';

    char response[NL_WS_101_RESP_MAX];
    size_t response_len = 0;
    if (nl_ws_build_101_response(buffer, response, sizeof(response), &response_len) != 0)
        return -1;   /* 升级请求缺少 Upgrade: / Sec-WebSocket-Key: 字段 */

    if (nl_ws_io_send(tls, (uintptr_t)client_fd, response, (int)response_len) <= 0)
        return -1;   /* 101 响应写失败（TLS 或对端异常）按握手失败处理 */
    return 0;
}

typedef struct ws_thread_arg {
    nl_websocket_server_t* server;
    SOCKET client_fd;
} ws_thread_arg_t;

static DWORD WINAPI client_thread(LPVOID arg) {
    ws_thread_arg_t* targ = (ws_thread_arg_t*)arg;
    nl_websocket_server_t* server = targ->server;
    SOCKET client_fd = targ->client_fd;
    free(targ);

    /* 第205轮 WSS：enable TLS 时先完成服务端 TLS 握手（阻塞式），
     * 之后 HTTP 升级握手与 frame 读写全部走 TLS；失败关连接。 */
    nl_ws_tls_conn_t* tls = NULL;
    if (server->tls_enabled) {
        tls = nl_ws_tls_accept((uintptr_t)client_fd,
                               server->tls_cert_file, server->tls_key_file);
        if (!tls) {
            closesocket(client_fd);
            if (server->on_close) {
                server->on_close(server->user_data);
            }
            return 0;
        }
    }

    if (websocket_handshake(client_fd, tls) != 0) {
        nl_ws_tls_release(tls);
        closesocket(client_fd);
        if (server->on_close) {
            server->on_close(server->user_data);
        }
        return 0;
    }

    char buffer[BUFFER_SIZE];

    while (1) {
        int bytes = nl_ws_io_recv(tls, (uintptr_t)client_fd, buffer, BUFFER_SIZE - 1);
        if (bytes <= 0) break;

        char data[BUFFER_SIZE];
        size_t data_len;
        nl_ws_opcode_t opcode;

        if (nl_ws_parse_frame(buffer, (size_t)bytes, data, BUFFER_SIZE, &data_len, &opcode) == 0) {
            if (opcode == NL_WS_CLOSE) {
                char close_frame[2] = {0x88, 0x00};
                nl_ws_io_send(tls, (uintptr_t)client_fd, close_frame, 2);
                break;
            } else if (opcode == NL_WS_PING) {
                char pong_frame[10];
                size_t pong_len;
                nl_ws_build_frame("", 0, NL_WS_PONG, pong_frame, &pong_len);
                nl_ws_io_send(tls, (uintptr_t)client_fd, pong_frame, (int)pong_len);
            } else if (server->on_message && (opcode == NL_WS_TEXT || opcode == NL_WS_BINARY)) {
                server->on_message(data, data_len, opcode, server->user_data);
            }
        }
    }

    nl_ws_tls_release(tls);   /* 第205轮 WSS：关闭前释放 TLS ctx（明文时为 no-op） */
    closesocket(client_fd);
    if (server->on_close) {
        server->on_close(server->user_data);
    }
    return 0;
}

static DWORD WINAPI server_thread(LPVOID arg) {
    nl_websocket_server_t* server = (nl_websocket_server_t*)arg;
    
    while (__atomic_load_n(&server->running, __ATOMIC_RELAXED)) {
        struct sockaddr_in client_addr;
        int client_len = sizeof(client_addr);
        
        SOCKET client_fd = accept(server->fd, (struct sockaddr*)&client_addr, &client_len);
        
        if (client_fd != INVALID_SOCKET) {
            ws_thread_arg_t* targ = malloc(sizeof(ws_thread_arg_t));
            targ->server = server;
            targ->client_fd = client_fd;
            
            HANDLE thread = CreateThread(NULL, 0, client_thread, targ, 0, NULL);
            CloseHandle(thread);

            if (server->on_connect) {
                server->on_connect(server->user_data);
            }
        } else {
            // accept 失败（如 fd/socket 耗尽 EMFILE、被信号打断）时短暂退避，
            // 避免 tight loop 空转导致 CPU 100%
            Sleep(10);
        }
    }
    
    return 0;
}

nl_websocket_server_t* nl_ws_server_create(int port) {
    nl_websocket_server_t* server = calloc(1, sizeof(nl_websocket_server_t));
    if (!server) return NULL;
    
    server->fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server->fd == INVALID_SOCKET) {
        free(server);
        return NULL;
    }
    
    BOOL opt = TRUE;
    setsockopt(server->fd, SOL_SOCKET, SO_REUSEADDR, (char*)&opt, sizeof(opt));
    
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);
    
    if (bind(server->fd, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(server->fd);
        free(server);
        return NULL;
    }
    
    if (listen(server->fd, SOMAXCONN) == SOCKET_ERROR) {
        closesocket(server->fd);
        free(server);
        return NULL;
    }
    
    InitializeCriticalSection(&server->clients_mutex);
    server->port = port;
    return server;
}

void nl_ws_server_destroy(nl_websocket_server_t* server) {
    if (!server) return;

    if (server->fd != INVALID_SOCKET) closesocket(server->fd);
    /* 第205轮 WSS：释放 TLS 证书/私钥路径拷贝 */
    free(server->tls_cert_file);
    free(server->tls_key_file);
    DeleteCriticalSection(&server->clients_mutex);
    free(server);
}

int nl_ws_server_start(nl_websocket_server_t* server) {
    if (!server || __atomic_load_n(&server->running, __ATOMIC_RELAXED)) return -1;

    __atomic_store_n(&server->running, 1, __ATOMIC_RELAXED);
    server->thread = CreateThread(NULL, 0, server_thread, server, 0, NULL);
    return server->thread ? 0 : -1;
}

/* 第205轮 WSS：enable TLS（cert/key 为 PEM 文件路径，由调用方提供，不硬编码）。
 * 需在 start 前调用；返回 0=成功，-1=失败（参数非法 / 已在运行 /
 * TLS 后端库不可用）。未 enable 时行为与明文完全一致。 */
int nl_ws_server_enable_tls(nl_websocket_server_t* server,
                            const char* cert_file, const char* key_file) {
    if (!server || !cert_file || !key_file || __atomic_load_n(&server->running, __ATOMIC_RELAXED)) return -1;
    if (nl_ws_tls_load() != 0) return -1;   /* 运行时后端（tls3/tls2）不可用 */

    char* cert = strdup(cert_file);   /* _CRT_SECURE_NO_WARNINGS 已由构建定义 */
    char* key = strdup(key_file);
    if (!cert || !key) {
        free(cert);
        free(key);
        return -1;
    }
    free(server->tls_cert_file);
    free(server->tls_key_file);
    server->tls_cert_file = cert;
    server->tls_key_file = key;
    server->tls_enabled = 1;
    return 0;
}

void nl_ws_server_stop(nl_websocket_server_t* server) {
    if (!server || !__atomic_load_n(&server->running, __ATOMIC_RELAXED)) return;
    
    __atomic_store_n(&server->running, 0, __ATOMIC_RELAXED);
    closesocket(server->fd);
    server->fd = INVALID_SOCKET;
    if (server->thread) {
        WaitForSingleObject(server->thread, INFINITE);
        CloseHandle(server->thread);
    }
}

void nl_ws_server_set_on_connect(nl_websocket_server_t* server, nl_ws_connect_handler handler, void* user_data) {
    if (!server) return;
    server->on_connect = handler;
    server->user_data = user_data;
}

void nl_ws_server_set_on_message(nl_websocket_server_t* server, nl_ws_message_handler handler, void* user_data) {
    if (!server) return;
    server->on_message = handler;
    server->user_data = user_data;
}

void nl_ws_server_set_on_close(nl_websocket_server_t* server, nl_ws_close_handler handler, void* user_data) {
    if (!server) return;
    server->on_close = handler;
    server->user_data = user_data;
}

int nl_ws_server_broadcast(nl_websocket_server_t* server, const char* data, size_t len, nl_ws_opcode_t opcode) {
    if (!server) return -1;
    
    EnterCriticalSection(&server->clients_mutex);
    ws_client_t* client = server->clients;
    int count = 0;
    
    while (client) {
        if (client->active) {
            char frame[BUFFER_SIZE * 2];
            size_t frame_len;
            nl_ws_build_frame(data, len, opcode, frame, &frame_len);
            
            EnterCriticalSection(&client->mutex);
            send(client->fd, frame, (int)frame_len, 0);
            LeaveCriticalSection(&client->mutex);
            count++;
        }
        client = client->next;
    }
    
    LeaveCriticalSection(&server->clients_mutex);
    return count;
}

int nl_ws_server_send_text(nl_websocket_server_t* server, const char* data, size_t len) {
    return nl_ws_server_broadcast(server, data, len, NL_WS_TEXT);
}

int nl_ws_server_send_binary(nl_websocket_server_t* server, const void* data, size_t len) {
    return nl_ws_server_broadcast(server, (const char*)data, len, NL_WS_BINARY);
}

int nl_ws_server_send_ping(nl_websocket_server_t* server) {
    return nl_ws_server_broadcast(server, "", 0, NL_WS_PING);
}

int nl_ws_server_send_pong(nl_websocket_server_t* server, const char* data, size_t len) {
    return nl_ws_server_broadcast(server, data, len, NL_WS_PONG);
}
