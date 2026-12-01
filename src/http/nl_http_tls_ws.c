/*
 * nl_http_tls_ws.c — TLS 服务端 WSS 帧阶段公共实现（第206轮抽取）
 *
 * 从 netleaf_http_tls_{linux,macos,windows}.c 抽出的三份完全相同代码：
 * 升级判定、101 后帧会话、nlh_tls_ws_send。TLS 接线宏与平台文件
 * L29-55 一致（同目标同编译定义 NL_HTTPS_USE_TLS3，行为字节级不变）。
 */
/* 库自身实现文件：关闭原长名 deprecated 告警（约定见 netleaf_http.h L32-34） */
#define NL_HTTP_INTERNAL_BUILD

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* NL_HTTPS_ENABLE / NL_HTTPS_USE_TLS3 由 netleaf_https 目标编译定义提供
 * （与三平台 tls 文件同一目标同一宏环境）；netleaf_http.h 在 NL_HTTPS_ENABLE
 * 下自动 include netleaf_tls3.h/netleaf_tls2.h，TLS 类型与 API 随之可用。 */
#include "netleaf_http.h"

/* TLS 接线宏：与 netleaf_http_tls_{linux,macos,windows}.c L28-55 一字不差
 * （同目标同编译定义，保证调用的 TLS API 与平台文件完全一致） */
#if defined(NL_HTTPS_USE_TLS3)
#define NL_HTTPS_TLS_CTX       nl_tls3_ctx_t
#define NL_HTTPS_TLS_CONFIG    nl_tls3_config_t
#define NL_HTTPS_TLS_OK        NL_TLS3_OK
#define NL_HTTPS_TLS_create    nl_tls3_create
#define NL_HTTPS_TLS_destroy   nl_tls3_destroy
#define NL_HTTPS_TLS_configure nl_tls3_configure
#define NL_HTTPS_TLS_set_hostname nl_tls3_set_hostname
#define NL_HTTPS_TLS_handshake_ex nl_tls3_handshake_ex
#define NL_HTTPS_TLS_send      nl_tls3_send
#define NL_HTTPS_TLS_recv      nl_tls3_recv
#define NL_HTTPS_TLS_is_available nl_tls3_is_available
#define NL_HTTPS_TLS_get_alpn  nl_tls3_get_alpn
#else
#define NL_HTTPS_TLS_CTX       nl_tls2_ctx_t
#define NL_HTTPS_TLS_CONFIG    nl_tls2_config_t
#define NL_HTTPS_TLS_OK        NL_TLS2_OK
#define NL_HTTPS_TLS_create    nl_tls2_create
#define NL_HTTPS_TLS_destroy   nl_tls2_destroy
#define NL_HTTPS_TLS_configure nl_tls2_configure
#define NL_HTTPS_TLS_set_hostname nl_tls2_set_hostname
#define NL_HTTPS_TLS_handshake_ex nl_tls2_handshake_ex
#define NL_HTTPS_TLS_send      nl_tls2_send
#define NL_HTTPS_TLS_recv      nl_tls2_recv
#define NL_HTTPS_TLS_is_available nl_tls2_is_available
#define NL_HTTPS_TLS_get_alpn  nl_tls2_get_alpn
#endif

#include "common/nl_ws_frame.h"
#include "http/nl_http_tls_ws.h"

#include <strings.h>   /* strcasecmp（Windows MinGW 提供；与平台文件一致） */
#ifdef _WIN32
#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#endif

/* 不区分大小写子串查找（Connection 多值如 "keep-alive, Upgrade"） */
static int nlh_contains_ci(const char* s, const char* needle) {
    if (!s || !needle) return 0;
    size_t nl2 = strlen(needle);
    for (; *s; s++) {
        size_t i = 0;
        for (; i < nl2; i++) {
            char a = s[i], b = needle[i];
            if (!a) return 0;
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
        }
        if (i == nl2) return 1;
    }
    return 0;
}

int nlh_is_ws_upgrade(const nl_http_request_t* req) {
    if (!req) return 0;
    const char* up = nl_http_request_get_header(req, "Upgrade");
    const char* ck = nl_http_request_get_header(req, "Connection");
    const char* wk = nl_http_request_get_header(req, "Sec-WebSocket-Key");
    if (!up || !ck || !wk || !wk[0]) return 0;
    if (strcasecmp(up, "websocket") != 0) return 0;
    return nlh_contains_ci(ck, "upgrade");
}

/* 单帧入站上限（与引擎 WS 一致）与初始累积容量 */
#define NLH_WS_MAX_FRAME (1024 * 1024)

int nlh_tls_ws_run(NL_HTTPS_TLS_CTX* tls,
                   nlh_ws_on_message on_message,
                   nlh_ws_on_close on_close, void* user_data) {
    if (!tls) return -1;
    size_t cap = 8192, alen = 0;
    char* acc = (char*)malloc(cap);
    char chunk[4096];
    int done = 0;

    while (acc && !done) {
        int n = NL_HTTPS_TLS_recv(tls, chunk, sizeof(chunk));
        if (n <= 0) break;                       /* EOF / TLS 错误 */

        if (alen + (size_t)n > cap) {            /* 按需扩容，超限视为违规 */
            size_t ncap = cap * 2;
            while (ncap < alen + (size_t)n) ncap *= 2;
            if (ncap > NLH_WS_MAX_FRAME + 65536) break;
            char* nacc = (char*)realloc(acc, ncap);
            if (!nacc) break;
            acc = nacc;
            cap = ncap;
        }
        memcpy(acc + alen, chunk, (size_t)n);
        alen += (size_t)n;

        /* 把缓冲里所有完整帧处理完（TCP 分片：帧没到齐就等下次 recv） */
        for (;;) {
            if (alen < 2) break;
            /* 客户端帧必须带掩码（RFC 6455 §5.1）。原实现只 break 等更多字节，
             * 但掩码位是第 1 字节就确定的，不会再变——客户端不续发时该连接
             * 线程永久阻塞。按协议错误直接断开。 */
            if (!(acc[1] & 0x80)) { done = 1; break; }
            size_t plen = (size_t)(unsigned char)acc[1] & 0x7F;
            size_t hdr = 2;
            if (plen == 126) {
                if (alen < 4) break;
                plen = ((size_t)(unsigned char)acc[2] << 8) |
                       (unsigned char)acc[3];
                hdr = 4;
            } else if (plen == 127) {
                if (alen < 10) break;
                plen = 0;
                for (int i = 0; i < 8; i++)
                    plen = (plen << 8) | (unsigned char)acc[2 + i];
                hdr = 10;
            }
            if (plen > NLH_WS_MAX_FRAME) { done = 1; break; }
            /* 32 位 size_t 上 hdr+4+plen 可回绕成小值绕过上限，先按 plen 判界 */
            if (plen > NLH_WS_MAX_FRAME - hdr - 4) { done = 1; break; }
            size_t total = hdr + 4 + plen;       /* 客户端帧必带 4 字节掩码 */
            if (alen < total) break;             /* 半帧：等下次 recv */

            char* pay = (char*)malloc(plen + 1);
            if (!pay) { done = 1; break; }
            size_t got = 0;
            nl_ws_opcode_t op = 0;
            if (nl_ws_parse_frame(acc, total, pay, plen + 1, &got, &op) != 0) {
                free(pay);
                done = 1;                        /* 协议解析违规 */
                break;
            }
            memmove(acc, acc + total, alen - total);
            alen -= total;

            if (op == 8 /* CLOSE */) {
                /* 尽力回 CLOSE 帧（载荷回声前 2 字节状态码）再结束 */
                char cf[16];
                size_t clo = 0;
                nl_ws_build_frame(pay, got >= 2 ? 2 : 0, (nl_ws_opcode_t)8, cf, &clo);
                (void)NL_HTTPS_TLS_send(tls, cf, clo);
                free(pay);
                done = 1;
                break;
            } else if (op == 9 /* PING */) {
                /* 先回 PONG（载荷回声），再按引擎同一语义派发一次 */
                char* pong = (char*)malloc(got + 16);
                if (pong) {
                    size_t pol = 0;
                    nl_ws_build_frame(pay, got, (nl_ws_opcode_t)10, pong, &pol);
                    (void)NL_HTTPS_TLS_send(tls, pong, pol);
                    free(pong);
                }
                if (on_message) on_message(tls, pay, got, (int)op, user_data);
                free(pay);
            } else if (op == 10 /* PONG */) {
                free(pay);                       /* 主动推送的应答：无上层语义，忽略 */
            } else {                             /* TEXT / BINARY */
                if (on_message) on_message(tls, pay, got, (int)op, user_data);
                free(pay);
            }
            if (done) break;
        }
    }
    free(acc);
    if (on_close) on_close(tls, user_data);      /* 每条连接恰好一次 */
    return 0;
}

/* 回调内推送一帧（conn = nlh_ws_on_message 收到的 TLS 会话句柄） */
int nlh_tls_ws_send(void* conn, const void* data, size_t len, int opcode) {
    if (!conn || (!data && len > 0) || len > 65536) return -1;
    char* frame = (char*)malloc(len + 16);
    if (!frame) return -1;
    size_t flen = 0;
    nl_ws_build_frame((const char*)data, len, (nl_ws_opcode_t)opcode,
                      frame, &flen);
    int rc = 0;
    size_t off = 0;
    while (off < flen) {        /* mbedTLS 单次约 16KB 上限：循环发完 */
        int n = NL_HTTPS_TLS_send((NL_HTTPS_TLS_CTX*)conn, frame + off,
                                  (int)(flen - off));
        if (n <= 0) { rc = -1; break; }
        off += (size_t)n;
    }
    free(frame);
    return rc;
}
