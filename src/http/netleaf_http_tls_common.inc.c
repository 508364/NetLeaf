/*
 * TLS/HTTPS 平台无关实现（文本 include，非独立编译单元）。
 *
 * 职责分层：
 *   - netleaf_core：HTTP/1.1、HTTP/2、WS 协议状态机与 HTTP 服务端生命周期；
 *   - tls2/tls3：TLS 上下文、握手与加解密原语；
 *   - netleaf_https（本文件）：只做 TLS 传输适配——用 tls2/3 把 core 的
 *     HTTP/WS 服务端包装成 HTTPS/WSS（内部挂载 TLS 传输、nl_https_server_*
 *     对外提供 HTTPS 服务端，旧 nlh_tls_server_* 为兼容别名）。
 *
 * 纳入契约（平台文件 include 本文件前必须满足）：
 *   1. 已 include "nl_http_tls_backend.h"（NL_HTTPS_TLS_* 后端别名）；
 *   2. 已定义平台宏：NL_HTTPS_SOCK / NL_HTTPS_CLOSOBJ / NL_HTTPS_INVALID /
 *      NL_HTTPS_SOCK_VALID / NL_HTTP_THREAD / NL_HTTP_MUTEX_* /
 *      NL_HTTPS_TO_INT / NL_HTTPS_STRDUP / NL_HTTPS_SEND / NL_HTTPS_RECV；
 *   3. 已定义 NL_HTTP_INTERNAL_BUILD 并 include "netleaf_http.h"、
 *      "http/netleaf_http_internal.h"、"common/nl_ws_frame.h"。
 *
 * 本文件内禁止出现 #ifdef _WIN32 与平台专属 API——平台差异一律经
 * 上述宏抹平。
 */

/* nl_log_error 定义于 netleaf_core（src/common/nl_logsys.c）。
 * 本目标（netleaf_https）已定义 NL_EXPORTS，直接包含 netleaf.h 会把
 * NL_API 展开为 dllexport，而该符号并非本 DLL 定义，故此处以无属性
 * 声明引用，链接器经 netleaf_core 导入库解析（同 NL_HTTP_STATIC 模式）。 */
void nl_log_error(const char* format, ...);
void nl_log_localized(int level, int code, const char* format, ...);
/* 扩展日志来源接入：线程入口按扩展识别 id（"https"）设置，行首输出 [https] */
int nl_log_set_source_ext(const char* ext_id);
#include "common/nl_log_lang.h"   /* NL_LOGMSG_*：本地化日志词条 code */
/* 日志级别：值同 netleaf.h 的 nl_log_level_t（DEBUG=0/INFO=1/WARN=2/ERROR=3）。
 * 本 TU 不 include netleaf.h（NL_EXPORTS 展开问题，见上），故用本名避免
 * 与公共枚举成员名的宏冲突。 */
#define NL_HTTP_LOG_ERROR 3

#include <strings.h>   /* strcasecmp（客户端响应头比较；Windows MinGW 提供） */

/* HTTPS 客户端：封装 socket + TLS 上下文 + 目标主机名。
 * tls_ctx == NULL 表示明文 HTTP（cfg 传 NULL 时，v3.1.0 起支持）。 */
struct nl_http_client {
    NL_HTTPS_SOCK sock;
    NL_HTTPS_TLS_CTX* tls_ctx;
    char* hostname;
    int io_timeout_ms;   /* 连接时确定的单次读写超时（毫秒），请求总时限按此切片 */
};

/* 单次操作预算：总时限已设置时取 min(剩余预算, 单次读写超时)；返回 <=0 表示
 * 总时限已到。timeout_ms 缺省（<=0）时用 30 秒兜底。 */
static int nlh_client_slice_ms(nl_http_client_t* client, long long deadline) {
    int base = client->io_timeout_ms > 0 ? client->io_timeout_ms : 30000;
    if (deadline > 0) {
        long long remain = deadline - NL_HTTPS_NOW_MS();
        if (remain <= 0) return 0;
        return remain < (long long)base ? (int)remain : base;
    }
    return base;
}

/* 客户端发送：TLS 用非阻塞会话 + 可读/可写等待（受 timeout_ms 约束），
 * 明文仍为循环阻塞 send（socket 的 SO_SNDTIMEO 生效）。返回 0 成功。 */
static int nlh_client_send(nl_http_client_t* client, const char* data, size_t len,
                           int timeout_ms) {
    size_t off = 0;
    if (client->tls_ctx) {
        long long deadline = NL_HTTPS_NOW_MS() +
                             (timeout_ms > 0 ? timeout_ms : 30000);
        while (off < len) {
            int n = NL_HTTPS_TLS_send(client->tls_ctx, data + off, len - off);
            if (n > 0) { off += (size_t)n; continue; }
            if (n <= 0) {
                int wait_ms = (int)(deadline - NL_HTTPS_NOW_MS());
                if (wait_ms <= 0) return -1;
                if (n == NL_HTTPS_TLS_WANT_WRITE) {
                    if (NL_HTTPS_WAIT_WRITABLE(client->sock, wait_ms) <= 0) return -1;
                } else if (n == NL_HTTPS_TLS_WANT_READ) {
                    if (NL_HTTPS_WAIT_READABLE(client->sock, wait_ms) <= 0) return -1;
                } else {
                    return -1;
                }
                continue;
            }
        }
        return 0;
    }
    /* 明文（6e）：与 TLS 分支同口径——非阻塞 send + 总预算等待可写，
     * 不再依赖 SO_SNDTIMEO 的单次语义；慢对端按 io_timeout 预算失败。 */
    (void)NL_HTTPS_SET_NONBLOCK(client->sock, 1);
    long long pdeadline = NL_HTTPS_NOW_MS() + (timeout_ms > 0 ? timeout_ms : 30000);
    while (off < len) {
        int n = NL_HTTPS_SEND(client->sock, data + off, len - off);
        if (n > 0) { off += (size_t)n; continue; }
        if (n == 0) return -1;
        if (!NL_HTTPS_IO_WOULDBLOCK()) return -1;
        int wait_ms = (int)(pdeadline - NL_HTTPS_NOW_MS());
        if (wait_ms <= 0) return -1;
        if (NL_HTTPS_WAIT_WRITABLE(client->sock, wait_ms) <= 0) return -1;
    }
    return 0;
}

/* 客户端接收：TLS 用非阻塞会话 + 可读/可写等待（受 timeout_ms 约束），
 * 明文仍为阻塞 recv（socket 的 SO_RCVTIMEO 生效）。返回读到的字节数，
 * <=0 表示对端关闭/出错。 */
static int nlh_client_recv(nl_http_client_t* client, char* buf, size_t len,
                           int timeout_ms) {
    if (client->tls_ctx) {
        long long deadline = NL_HTTPS_NOW_MS() +
                             (timeout_ms > 0 ? timeout_ms : 30000);
        for (;;) {
            int n = NL_HTTPS_TLS_recv(client->tls_ctx, buf, len);
            if (n >= 0) return n;   /* >0 数据；0=EOF(close_notify/对端关闭) */
            int wait_ms = (int)(deadline - NL_HTTPS_NOW_MS());
            if (wait_ms <= 0) return -1;
            if (n == NL_HTTPS_TLS_WANT_READ) {
                if (NL_HTTPS_WAIT_READABLE(client->sock, wait_ms) <= 0) return -1;
            } else if (n == NL_HTTPS_TLS_WANT_WRITE) {
                if (NL_HTTPS_WAIT_WRITABLE(client->sock, wait_ms) <= 0) return -1;
            } else {
                return -1;
            }
        }
    }
    /* 明文（6e）：非阻塞 recv + 总预算等待可读；0=EOF、负=超时/错误，契约不变。 */
    (void)NL_HTTPS_SET_NONBLOCK(client->sock, 1);
    long long rdeadline = NL_HTTPS_NOW_MS() + (timeout_ms > 0 ? timeout_ms : 30000);
    for (;;) {
        int n = NL_HTTPS_RECV(client->sock, buf, len);
        if (n >= 0) return n;
        if (!NL_HTTPS_IO_WOULDBLOCK()) return -1;
        int wait_ms = (int)(rdeadline - NL_HTTPS_NOW_MS());
        if (wait_ms <= 0) return -1;
        if (NL_HTTPS_WAIT_READABLE(client->sock, wait_ms) <= 0) return -1;
    }
}

static int nlh_client_handshake_timeout_ms(void) {
    int ms = 10000;
    const char* v = getenv("NETLEAF_HTTP_CLIENT_HANDSHAKE_TIMEOUT_MS");
    if (v && v[0]) {
        int parsed = atoi(v);
        if (parsed > 0) ms = parsed;
    }
    return ms;
}

/* 第206轮：流式裸收发导出（WS/自定义协议；复用上面两个阻塞收发函数）。 */
int nlh_client_write(nl_http_client_t* client, const void* data, size_t len) {
    if (!client || (!data && len > 0)) return -1;
    if (len == 0) return 0;
    /* nlh_client_send 内部已循环发完（返回 0 成功 / -1 失败），
     * 不可把返回值当字节数累加（否则 off 永远不前进）。 */
    return nlh_client_send(client, (const char*)data, len, client->io_timeout_ms);
}
int nlh_client_read(nl_http_client_t* client, void* buf, size_t len) {
    if (!client || !buf || len == 0) return -1;
    return nlh_client_recv(client, (char*)buf, len, client->io_timeout_ms);
}

nl_http_client_t* nl_http_client_connect(const char* host, int port,
                                          const nl_http_tls_client_cfg_t* cfg) {
    /* cfg == NULL → 明文 HTTP（v3.1.0）；非 NULL → TLS 握手。
     * TLS 后端不可用时明文路径仍可用。 */
    if (cfg && !NL_HTTPS_TLS_is_available()) return NULL;
    if (!host) return NULL;

    /* 地址解析（AF_UNSPEC，支持域名与 IPv4/IPv6）+ 逐候选限时（5 秒预算）
     * 非阻塞连接：connect 后 select 可写并以 SO_ERROR 判定；全部候选失败才返回
     * NULL（原实现仅 AF_INET 首个候选且阻塞 connect 无超时）。 */
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags    = AI_NUMERICSERV;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) return NULL;

    NL_HTTPS_SOCK sock = NL_HTTPS_INVALID;
    long long deadline = NL_HTTPS_NOW_MS() + 5000;
    for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
        long long left = deadline - NL_HTTPS_NOW_MS();
        if (left <= 0) break;
        NL_HTTPS_SOCK s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (!NL_HTTPS_SOCK_VALID(s)) continue;
        (void)NL_HTTPS_SET_NONBLOCK(s, 1);
        int crc = connect(s, ai->ai_addr, ai->ai_addrlen);
        int ok = (crc == 0);
        if (crc < 0 && NL_HTTPS_CONNECT_PENDING())
            ok = (NL_HTTPS_WAIT_WRITABLE(s, (int)left) > 0);
        if (ok) { sock = s; break; }
        NL_HTTPS_CLOSOBJ(s);
    }
    freeaddrinfo(res);
    if (!NL_HTTPS_SOCK_VALID(sock)) return NULL;
    /* 连接保持非阻塞：TLS 握手由调用方按 WANT 方向限时推进，明文收发也使用
     * 非阻塞等待循环；不再临时切回阻塞态。 */

    /* 读写超时（毫秒）：默认 30 秒，可用 NETLEAF_HTTP_CLIENT_TIMEOUT_MS 覆盖。
     * SO_RCVTIMEO/SO_SNDTIMEO 是单次读写等待上限，防止服务端接受连接后不响应
     * 时调用方无限阻塞；超时后 recv 返回错误，请求以负值失败（不再伪装 200）。 */
    int io_timeout_ms = 30000;
    const char* tmo_env = getenv("NETLEAF_HTTP_CLIENT_TIMEOUT_MS");
    if (tmo_env && tmo_env[0]) {
        int v = atoi(tmo_env);
        if (v > 0) io_timeout_ms = v;
    }
    (void)NLH_HTTPS_SET_IO_TIMEOUT(sock, io_timeout_ms);

    NL_HTTPS_TLS_CTX* tls_ctx = NULL;
    if (cfg) {
        int hs_timeout_ms = nlh_client_handshake_timeout_ms();
        tls_ctx = NL_HTTPS_TLS_create();
        if (!tls_ctx) {
            NL_HTTPS_CLOSOBJ(sock);
            return NULL;
        }

        NL_HTTPS_TLS_CONFIG tls_cfg;
        memset(&tls_cfg, 0, sizeof(tls_cfg));
        tls_cfg.ca_file    = cfg->ca_file;
        tls_cfg.cert_file  = cfg->cert_file;
        tls_cfg.key_file   = cfg->key_file;
        tls_cfg.verify_peer = cfg->verify ? 1 : 0;
        tls_cfg.is_server  = 0;
        tls_cfg.handshake_timeout_ms = hs_timeout_ms;

        int hs_ok = (NL_HTTPS_TLS_configure(tls_ctx, &tls_cfg) == NL_HTTPS_TLS_OK &&
                     NL_HTTPS_TLS_set_hostname(tls_ctx, host) == NL_HTTPS_TLS_OK &&
                     NL_HTTPS_TLS_set_nonblocking(tls_ctx, 1) == NL_HTTPS_TLS_OK);
        if (hs_ok) {
            long long hs_deadline = NL_HTTPS_NOW_MS() + hs_timeout_ms;
            for (;;) {
                int hr = NL_HTTPS_TLS_handshake_ex(tls_ctx, NL_HTTPS_TO_INT(sock), 0);
                if (hr == NL_HTTPS_TLS_OK) break;
                long long remain = hs_deadline - NL_HTTPS_NOW_MS();
                if (remain <= 0) { hs_ok = 0; break; }
                int wait_ms = remain > 0x7fffffffLL ? 0x7fffffff : (int)remain;
                if (hr == NL_HTTPS_TLS_WANT_READ) {
                    if (NL_HTTPS_WAIT_READABLE(sock, wait_ms) <= 0) { hs_ok = 0; break; }
                } else if (hr == NL_HTTPS_TLS_WANT_WRITE) {
                    if (NL_HTTPS_WAIT_WRITABLE(sock, wait_ms) <= 0) { hs_ok = 0; break; }
                } else {
                    hs_ok = 0;
                    break;
                }
            }
        }
        if (!hs_ok) {
            NL_HTTPS_TLS_destroy(tls_ctx);
            NL_HTTPS_CLOSOBJ(sock);
            return NULL;
        }
    }

    nl_http_client_t* client = calloc(1, sizeof(nl_http_client_t));
    if (!client) {
        if (tls_ctx) NL_HTTPS_TLS_destroy(tls_ctx);
        NL_HTTPS_CLOSOBJ(sock);
        return NULL;
    }

    client->sock      = sock;
    client->tls_ctx   = tls_ctx;
    client->hostname  = NL_HTTPS_STRDUP(host);
    client->io_timeout_ms = io_timeout_ms;
    if (!client->hostname) {
        if (tls_ctx) NL_HTTPS_TLS_destroy(tls_ctx);
        NL_HTTPS_CLOSOBJ(sock);
        free(client);
        return NULL;
    }

    return client;
}

void nl_http_client_close(nl_http_client_t* client) {
    if (!client) return;
    if (client->tls_ctx) NL_HTTPS_TLS_destroy(client->tls_ctx);
    if (NL_HTTPS_SOCK_VALID(client->sock)) NL_HTTPS_CLOSOBJ(client->sock);
    free(client->hostname);
    free(client);
}

int nl_http_client_request(nl_http_client_t* client,
                            const char* method,
                            const char* path,
                            const char* body,
                            size_t body_len,
                            char* out_buf,
                            size_t out_buf_size,
                            size_t* out_body_len) {
    if (!client || !method || !path) return NL_HTTP_TLS_UNAVAILABLE;

    char req_buf[8192];
    int req_len = 0;
    if (body && body_len > 0) {
        req_len = snprintf(req_buf, sizeof(req_buf),
            "%s %s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "Content-Length: %zu\r\n"
            "Connection: close\r\n"
            "\r\n",
            method, path, client->hostname, body_len);
    } else {
        req_len = snprintf(req_buf, sizeof(req_buf),
            "%s %s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "Connection: close\r\n"
            "\r\n",
            method, path, client->hostname);
    }
    if (req_len < 0) return NL_HTTP_TLS_UNAVAILABLE;
    /* snprintf 返回"本应写入"的长度，缓冲只有 sizeof(req_buf)。path/host 超长时
     * 返回值 >= 缓冲大小（已截断），原实现仍按 req_len 发送 → 越界读栈并把
     * 垃圾字节发给上游。此处判为参数过长直接失败。 */
    if ((size_t)req_len >= sizeof(req_buf)) return NL_HTTP_TLS_UNAVAILABLE;

    /* 请求总时限（毫秒）：默认 60 秒；NETLEAF_HTTP_CLIENT_TOTAL_TIMEOUT_MS 覆盖，
     * 值 <=0 表示不限制总时长（此时仅受单次读写超时约束）。发送与读取每轮都按
     * min(剩余预算, 单次超时) 切片：明文设置 socket 超时，TLS 经等待循环限时。 */
    int total_timeout_ms = 60000;
    const char* total_env = getenv("NETLEAF_HTTP_CLIENT_TOTAL_TIMEOUT_MS");
    if (total_env && total_env[0]) {
        int v = atoi(total_env);
        total_timeout_ms = (v > 0) ? v : 0;
    }
    long long deadline = total_timeout_ms > 0
                             ? NL_HTTPS_NOW_MS() + total_timeout_ms : 0;

    {
        int slice = nlh_client_slice_ms(client, deadline);
        if (slice <= 0) return NL_HTTP_TLS_UNAVAILABLE;
        (void)NLH_HTTPS_SET_IO_TIMEOUT(client->sock, slice);
        if (nlh_client_send(client, req_buf, (size_t)req_len, slice) != 0)
            return NL_HTTP_TLS_UNAVAILABLE;
    }

    if (body && body_len > 0) {
        int slice = nlh_client_slice_ms(client, deadline);
        if (slice <= 0) return NL_HTTP_TLS_UNAVAILABLE;
        (void)NLH_HTTPS_SET_IO_TIMEOUT(client->sock, slice);
        if (nlh_client_send(client, body, body_len, slice) != 0)
            return NL_HTTP_TLS_UNAVAILABLE;
    }

    if (out_buf && out_buf_size > 0) {
        size_t total = 0;
        int read_err = 0;
        while (total < out_buf_size - 1) {
            int slice = nlh_client_slice_ms(client, deadline);
            if (slice <= 0) { read_err = 1; break; }
            (void)NLH_HTTPS_SET_IO_TIMEOUT(client->sock, slice);
            int n = nlh_client_recv(client, out_buf + total,
                                    out_buf_size - 1 - total, slice);
            if (n < 0) { read_err = 1; break; }
            if (n == 0) break;
            total += (size_t)n;
        }
        out_buf[total] = '\0';
        if (out_body_len) *out_body_len = total;
        if (read_err) {
            /* 读错误/超时（含已收到部分响应）：不得把截断响应当作完整 200 */
            return NL_HTTP_TLS_UNAVAILABLE;
        }
        if (total == 0) {
            /* 未读到任何响应字节（对端立即关闭）：不再返回 200 */
            return NL_HTTP_TLS_UNAVAILABLE;
        }
    }

    if (out_buf && out_buf_size > 0) {
        char status_str[64] = {0};
        int status = 200;
        if (out_buf[0] == 'H') {
            int i = 0;
            while (out_buf[i] && out_buf[i] != '\r' && out_buf[i] != ' ' && i < 63)
                i++;
            while (out_buf[i] == ' ') i++;
            int j = i;
            while (out_buf[j] && out_buf[j] != ' ' && out_buf[j] != '\r' && j < 63)
                j++;
            if (j > i) {
                int n = j - i;
                if (n > 63) n = 63;
                memcpy(status_str, out_buf + i, (size_t)n);
                status_str[n] = '\0';
                status = atoi(status_str);
            }
        }
        return status;
    }
    return 200;
}

/* ============================================================
 * TLS 传输适配：把 core HTTP 服务端变成 HTTPS（nl_https_server）
 *
 * 接口分工：
 *   - nl_http_server_*：只启动明文 HTTP（HTTP/1.1 或 h2c），不负责 TLS；
 *   - nl_https_server_*：启动 HTTPS 服务端（core HTTP 服务端 + 本文件的
 *     tls2/3 传输适配）；同端口 WSS 由 core 处理（h1 Upgrade / h2 RFC 8441）。
 * 职责边界：
 *   - core（netleaf_http_common + 平台 HTTP 服务端）：HTTP/1.1、HTTP/2、
 *     WS 协议状态机与连接会话（nl_http_run_*_session / nl_ws_session_*）；
 *   - tls2/tls3：TLS 上下文、握手与加解密原语；
 *   - 本扩展（https 库）：只做 TLS 传输适配——提供 accept/recv/send/close
 *     回调挂到 core 服务端，使 core HTTP 变成 HTTPS、core WS 变成 WSS。
 * ============================================================ */

/* TLS 服务端配置副本（attach 到 core 服务端的 ctx，随服务端销毁释放） */
typedef struct nlh_tls_server_ctx {
    char* cert_file;
    char* key_file;
    char* key_pass;
    int   client_auth;
} nlh_tls_server_ctx_t;

static void nlh_tls_server_ctx_free(void* p) {
    nlh_tls_server_ctx_t* c = (nlh_tls_server_ctx_t*)p;
    if (!c) return;
    free(c->cert_file);
    free(c->key_file);
    free(c->key_pass);
    free(c);
}

/* 在已 accept 的连接上完成服务端 TLS 握手（ALPN 由 enable_h2 决定） */
static void* nlh_tls_server_accept(void* ctx, intptr_t fd, int enable_h2,
                                   const char** out_alpn) {
    nlh_tls_server_ctx_t* c = (nlh_tls_server_ctx_t*)ctx;
    if (!c) return NULL;
    if (out_alpn) *out_alpn = NULL;

    NL_HTTPS_TLS_CTX* tls = NL_HTTPS_TLS_create();
    if (!tls) return NULL;

    NL_HTTPS_TLS_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cert_file = c->cert_file;
    cfg.key_file  = c->key_file;
    cfg.key_pass  = c->key_pass;
    cfg.is_server = 1;
    cfg.client_auth = c->client_auth;
    cfg.handshake_timeout_ms = 10000;
    static const char* const alpn_full[] = { "h2", "http/1.1", NULL };
    static const char* const alpn_h1[]   = { "http/1.1", NULL };
    cfg.alpn = enable_h2 ? alpn_full : alpn_h1;

    int rc_cfg = NL_HTTPS_TLS_configure(tls, &cfg);
    if (rc_cfg != NL_HTTPS_TLS_OK) {
        nl_log_localized(NL_HTTP_LOG_ERROR, NL_LOGMSG_TLS_CFG_FAIL,
                         "[nlh-tls] configure failed rc=%d", rc_cfg);
        NL_HTTPS_TLS_destroy(tls);
        return NULL;
    }
    int rc_hs = NL_HTTPS_TLS_handshake_ex(
        tls, NL_HTTPS_TO_INT((NL_HTTPS_SOCK)fd), 10000);
    if (rc_hs != NL_HTTPS_TLS_OK) {
        nl_log_localized(NL_HTTP_LOG_ERROR, NL_LOGMSG_TLS_HS_FAIL,
                         "[nlh-tls] handshake failed rc=%d", rc_hs);
        NL_HTTPS_TLS_destroy(tls);
        return NULL;
    }
    if (out_alpn) *out_alpn = NL_HTTPS_TLS_get_alpn(tls);
    return tls;
}

static long nlh_tls_server_recv(void* conn, char* buf, size_t len) {
    if (!conn || !buf || len == 0) return -1;
    return (long)NL_HTTPS_TLS_recv((NL_HTTPS_TLS_CTX*)conn, buf, len);
}

static int nlh_tls_server_send(void* conn, const char* data, size_t len) {
    if (!conn) return -1;
    size_t off = 0;
    while (off < len) {     /* mbedTLS 单次约 16KB 上限，循环发完 */
        int n = NL_HTTPS_TLS_send((NL_HTTPS_TLS_CTX*)conn, data + off,
                                  (int)(len - off));
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static void nlh_tls_server_close(void* conn) {
    if (conn) NL_HTTPS_TLS_destroy((NL_HTTPS_TLS_CTX*)conn);
}

/* ------------------------------------------------------------------
 * 非阻塞 TLS 传输适配（事件驱动服务端使用）
 * 会话对象包一层：记住 accept 时的 socket，供 handshake_ex 的增量调用。
 * ------------------------------------------------------------------ */
typedef struct nlh_tls_nb_conn {
    NL_HTTPS_TLS_CTX* tls;
    NL_HTTPS_SOCK sock;
} nlh_tls_nb_conn_t;

static int nlh_tls_nb_start(void* ctx, intptr_t fd, int enable_h2, void** out_conn) {
    if (!out_conn) return -1;
    *out_conn = NULL;
    nlh_tls_server_ctx_t* c = (nlh_tls_server_ctx_t*)ctx;
    if (!c) return -1;
    NL_HTTPS_TLS_CTX* tls = NL_HTTPS_TLS_create();
    if (!tls) return -1;

    NL_HTTPS_TLS_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cert_file = c->cert_file;
    cfg.key_file  = c->key_file;
    cfg.key_pass  = c->key_pass;
    cfg.is_server = 1;
    cfg.client_auth = c->client_auth;
    cfg.handshake_timeout_ms = 10000;
    static const char* const alpn_full[] = { "h2", "http/1.1", NULL };
    static const char* const alpn_h1[]   = { "http/1.1", NULL };
    cfg.alpn = enable_h2 ? alpn_full : alpn_h1;

    if (NL_HTTPS_TLS_configure(tls, &cfg) != NL_HTTPS_TLS_OK ||
        NL_HTTPS_TLS_set_nonblocking(tls, 1) != NL_HTTPS_TLS_OK) {
        NL_HTTPS_TLS_destroy(tls);
        return -1;
    }
    nlh_tls_nb_conn_t* conn = (nlh_tls_nb_conn_t*)calloc(1, sizeof(*conn));
    if (!conn) {
        NL_HTTPS_TLS_destroy(tls);
        return -1;
    }
    conn->tls = tls;
    conn->sock = (NL_HTTPS_SOCK)fd;
    *out_conn = conn;
    return 0;
}

static int nlh_tls_nb_handshake(void* conn_) {
    nlh_tls_nb_conn_t* conn = (nlh_tls_nb_conn_t*)conn_;
    if (!conn || !conn->tls) return -1;
    int r = NL_HTTPS_TLS_handshake_ex(conn->tls, NL_HTTPS_TO_INT(conn->sock), 0);
    if (r == NL_HTTPS_TLS_OK) return 0;
    if (r == NL_HTTPS_TLS_WANT_READ) return NL_HTTP_TLS_WANT_READ;
    if (r == NL_HTTPS_TLS_WANT_WRITE) return NL_HTTP_TLS_WANT_WRITE;
    return -1;
}

static const char* nlh_tls_nb_alpn(void* conn_) {
    nlh_tls_nb_conn_t* conn = (nlh_tls_nb_conn_t*)conn_;
    if (!conn || !conn->tls) return NULL;
    return NL_HTTPS_TLS_get_alpn(conn->tls);
}

static long nlh_tls_nb_recv(void* conn_, char* buf, size_t len, int* out_want) {
    if (out_want) *out_want = 0;
    nlh_tls_nb_conn_t* conn = (nlh_tls_nb_conn_t*)conn_;
    if (!conn || !conn->tls || !buf || len == 0) return -1;
    int r = NL_HTTPS_TLS_recv(conn->tls, buf, len);
    if (r > 0) return r;
    if (r == NL_HTTPS_TLS_WANT_READ) {
        if (out_want) *out_want = NL_HTTP_TLS_WANT_READ;
        return 0;
    }
    if (r == NL_HTTPS_TLS_WANT_WRITE) {
        if (out_want) *out_want = NL_HTTP_TLS_WANT_WRITE;
        return 0;
    }
    return r == 0 ? 0 : -1;   /* 0 = 对端关闭；其它负值按传输错误 */
}

static long nlh_tls_nb_send(void* conn_, const char* data, size_t len, int* out_want) {
    if (out_want) *out_want = 0;
    nlh_tls_nb_conn_t* conn = (nlh_tls_nb_conn_t*)conn_;
    if (!conn || !conn->tls || !data || len == 0) return -1;
    int r = NL_HTTPS_TLS_send(conn->tls, data, len);
    if (r > 0) return r;
    if (r == NL_HTTPS_TLS_WANT_READ) {
        if (out_want) *out_want = NL_HTTP_TLS_WANT_READ;
        return 0;
    }
    if (r == NL_HTTPS_TLS_WANT_WRITE) {
        if (out_want) *out_want = NL_HTTP_TLS_WANT_WRITE;
        return 0;
    }
    return -1;
}

static void nlh_tls_nb_close(void* conn_) {
    nlh_tls_nb_conn_t* conn = (nlh_tls_nb_conn_t*)conn_;
    if (!conn) return;
    if (conn->tls) NL_HTTPS_TLS_destroy(conn->tls);
    free(conn);
}

static const nl_http_tls_ops_t g_nlh_tls_ops = {
    nlh_tls_server_accept,
    nlh_tls_server_recv,
    nlh_tls_server_send,
    nlh_tls_server_close,
    nlh_tls_server_ctx_free,
    nlh_tls_nb_start,
    nlh_tls_nb_handshake,
    nlh_tls_nb_alpn,
    nlh_tls_nb_recv,
    nlh_tls_nb_send,
    nlh_tls_nb_close
};

/* 给 core HTTP 服务端挂上 TLS 传输：之后该服务端 accept 的连接自动走 TLS，
 * 复用 core 同一套 HTTP/1.1、HTTP/2 与 WS 会话循环（成为 HTTPS/WSS）。 */
static int nl_https_server_attach_tls(nl_http_server_t* server,
                                      const nl_http_tls_server_cfg_t* cfg) {
    if (!server || !cfg || !cfg->cert_file || !cfg->key_file) return -1;
    if (!NL_HTTPS_TLS_is_available()) return NL_HTTP_TLS_UNAVAILABLE;

    nlh_tls_server_ctx_t* c = (nlh_tls_server_ctx_t*)calloc(1, sizeof(*c));
    if (!c) return -1;
    c->cert_file = NL_HTTPS_STRDUP(cfg->cert_file);
    c->key_file  = NL_HTTPS_STRDUP(cfg->key_file);
    c->key_pass  = cfg->key_pass ? NL_HTTPS_STRDUP(cfg->key_pass) : NULL;
    c->client_auth = cfg->client_auth;
    if (!c->cert_file || !c->key_file || (cfg->key_pass && !c->key_pass)) {
        nlh_tls_server_ctx_free(c);
        return -1;
    }
    if (nl_http_server_attach_tls(server, &g_nlh_tls_ops, c) != 0) {
        nlh_tls_server_ctx_free(c);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------
 * nl_https_server_*：core HTTP 服务端 + TLS 传输（对外 HTTPS 服务端接口）
 * ------------------------------------------------------------------ */
struct nl_https_server {
    nl_http_server_t* core;
};

nlh_tls_server_t* nl_https_server_create(int port,
                                        const nl_http_tls_server_cfg_t* cfg) {
    if (!NL_HTTPS_TLS_is_available()) return NULL;
    if (!cfg || !cfg->cert_file || !cfg->key_file) return NULL;

    nlh_tls_server_t* srv = (nlh_tls_server_t*)calloc(1, sizeof(*srv));
    if (!srv) return NULL;
    nl_http_server_t* core = nl_http_server_create(port);
    if (!core) { free(srv); return NULL; }

    nl_http_server_enable_http2(core, 1);   /* 原 TLS 服务端默认开启 HTTP/2 */
    if (nl_https_server_attach_tls(core, cfg) != 0) {
        nl_http_server_destroy(core);
        free(srv);
        return NULL;
    }
    srv->core = core;
    return srv;
}

void nl_https_server_enable_http2(nlh_tls_server_t* srv, int enable) {
    if (srv && srv->core) nl_http_server_enable_http2(srv->core, enable);
}

int nl_https_server_start(nlh_tls_server_t* srv) {
    if (!srv || !srv->core) return -1;
    return nl_http_server_start(srv->core);
}

void nl_https_server_stop(nlh_tls_server_t* srv) {
    if (!srv || !srv->core) return;
    nl_http_server_stop(srv->core);
}

void nl_https_server_destroy(nlh_tls_server_t* srv) {
    if (!srv) return;
    if (srv->core) {
        nl_http_server_stop(srv->core);
        nl_http_server_set_ws_handler(srv->core, NULL, NULL, NULL);
        nl_http_server_destroy(srv->core);
        srv->core = NULL;
    }
    free(srv);
}

void nl_https_server_set_handler(nlh_tls_server_t* srv,
                                nl_http_handler handler, void* user_data) {
    if (srv && srv->core) nl_http_server_set_handler(srv->core, handler, user_data);
}

void nl_https_server_set_ws_handler(nlh_tls_server_t* srv,
                                   nlh_ws_on_message on_message,
                                   nlh_ws_on_close on_close,
                                   void* user_data) {
    if (!srv) return;
    if (srv->core)
        nl_http_server_set_ws_handler(srv->core, on_message, on_close, user_data);
}

int nl_https_server_ws_send(void* conn, const void* data, size_t len, int opcode) {
    return nl_http_ws_send(conn, data, len, opcode);
}

/* ============================================================
 * TLS 短名（nlh_*，随 netleaf_https 导出）：与公共头声明一一对应。
 * ============================================================ */
nl_http_client_t* nlh_client_connect(const char* host, int port,
                                      const nl_http_tls_client_cfg_t* cfg) {
    return nl_http_client_connect(host, port, cfg);
}

void nlh_client_close(nl_http_client_t* client) {
    nl_http_client_close(client);
}

int nlh_client_request(nl_http_client_t* client,
                       const char* method, const char* path,
                       const char* body, size_t body_len,
                       char* out_buf, size_t out_buf_size,
                       size_t* out_body_len) {
    return nl_http_client_request(client, method, path, body, body_len,
                                  out_buf, out_buf_size, out_body_len);
}

/* ============================================================
 * 旧 TLS 服务端/WSS 符号兼容别名（等价于 nl_https_server_*）
 * ============================================================ */
nlh_tls_server_t* nlh_tls_server_create(int port,
                                        const nl_http_tls_server_cfg_t* cfg) {
    return nl_https_server_create(port, cfg);
}
void nlh_tls_server_enable_http2(nlh_tls_server_t* srv, int enable) {
    nl_https_server_enable_http2(srv, enable);
}
int nlh_tls_server_start(nlh_tls_server_t* srv) {
    return nl_https_server_start(srv);
}
void nlh_tls_server_stop(nlh_tls_server_t* srv) {
    nl_https_server_stop(srv);
}
void nlh_tls_server_destroy(nlh_tls_server_t* srv) {
    nl_https_server_destroy(srv);
}
void nlh_tls_server_set_handler(nlh_tls_server_t* srv,
                                nl_http_handler handler, void* user_data) {
    nl_https_server_set_handler(srv, handler, user_data);
}
void nlh_tls_server_set_ws_handler(nlh_tls_server_t* srv,
                                   nlh_ws_on_message on_message,
                                   nlh_ws_on_close on_close,
                                   void* user_data) {
    nl_https_server_set_ws_handler(srv, on_message, on_close, user_data);
}
int nlh_tls_ws_send(void* conn, const void* data, size_t len, int opcode) {
    return nl_https_server_ws_send(conn, data, len, opcode);
}
