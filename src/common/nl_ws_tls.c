/*
 * nl_ws_tls.c - WebSocket over TLS 的 TLS 传输桥（运行时经 https 扩展）
 *
 * 职责边界（修正后）：
 *   - core：WebSocket 协议（升级握手、帧解析/构造、会话循环）；
 *   - netleaf_https 扩展：辅助 tls2/tls3 把 core 的 HTTP/WS 变成 HTTPS/WSS，
 *     对外提供 TLS 会话（wrap/accept/read/write/free）；
 *   - 本模块（core 内部）：只在运行时通过扩展系统查找 https 扩展导出的
 *     TLS 会话函数，为 core 独立 WS 服务端提供 WSS 所需的 accept/read/write。
 *
 * core 不再自行 dlopen tls2/tls3，也不直接依赖 TLS 扩展库（避免共享库
 * 循环依赖）；未加载 https 扩展时 nl_ws_tls_load() 失败，WS 保持明文。
 *
 * 证书 / 私钥路径一律由调用方传入（PEM 文件路径），本模块不硬编码密钥。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "common/nl_ws_tls.h"
#include "../include/netleaf.h"   /* nl_log */

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

/* 扩展系统查询（netleaf_module.c 导出；避免公共头互相包含） */
extern int   nl_extension_is_loaded(const char* library_id);
extern int   nl_extension_auto_load(void);
extern void* nl_extension_get_func_by_id(const char* ext_id, const char* func_name);

/* https 扩展导出的 TLS 会话函数（见 src/http/netleaf_https_session.h） */
typedef void* (*ws_tls_accept_fn)(int sock, const char* cert_file,
                                  const char* key_file, const char** out_alpn);
typedef int   (*ws_tls_read_fn)(void* conn, void* buf, int len);
typedef int   (*ws_tls_write_fn)(void* conn, const void* buf, int len);
typedef void  (*ws_tls_free_fn)(void* conn);

static struct {
    ws_tls_accept_fn accept;
    ws_tls_read_fn   read;
    ws_tls_write_fn  write;
    ws_tls_free_fn   free_conn;
} g_https_tls;

static int g_ws_tls_lock = 0;
static int g_ws_tls_ready = 0;
static int g_ws_tls_warned = 0;

struct nl_ws_tls_conn {
    void* ctx;      /* https 扩展的 TLS 会话句柄 */
};

static void ws_tls_lock(void) {
    while (__atomic_exchange_n(&g_ws_tls_lock, 1, __ATOMIC_ACQUIRE)) { }
}

static void ws_tls_unlock(void) {
    __atomic_store_n(&g_ws_tls_lock, 0, __ATOMIC_RELEASE);
}

static void* ws_tls_ext_fn(const char* name) {
    return nl_extension_get_func_by_id("https", name);
}

/* 进程内一次性探测 https 扩展的 TLS 会话契约（幂等、线程安全）。
 * 返回 0=可用，-1=不可用（https 扩展未加载或符号不全）。 */
int nl_ws_tls_load(void) {
    if (__atomic_load_n(&g_ws_tls_ready, __ATOMIC_ACQUIRE)) return 0;
    ws_tls_lock();
    if (!__atomic_load_n(&g_ws_tls_ready, __ATOMIC_ACQUIRE)) {
        if (!nl_extension_is_loaded("https")) (void)nl_extension_auto_load();
        union { void* v; ws_tls_accept_fn f; } ua;
        union { void* v; ws_tls_read_fn   f; } ur;
        union { void* v; ws_tls_write_fn  f; } uw;
        union { void* v; ws_tls_free_fn   f; } uf;
        ua.v = ws_tls_ext_fn("nlh_tls_conn_accept");
        ur.v = ws_tls_ext_fn("nlh_tls_conn_read");
        uw.v = ws_tls_ext_fn("nlh_tls_conn_write");
        uf.v = ws_tls_ext_fn("nlh_tls_conn_free");
        if (ua.f && ur.f && uw.f && uf.f) {
            g_https_tls.accept    = ua.f;
            g_https_tls.read      = ur.f;
            g_https_tls.write     = uw.f;
            g_https_tls.free_conn = uf.f;
            __atomic_store_n(&g_ws_tls_ready, 1, __ATOMIC_RELEASE);
        }
    }
    int ok = __atomic_load_n(&g_ws_tls_ready, __ATOMIC_ACQUIRE);
    ws_tls_unlock();
    if (!ok && __atomic_exchange_n(&g_ws_tls_warned, 1, __ATOMIC_ACQ_REL) == 0) {
        nl_log(NL_LOG_WARN,
               "wss: https extension TLS contract unavailable "
               "(netleaf_https / tls2 or tls3 not loaded)");
    }
    return ok ? 0 : -1;
}

nl_ws_tls_conn_t* nl_ws_tls_accept(uintptr_t sock,
                                   const char* cert_file,
                                   const char* key_file) {
    if (nl_ws_tls_load() != 0) return NULL;
    if (!cert_file || !key_file) return NULL;

    void* ctx = g_https_tls.accept((int)sock, cert_file, key_file, NULL);
    if (!ctx) return NULL;

    nl_ws_tls_conn_t* conn = (nl_ws_tls_conn_t*)calloc(1, sizeof(*conn));
    if (!conn) {
        g_https_tls.free_conn(ctx);
        return NULL;
    }
    conn->ctx = ctx;
    return conn;
}

void nl_ws_tls_release(nl_ws_tls_conn_t* conn) {
    if (!conn) return;
    if (conn->ctx && g_https_tls.free_conn) g_https_tls.free_conn(conn->ctx);
    free(conn);
}

/* 统一 IO：conn == NULL 走明文（与未 enable TLS 完全一致） */

int nl_ws_io_recv(nl_ws_tls_conn_t* conn, uintptr_t sock, void* buf, int len) {
    if (conn) return g_https_tls.read(conn->ctx, buf, len);
#ifdef _WIN32
    return recv((SOCKET)sock, (char*)buf, len, 0);
#else
    return (int)recv((int)sock, buf, (size_t)len, 0);
#endif
}

int nl_ws_io_send(nl_ws_tls_conn_t* conn, uintptr_t sock, const void* buf, int len) {
    if (conn) {
        /* mbedTLS 单次写约 16KB 上限：必须循环发完，否则对端收到截断帧 */
        int off = 0;
        while (off < len) {
            int n = g_https_tls.write(conn->ctx, (const char*)buf + off,
                                      len - off);
            if (n <= 0) return n;       /* 失败 / 对端关闭：交上层按断开处理 */
            off += n;
        }
        return off;
    }
#ifdef _WIN32
    return send((SOCKET)sock, (const char*)buf, len, 0);
#else
    return (int)send((int)sock, buf, (size_t)len, 0);
#endif
}
