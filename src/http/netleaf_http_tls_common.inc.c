/*
 * TLS/HTTPS 平台无关实现（文本 include，非独立编译单元）。
 *
 * 第207轮抽取：netleaf_http_tls_{linux,macos,windows}.c 此前 97% 重复
 * （878/861/855 行，linux-macos 849 行相同）。本文件收纳三平台逐字
 * 相同的纯逻辑段；平台文件保留系统 include、平台宏、accept 循环、
 * 线程入口签名与 create/start/stop（线程与套接字生命周期 API）。
 *
 * 纳入契约（平台文件 include 本文件前必须满足）：
 *   1. 已 include "nl_http_tls_backend.h"（NL_HTTPS_TLS_* 后端别名）；
 *   2. 已定义平台宏：NL_HTTPS_SOCK / NL_HTTPS_CLOSOBJ / NL_HTTPS_INVALID /
 *      NL_HTTPS_SOCK_VALID / NL_HTTP_THREAD / NL_HTTP_MUTEX_* /
 *      NL_HTTPS_TO_INT / NL_HTTPS_STRDUP / NL_HTTPS_SEND / NL_HTTPS_RECV；
 *   3. 已定义 NL_HTTP_INTERNAL_BUILD 并 include "netleaf_http.h"、
 *      "http/netleaf_http_internal.h"、"common/nl_ws_frame.h"、
 *      "http/nl_http_tls_ws.h"。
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

#include <strings.h>   /* strcasecmp（keep-alive 判定；Windows MinGW 提供，
                        * 与 nl_http_tls_ws.c / 平台文件一致，消除 C99
                        * 隐式声明告警） */

/* HTTPS 客户端：封装 socket + TLS 上下文 + 目标主机名。
 * tls_ctx == NULL 表示明文 HTTP（cfg 传 NULL 时，v3.1.0 起支持）。 */
struct nl_http_client {
    NL_HTTPS_SOCK sock;
    NL_HTTPS_TLS_CTX* tls_ctx;
    char* hostname;
};

/* 客户端发送：TLS 时循环加密发送（mbedTLS 单次约 16KB 上限），
 * 明文时循环 send。返回 0 成功。 */
static int nlh_client_send(nl_http_client_t* client, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        int n;
        if (client->tls_ctx) {
            n = NL_HTTPS_TLS_send(client->tls_ctx, data + off, len - off);
        } else {
            n = NL_HTTPS_SEND(client->sock, data + off, len - off);
        }
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

/* 客户端接收：同上分 TLS / 明文；返回读到的字节数，<=0 表示对端关闭/出错。 */
static int nlh_client_recv(nl_http_client_t* client, char* buf, size_t len) {
    if (client->tls_ctx)
        return NL_HTTPS_TLS_recv(client->tls_ctx, buf, len);
    return NL_HTTPS_RECV(client->sock, buf, len);
}

/* 第206轮：流式裸收发导出（WS/自定义协议；复用上面两个阻塞收发函数）。 */
int nlh_client_write(nl_http_client_t* client, const void* data, size_t len) {
    if (!client || (!data && len > 0)) return -1;
    if (len == 0) return 0;
    /* nlh_client_send 内部已循环发完（返回 0 成功 / -1 失败），
     * 不可把返回值当字节数累加（否则 off 永远不前进）。 */
    return nlh_client_send(client, (const char*)data, len);
}
int nlh_client_read(nl_http_client_t* client, void* buf, size_t len) {
    if (!client || !buf || len == 0) return -1;
    return nlh_client_recv(client, (char*)buf, len);
}

int nl_http_server_enable_tls(nl_http_server_t* server,
                              const nl_http_tls_server_cfg_t* cfg) {
    /* v3.1.0：核心库 nl_http_server_t 由 netleaf_core 分配，布局不含 TLS
     * 字段且其 accept 线程不感知 TLS——历史实现向本视图的 tls_cfg/tls_enabled
     * 写入实为越界写，且配置从未被消费。现固定返回不可用，服务端 TLS /
     * HTTPS-2 请使用 nlh_tls_server_*。 */
    (void)server; (void)cfg;
    nl_log_localized(NL_HTTP_LOG_ERROR, NL_LOGMSG_TLS_DISABLED,
                     "[nlh] nlh_server_enable_tls disabled (returns UNAVAILABLE); "
                     "use nlh_tls_server_* for server-side TLS");
    return NL_HTTP_TLS_UNAVAILABLE;
}

nl_http_client_t* nl_http_client_connect(const char* host, int port,
                                          const nl_http_tls_client_cfg_t* cfg) {
    /* cfg == NULL → 明文 HTTP（v3.1.0）；非 NULL → TLS 握手。
     * TLS 后端不可用时明文路径仍可用。 */
    if (cfg && !NL_HTTPS_TLS_is_available()) return NULL;
    if (!host) return NULL;

    /* 统一顺序：先解析地址再建 socket（任一步失败都无资源泄漏）。 */
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) return NULL;

    NL_HTTPS_SOCK sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (!NL_HTTPS_SOCK_VALID(sock)) {
        freeaddrinfo(res);
        return NULL;
    }

    struct sockaddr_in* sa = (struct sockaddr_in*)res->ai_addr;
    int crc = connect(sock, (struct sockaddr*)sa, sizeof(struct sockaddr_in));
    freeaddrinfo(res);
    if (crc < 0) {
        NL_HTTPS_CLOSOBJ(sock);
        return NULL;
    }

    NL_HTTPS_TLS_CTX* tls_ctx = NULL;
    if (cfg) {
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
        tls_cfg.handshake_timeout_ms = 10000;

        if (NL_HTTPS_TLS_configure(tls_ctx, &tls_cfg) != NL_HTTPS_TLS_OK ||
            NL_HTTPS_TLS_set_hostname(tls_ctx, host) != NL_HTTPS_TLS_OK ||
            NL_HTTPS_TLS_handshake_ex(tls_ctx, NL_HTTPS_TO_INT(sock), 10000) != NL_HTTPS_TLS_OK) {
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

    if (nlh_client_send(client, req_buf, (size_t)req_len) != 0) {
        return NL_HTTP_TLS_UNAVAILABLE;
    }

    if (body && body_len > 0) {
        if (nlh_client_send(client, body, body_len) != 0)
            return NL_HTTP_TLS_UNAVAILABLE;
    }

    if (out_buf && out_buf_size > 0) {
        size_t total = 0;
        while (total < out_buf_size - 1) {
            int n = nlh_client_recv(client, out_buf + total,
                                    out_buf_size - 1 - total);
            if (n <= 0) break;
            total += (size_t)n;
        }
        out_buf[total] = '\0';
        if (out_body_len) *out_body_len = total;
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
 * TLS 服务端（HTTPS / HTTPS-2）
 *
 * 独立于核心库 nl_http_server_t：accept 后每连接执行 TLS 握手，
 * 按 ALPN 协商结果分流——"h2" 走 HTTP/2 帧循环（TLS 收发），
 * 其余走 HTTP/1.1（TLS 收发）。H2/H1 帧与解析逻辑复用核心库
 * netleaf_core 导出的公共函数（netleaf_http_internal.h）。
 * ============================================================ */

struct nlh_tls_server {
    NL_HTTPS_SOCK fd;              /* 监听套接字 */
    int port;
    volatile int running;          /* 跨线程生命周期标志：accept 线程读、stop 写 */
    int enable_http2;
    NL_HTTP_THREAD thread;         /* accept 线程句柄 */
    nl_http_handler handler;
    void* user_data;
    /* 第206轮 WSS：同一 TLS 端口上的 WS 回调（set_ws_handler 注册，
     * on_message 为 NULL 表示未启用升级识别） */
    nlh_ws_on_message ws_on_message;
    nlh_ws_on_close   ws_on_close;
    void*             ws_user_data;
    /* 路径字符串自持（create 时复制，避免 cfg 悬垂） */
    char* cert_file;
    char* key_file;
    char* key_pass;
    int client_auth;
};

/* TLS 版 h2 写帧回调：io->user 持有 TLS 上下文。
 * mbedTLS 单次 send 约 16KB 上限，一帧 9+16384 字节会被部分写，
 * 必须循环发完，否则对端收到截断帧后连接挂死。 */
static int io_tls_write_h2_frame(struct nl_http_io* io, nl_http_handle_t handle,
                                 const uint8_t* data, size_t len) {
    (void)handle;
    NL_HTTPS_TLS_CTX* tls = (NL_HTTPS_TLS_CTX*)io->user;
    size_t off = 0;
    while (off < len) {
        int n = NL_HTTPS_TLS_send(tls, (const char*)data + off, len - off);
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return (int)len;
}

/* HTTP/2 over TLS 会话（服务端视角） */
static void nlh_tls_h2_session(NL_HTTPS_TLS_CTX* tls, NL_HTTPS_SOCK sock,
                               nl_http_handler handler, void* user_data) {
    struct nl_http2_connection conn;
    /* h2_* 的句柄参数类型随平台（int / SOCKET），统一经 NL_HTTPS_TO_INT：
     * POSIX 恒等，Windows 转 int（原 windows 文件即此写法）。 */
    h2_connection_init(&conn, NL_HTTPS_TO_INT(sock));
    NL_HTTP_MUTEX_INIT(&conn.mutex);

    struct nl_http_io io;
    memset(&io, 0, sizeof(io));
    io.write_h2_frame = io_tls_write_h2_frame;
    io.user = tls;

    /* 累积缓冲：TLS record 边界与 H2 帧边界无关，帧头与载荷可能被
     * 拆分到多次 recv（客户端分帧头/HPACK 两次写即触发），必须跨
     * recv 拼帧后再解析，否则不完整帧会被静默丢弃、请求永不响应 */
    size_t cap = BUFFER_SIZE;
    uint8_t* acc = (uint8_t*)malloc(cap);
    if (!acc) {
        NL_HTTP_MUTEX_DESTROY(&conn.mutex);
        h2_connection_cleanup(&conn);
        return;
    }
    size_t have = 0;
    int preface_done = 0;

    for (;;) {
        if (have == cap) {          /* 半帧积压：扩容等待后续数据 */
            size_t ncap = cap * 2;
            uint8_t* nacc = (uint8_t*)realloc(acc, ncap);
            if (!nacc) break;
            acc = nacc;
            cap = ncap;
        }
        int n = NL_HTTPS_TLS_recv(tls, (char*)acc + have, (int)(cap - have));
        if (n <= 0) break;
        have += (size_t)n;

        size_t offset = 0;
        if (!preface_done) {
            if (have < H2_PREFACE_LEN) continue;
            if (memcmp(acc, h2_preface, H2_PREFACE_LEN) != 0) break;  /* 非法客户端 */
            preface_done = 1;
            conn.preface_sent = 1;
            h2_send_settings(&io, NL_HTTPS_TO_INT(sock), &conn);
            offset = H2_PREFACE_LEN;
        }

        while (offset + 9 <= have) {
            struct nl_h2_frame_header header;
            h2_frame_header_read(acc + offset, &header);
            if (header.length > H2_MAX_FRAME_SIZE) { have = 0; goto done; } /* 协议违规 */
            if (offset + 9 + header.length > have) break;  /* 半帧，留待下次 recv */

            h2_process_frame(&io, NL_HTTPS_TO_INT(sock), &conn, acc + offset,
                             9 + header.length, handler, user_data);
            offset += 9 + header.length;
        }
        if (offset > 0) {           /* 已消费部分前移，保留半帧 */
            memmove(acc, acc + offset, have - offset);
            have -= offset;
        }
    }
done:
    free(acc);
    NL_HTTP_MUTEX_DESTROY(&conn.mutex);
    h2_connection_cleanup(&conn);
}

/* HTTP/1.1 over TLS 会话（keep-alive 语义同核心库 http1_client_thread） */

/* 单个请求上限：防御恶意超大 Content-Length 把内存吃光 */
#define NL_HTTPS_MAX_REQUEST (64u * 1024u * 1024u)

static long nlh_tls_recv_cb(void* ctx, char* buf, size_t len) {
    return (long)NL_HTTPS_TLS_recv((NL_HTTPS_TLS_CTX*)ctx, buf, len);
}

static int nlh_tls_write_cb(void* ctx, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        int n = NL_HTTPS_TLS_send((NL_HTTPS_TLS_CTX*)ctx, data + off, len - off);
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static void nlh_tls_h1_session(NL_HTTPS_TLS_CTX* tls,
                               nl_http_handler handler, void* user_data,
                               nlh_ws_on_message ws_on_message,
                               nlh_ws_on_close ws_on_close,
                               void* ws_user_data) {
    int keep_alive = 1;
    while (keep_alive) {
        size_t total = 0;
        /* 读满整个请求：头部 + Content-Length 指定的 body。
         * 只读到头部终止符会让带体请求（注册/登录/上传）拿不到 body。 */
        int bc = -1;
        char* buffer = nl_http_read_request_full(nlh_tls_recv_cb, tls,
                                                 nlh_tls_write_cb, tls,
                                                 BUFFER_SIZE, NL_HTTPS_MAX_REQUEST,
                                                 &total, &bc);
        if (!buffer || total == 0) { free(buffer); break; }

        /* A7/A8/A9：非法请求（dup-CL 冲突 / chunked / 坏 CL 值）→ 400 关闭。
         * bc 由 read_request_full 内部扫描直接给出，不再重复扫一遍（第214轮）。 */
        if (bc < 0) {
            static const char r400[] = "HTTP/1.1 400 Bad Request\r\n"
                                       "Connection: close\r\nContent-Length: 0\r\n\r\n";
            nlh_tls_write_cb(tls, r400, sizeof(r400) - 1);
            free(buffer);
            break;
        }
        /* 请求体超上限（64MiB）：回 413 关连接，不把截断数据当完整请求（v3.1.0） */
        if (bc == 0) {
            static const char r413[] = "HTTP/1.1 413 Request Entity Too Large\r\n"
                                       "Connection: close\r\nContent-Length: 0\r\n\r\n";
            nlh_tls_write_cb(tls, r413, sizeof(r413) - 1);
            free(buffer);
            break;
        }

        /* req/resp 头值已动态分配（结构体约 9KB）；保留堆分配（v3.1.0） */
        nl_http_request_t* req = (nl_http_request_t*)malloc(sizeof(*req));
        nl_http_response_t* resp = (nl_http_response_t*)malloc(sizeof(*resp));
        if (!req || !resp) { free(req); free(resp); free(buffer); break; }
        /* req 由 nl_http_parse_request 首行统一 memset（12.5KB），此处重复 */
        memset(resp, 0, sizeof(*resp));
        resp->status = 200;
        int parsed = 0;

        int parse_rc = nl_http_parse_request(req, buffer, total);
        if (parse_rc == 0) {
            parsed = 1;
            const char* conn_hdr = nl_http_request_get_header(req, "Connection");
            if (conn_hdr && strcasecmp(conn_hdr, "close") == 0) keep_alive = 0;
            if (req->version == NL_HTTP_VERSION_1_0) {
                const char* ka = nl_http_request_get_header(req, "Keep-Alive");
                if (!ka) keep_alive = 0;
            }
            /* 第206轮 WSS：合法 WS 升级 → 发 101 后切入帧阶段，脱离 HTTP
             * 循环（该连接此后不再 keep-alive）。101 构造失败则落回普通
             * handler，当普通 GET 处理。 */
            if (ws_on_message && nlh_is_ws_upgrade(req)) {
                char resp101[NL_WS_101_RESP_MAX];
                size_t r101 = 0;
                if (nl_ws_build_101_response(buffer, resp101,
                                             sizeof(resp101), &r101) == 0) {
                    nlh_tls_write_cb(tls, resp101, r101);
                    if (req->body) free(req->body);
                    nl_http_headers_free(req->headers, req->header_count);
                    nl_http_headers_free(resp->headers, resp->header_count);
                    free(req);
                    free(resp);
                    free(buffer);
                    nlh_tls_ws_run(tls, ws_on_message, ws_on_close,
                                       ws_user_data);
                    break;                       /* 会话结束：连接由上层销毁 */
                }
            }
            if (handler) {
                handler(req, resp, user_data);
            } else {
                nl_http_response_set_body(resp,
                    "<html><body><h1>Hello, NetLeaf HTTPS/1.1!</h1></body></html>", 58);
            }
        } else if (parse_rc == -2) {
            /* 头字段超限：回 431 关连接，不再静默截断（v3.1.0） */
            keep_alive = 0;
            resp->status = 431;
            nl_http_response_set_header(resp, "Connection", "close");
            nl_http_response_set_body(resp, "", 0);
        } else if (parse_rc == -3) {
            /* URI 超长：回 414 Request-URI Too Long */
            keep_alive = 0;
            resp->status = 414;
            nl_http_response_set_header(resp, "Connection", "close");
            nl_http_response_set_body(resp, "", 0);
        } else {
            /* 请求行格式非法：回 400。此前只置 keep_alive=0，
             * status 停在初值 200，畸形请求会回 200 OK（第4b轮修复）。 */
            keep_alive = 0;
            resp->status = 400;
            nl_http_response_set_header(resp, "Connection", "close");
            nl_http_response_set_body(resp, "", 0);
        }

        char* response_data = NULL;
        size_t response_len = 0;
        if (keep_alive && parsed)
            nl_http_response_set_header(resp, "Connection", "keep-alive");
        nl_http_generate_response_http1(resp, &response_data, &response_len);
        if (response_data && response_len > 0)
            nlh_tls_write_cb(tls, response_data, response_len); /* 循环部分写：mbedTLS 单次约 16KB 上限，只调一次会截断大响应 */
        free(response_data);
        /* 文件响应：头部已带 Content-Length，正文在此分块加密发出
         * （TLS 无法使用内核 sendfile/TransmitFile 零拷贝） */
        if (resp->file_path) {
            nl_http_stream_file_chunks(resp->file_path, resp->file_size, nlh_tls_write_cb, tls);
            free(resp->file_path);
            resp->file_path = NULL;
        }
        if (resp->body) free(resp->body);
        nl_http_headers_free(resp->headers, resp->header_count);
        if (req->body) free(req->body);
        nl_http_headers_free(req->headers, req->header_count);
        free(req);
        free(resp);
        free(buffer);
    }
}

/* 每连接处理体（accept 线程内一线程一连接）：
 * TLS 创建/配置/握手 + 按 ALPN 分派 H1/H2 会话。
 * 线程入口签名平台相关（void* / DWORD WINAPI），故本体独立成函数。 */
typedef struct {
    NL_HTTPS_SOCK sock;
    nlh_tls_server_t* srv;
} nlh_tls_conn_args_t;

static void nlh_tls_conn_process(nlh_tls_server_t* srv, NL_HTTPS_SOCK sock) {
    NL_HTTPS_TLS_CTX* tls = NL_HTTPS_TLS_create();
    if (!tls) { nl_log_localized(NL_HTTP_LOG_ERROR, NL_LOGMSG_TLS_CREATE_FAIL, "[nlh-tls] TLS_create failed"); NL_HTTPS_CLOSOBJ(sock); return; }

    NL_HTTPS_TLS_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cert_file = srv->cert_file;
    cfg.key_file  = srv->key_file;
    cfg.key_pass  = srv->key_pass;
    cfg.is_server = 1;
    cfg.client_auth = srv->client_auth;
    cfg.handshake_timeout_ms = 10000;
    static const char* const alpn_full[] = { "h2", "http/1.1", NULL };
    static const char* const alpn_h1[]   = { "http/1.1", NULL };
    cfg.alpn = srv->enable_http2 ? alpn_full : alpn_h1;

    int rc_cfg = NL_HTTPS_TLS_configure(tls, &cfg);
    if (rc_cfg != NL_HTTPS_TLS_OK) {
        nl_log_localized(NL_HTTP_LOG_ERROR, NL_LOGMSG_TLS_CFG_FAIL, "[nlh-tls] configure failed rc=%d", rc_cfg);
        NL_HTTPS_TLS_destroy(tls);
        NL_HTTPS_CLOSOBJ(sock);
        return;
    }
    int rc_hs = NL_HTTPS_TLS_handshake_ex(tls, NL_HTTPS_TO_INT(sock), 10000);
    if (rc_hs != NL_HTTPS_TLS_OK) {
        nl_log_localized(NL_HTTP_LOG_ERROR, NL_LOGMSG_TLS_HS_FAIL, "[nlh-tls] handshake failed rc=%d", rc_hs);
        NL_HTTPS_TLS_destroy(tls);
        NL_HTTPS_CLOSOBJ(sock);
        return;
    }

    const char* proto = NL_HTTPS_TLS_get_alpn(tls);
    if (proto && strcmp(proto, "h2") == 0) {
        nlh_tls_h2_session(tls, sock, srv->handler, srv->user_data);
    } else {
        nlh_tls_h1_session(tls, srv->handler, srv->user_data,
                           srv->ws_on_message, srv->ws_on_close,
                           srv->ws_user_data);
    }

    NL_HTTPS_TLS_destroy(tls);
    NL_HTTPS_CLOSOBJ(sock);
}

/* ============================================================
 * 服务端回调注册与销毁
 * ============================================================ */
void nlh_tls_server_set_handler(nlh_tls_server_t* srv,
                                nl_http_handler handler, void* user_data) {
    if (!srv) return;
    srv->handler = handler;
    srv->user_data = user_data;
}

/* 第206轮 WSS：注册同一端口上的 WS 回调（须在 start 前调用） */
void nlh_tls_server_set_ws_handler(nlh_tls_server_t* srv,
                                   nlh_ws_on_message on_message,
                                   nlh_ws_on_close on_close,
                                   void* user_data) {
    if (!srv) return;
    srv->ws_on_message = on_message;
    srv->ws_on_close = on_close;
    srv->ws_user_data = user_data;
}

void nlh_tls_server_enable_http2(nlh_tls_server_t* srv, int enable) {
    if (srv) srv->enable_http2 = enable ? 1 : 0;
}

void nlh_tls_server_destroy(nlh_tls_server_t* srv) {
    if (!srv) return;
    if (srv->running) nlh_tls_server_stop(srv);
    if (NL_HTTPS_SOCK_VALID(srv->fd)) NL_HTTPS_CLOSOBJ(srv->fd);
    free(srv->cert_file);
    free(srv->key_file);
    free(srv->key_pass);
    free(srv);
}

/* ============================================================
 * TLS 短名（nlh_*，随 netleaf_https 导出）：与公共头声明一一对应。
 * 核心库的 shortnames.c 因 NL_HTTPS_ENABLE 门控不含 TLS 转发，
 * 这些符号由本扩展补全。
 * ============================================================ */

int nlh_server_enable_tls(nl_http_server_t* server, const nl_http_tls_server_cfg_t* cfg) {
    return nl_http_server_enable_tls(server, cfg);
}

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
