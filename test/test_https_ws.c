/*
 * test_https_ws.c - WSS 同端口集成测试（第206轮，方案②A）
 *
 * 覆盖点（HTTPS 与 WSS 共用一个 nl_https_server 监听端口）：
 *   a. TLS 服务端起服（mbedtls server1 自签证书，NL_TEST_CERT_DIR 提供路径）
 *   b. conn1：TLS 客户端 WS 升级 → 101 + Sec-WebSocket-Accept 标准值
 *   c. conn2：同端口普通 HTTPS GET → 200（与 WSS 并存）
 *   d. conn1：掩码 TEXT 帧 → on_message echo 回发
 *   e. conn1：CLOSE 帧 → 服务端关闭，on_close 恰好计 1
 *
 * 断言约 12 项，失败即非零退出。端口 18991（避开引擎 18881-18890）。
 */
#define _DEFAULT_SOURCE    /* usleep / struct timespec 可见性 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include "netleaf.h"
#include "optimize/netleaf_http.h"
#include "optimize/netleaf_websocket.h"
#include "common/nl_px_io.h"

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <windows.h>
#else
    #include <unistd.h>
    #include <sys/time.h>
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <signal.h>
#endif

#ifndef NL_HTTPS_ENABLE
#define NL_HTTPS_ENABLE
#endif

static int g_total = 0;
static int g_pass  = 0;

/* https 扩展静态解析器：测试直接链接 netleaf_https，核心库经扩展系统
 * 查找 TLS 会话函数（core WS 的 WSS 桥接需要）。 */
extern nl_extension_info_t* nl_https_get_extension_info(void);
extern void* nlh_tls_conn_wrap(int sock, const char* host, const char** out_alpn);
extern void* nlh_tls_conn_accept(int sock, const char* cert_file,
                                 const char* key_file, const char** out_alpn);
extern int nlh_tls_conn_read(void* conn, void* buf, int len);
extern int nlh_tls_conn_write(void* conn, const void* buf, int len);
extern void nlh_tls_conn_free(void* conn);
extern void* nlh_tls_conn_wrap_nb(int sock, const char* host, const char** out_alpn);
extern int nlh_tls_conn_handshake(void* conn, int sock, int* want);
extern const char* nlh_tls_conn_alpn(void* conn);

static void* test_https_resolver(const char* id, const char* name) {
    (void)id;
    if (!name) return NULL;
    if (strcmp(name, "nlh_tls_conn_wrap") == 0)   return (void*)nlh_tls_conn_wrap;
    if (strcmp(name, "nlh_tls_conn_accept") == 0) return (void*)nlh_tls_conn_accept;
    if (strcmp(name, "nlh_tls_conn_read") == 0)   return (void*)nlh_tls_conn_read;
    if (strcmp(name, "nlh_tls_conn_write") == 0)  return (void*)nlh_tls_conn_write;
    if (strcmp(name, "nlh_tls_conn_free") == 0)   return (void*)nlh_tls_conn_free;
    if (strcmp(name, "nlh_tls_conn_wrap_nb") == 0) return (void*)nlh_tls_conn_wrap_nb;
    if (strcmp(name, "nlh_tls_conn_handshake") == 0) return (void*)nlh_tls_conn_handshake;
    if (strcmp(name, "nlh_tls_conn_alpn") == 0) return (void*)nlh_tls_conn_alpn;
    return NULL;
}

static nl_extension_info_t g_test_https_info;
static int register_static_https(void) {
    nl_extension_info_t* src = nl_https_get_extension_info();
    if (!src) return -1;
    g_test_https_info = *src;
    g_test_https_info.get_extension_function = test_https_resolver;
    return nl_extension_register(&g_test_https_info);
}

static void expect(const char* what, int ok) {
    g_total++;
    if (ok) {
        g_pass++;
        printf("  PASS: %s\n", what);
    } else {
        printf("  FAIL: %s\n", what);
    }
}

#ifdef _WIN32
static void msleep(int ms) { Sleep((DWORD)ms); }
#else
static void msleep(int ms) { usleep((useconds_t)ms * 1000u); }
#endif

static double https_test_now_ms(void) {
#ifdef _WIN32
    return (double)GetTickCount64();
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
#endif
}

#ifndef _WIN32
static int sig_ignored(int sig) {
    struct sigaction sa;
    if (sigaction(sig, NULL, &sa) != 0) return 0;
    return sa.sa_handler == SIG_IGN;
}
#endif

/* 临时设置 HTTP 客户端读超时环境变量（传 NULL 清除） */
static void set_client_timeout_env(const char* v) {
#ifdef _WIN32
    _putenv_s("NETLEAF_HTTP_CLIENT_TIMEOUT_MS", v ? v : "");
#else
    if (v) setenv("NETLEAF_HTTP_CLIENT_TIMEOUT_MS", v, 1);
    else unsetenv("NETLEAF_HTTP_CLIENT_TIMEOUT_MS");
#endif
}

/* ---------------- 服务端回调 ---------------- */

/* 普通 HTTPS GET handler */
static void tls_http_handler(const nl_http_request_t* req,
                             nl_http_response_t* resp, void* user_data) {
    (void)user_data;
    const char* path = nlh_req_path(req);
    if (path && strcmp(path, "/slow") == 0) {
        msleep(800);   /* 慢响应：客户端读超时应在响应到达前触发 */
    }
    nlh_resp_status(resp, 200);
    nlh_resp_header(resp, "Content-Type", "text/plain");
    nlh_resp_body(resp, "tls-hello", 9);
}

/* WSS echo：TEXT/BINARY 原样回发 */
static void ws_on_msg(void* conn, const void* data, size_t len, int opcode,
                      void* user_data) {
    (void)user_data;
    if (opcode == 1 || opcode == 2)
        (void)nlh_tls_ws_send(conn, data, len, opcode);
}

static volatile int g_close_count = 0;
static void ws_on_close(void* conn, void* user_data) {
    (void)conn; (void)user_data;
    g_close_count++;
}

/* ---------------- 测试辅助 ---------------- */

/* 客户端掩码帧构造（消息 <125 字节） */
static int build_masked_text(char* out, int cap, const char* msg) {
    size_t mlen = strlen(msg);
    if (cap < (int)(6 + mlen)) return -1;
    out[0] = (char)0x81;
    out[1] = (char)(0x80 | (mlen & 0x7F));
    {
        unsigned char mask[4] = { 0xA1, 0xB2, 0xC3, 0xD4 };
        memcpy(out + 2, mask, 4);
        for (size_t i = 0; i < mlen; i++)
            out[6 + i] = (char)((unsigned char)msg[i] ^ mask[i % 4]);
    }
    return (int)(6 + mlen);
}

static int build_masked_close(char* out, int cap) {
    if (cap < 6) return -1;
    out[0] = (char)0x88;
    out[1] = (char)0x80;
    memset(out + 2, 0, 4);
    return 6;
}

/* 循环读直到缓冲含 needle 或对端关/超限（防御 TLS 分片） */
static int read_until(nl_http_client_t* c, char* buf, int cap,
                      const char* needle) {
    int total = 0;
    while (total < cap - 1) {
        int n = nlh_client_read(c, buf + total, (size_t)(cap - 1 - total));
        if (n <= 0) break;
        total += n;
        buf[total] = '\0';
        if (needle && strstr(buf, needle)) break;
    }
    return total;
}

int main(void) {
    /* 本进程显式启用非阻塞 TLS 事件路径，验证 HTTPS/WSS 服务端在该路径下的行为 */
#ifdef _WIN32
    _putenv_s("NETLEAF_HTTP_EVENT_TLS", "1");
#else
    setenv("NETLEAF_HTTP_EVENT_TLS", "1", 0);
#endif
    /* 固定端口无回退：被占用即起服失败。本测试与 test_linkagg_pull（原同用
     * 18991，已改 18960）错开；若仍被外部进程占用则顺延 5 个端口重试。 */
    int base_port = 18991;
    int port = 0;
    char cert[512], key[512];
    snprintf(cert, sizeof(cert), "%s/server1.crt", NL_TEST_CERT_DIR);
    snprintf(key, sizeof(key), "%s/server1.key", NL_TEST_CERT_DIR);

#ifdef _WIN32
    {   /* 本测试不经过引擎，需自行初始化 Winsock */
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            printf("FAIL: WSAStartup\n");
            return 1;
        }
    }
#endif

    expect("注册 https 扩展（供 core WS 查找 TLS 契约）", register_static_https() == 0);

    /* a. TLS 服务端起服 */
    nl_http_tls_server_cfg_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.cert_file = cert;
    scfg.key_file = key;
    nl_https_server_t* srv = NULL;
    for (int i = 0; i < 5 && !srv; i++) {
        port = base_port + i;
        srv = nl_https_server_create(port, &scfg);
    }
    expect("TLS 服务端创建", srv != NULL);
    if (!srv) return 1;
    printf("=== WSS 同端口测试（HTTPS + WSS = %d）===\n", port);
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    nl_https_server_set_handler(srv, tls_http_handler, NULL);
    nl_https_server_set_ws_handler(srv, ws_on_msg, ws_on_close, NULL);
    expect("TLS 服务端启动", nl_https_server_start(srv) == 0);
    msleep(100);

    /* b. conn1：WS 升级 */
    nl_http_tls_client_cfg_t ccfg;
    memset(&ccfg, 0, sizeof(ccfg));   /* verify=0：自签不校验 */
    nl_http_client_t* c1 = nlh_client_connect("127.0.0.1", port, &ccfg);
    expect("TLS 客户端连接", c1 != NULL);
    if (c1) {
        const char* up = "GET /ws HTTP/1.1\r\nHost: t\r\n"
                         "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n";
        char buf[4096];
        expect("升级请求发送",
               nlh_client_write(c1, up, strlen(up)) == 0);
        int n = read_until(c1, buf, sizeof(buf), "\r\n\r\n");
        expect("101 Switching Protocols",
               n > 0 && strncmp(buf, "HTTP/1.1 101", 12) == 0);
        expect("Sec-WebSocket-Accept 标准值",
               n > 0 && strstr(buf,
                   "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != NULL);

        /* d. 掩码 TEXT 帧 → echo */
        char frame[128];
        int flen = build_masked_text(frame, sizeof(frame), "wss-echo");
        expect("TEXT 帧发送", flen > 0 && nlh_client_write(c1, frame, (size_t)flen) == 0);
        memset(buf, 0, sizeof(buf));
        n = 0;
        {
            int guard = 0;
            while (n < 10 && guard++ < 50) {     /* 读到完整小帧（2 头 + 8 载荷） */
                int r = nlh_client_read(c1, buf + n, sizeof(buf) - 1 - n);
                if (r <= 0) break;
                n += r;
                msleep(10);
            }
        }
        expect("echo 帧到达", n >= 10);
        expect("echo opcode=TEXT", n >= 1 && (unsigned char)buf[0] == 0x81);
        expect("echo 载荷一致", n >= 10 && memcmp(buf + 2, "wss-echo", 8) == 0);

        /* e. CLOSE → 服务端关 + on_close 计 1 */
        int clen = build_masked_close(frame, sizeof(frame));
        expect("CLOSE 帧发送",
               clen > 0 && nlh_client_write(c1, frame, (size_t)clen) == 0);
        (void)nlh_client_read(c1, buf, sizeof(buf) - 1);   /* 可能收到回帧或 EOF */
        (void)nlh_client_read(c1, buf, sizeof(buf) - 1);   /* 再读确认断开 */
        /* on_close 由服务端事件线程在连接关闭时触发：轮询等待计数到位，
         * 不依赖两次 read 的副作用计时，消除断言与事件线程的竞争。 */
        for (int i = 0; i < 200 && g_close_count == 0; i++) msleep(10);
        expect("on_close 恰好 1 次", g_close_count == 1);
        nlh_client_close(c1);
    }

    /* c. conn2：同端口普通 HTTPS（与 WSS 并存） */
    nl_http_client_t* c2 = nlh_client_connect("127.0.0.1", port, &ccfg);
    expect("HTTPS 并存连接", c2 != NULL);
    if (c2) {
        char resp[2048];
        size_t blen = 0;
        int rc = nlh_client_request(c2, "GET", "/", NULL, 0,
                                    resp, sizeof(resp), &blen);
        expect("普通 HTTPS 请求成功", rc == 200);
        expect("HTTPS 响应 200", rc == 200 && strstr(resp, "200") != NULL);
        expect("HTTPS body 正确",
               rc == 200 && blen > 0 && memcmp(resp + nlh_resp_body_offset(resp, strlen(resp)),
                                             "tls-hello", 9) == 0);
        nlh_client_close(c2);
    }

    /* c2. TLS 客户端读超时：服务端 /slow 等待 800ms，客户端单次读超时 200ms */
    {
        set_client_timeout_env("200");
        nl_http_client_t* c6 = nlh_client_connect("127.0.0.1", port, &ccfg);
        expect("TLS 慢响应连接成功", c6 != NULL);
        if (c6) {
            char resp6[2048];
            size_t bl6 = 0;
            double t0 = https_test_now_ms();
            int rc6 = nlh_client_request(c6, "GET", "/slow", NULL, 0,
                                         resp6, sizeof(resp6), &bl6);
            double dms6 = https_test_now_ms() - t0;
            expect("TLS 客户端读超时返回负值", rc6 < 0);
            expect("TLS 客户端读超时在限时内返回 (<2s)", dms6 < 2000.0);
            nlh_client_close(c6);
        }
        set_client_timeout_env(NULL);
    }

#ifndef _WIN32
    /* c2b. TLS 握手改为非阻塞总时限：仅监听不 accept 的 TCP 端口不返回 TLS
     * 握手数据，应于 200ms 总预算附近失败（旧阻塞实现会等待约 10 秒）。 */
    {
        setenv("NETLEAF_HTTP_CLIENT_HANDSHAKE_TIMEOUT_MS", "200", 1);
        int ls = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in la;
        memset(&la, 0, sizeof(la));
        la.sin_family = AF_INET;
        la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        la.sin_port = htons(0);
        int ok = (ls >= 0 && bind(ls, (struct sockaddr*)&la, sizeof(la)) == 0 &&
                  listen(ls, 4) == 0);
        socklen_t llen = sizeof(la);
        if (ok) ok = (getsockname(ls, (struct sockaddr*)&la, &llen) == 0);
        int sport = ntohs(la.sin_port);
        expect("静默 TLS 服务监听", ok && sport > 0);
        if (ok && sport > 0) {
            double t0 = https_test_now_ms();
            nl_http_client_t* cslow = nlh_client_connect("127.0.0.1", sport, &ccfg);
            double dms = https_test_now_ms() - t0;
            expect("慢 TLS 握手超时返回 NULL", cslow == NULL);
            expect("TLS 握手总时限内失败 (<1.5s)", dms < 1500.0);
            if (cslow) nlh_client_close(cslow);
        }
        if (ls >= 0) close(ls);
        unsetenv("NETLEAF_HTTP_CLIENT_HANDSHAKE_TIMEOUT_MS");
    }
#endif

#ifndef _WIN32
    /* 上游 H2 由独立帧层处理；本用例只验证 TLS 握手非阻塞 + H1 收发，
     * 故关闭 ALPN h2，避免服务端按 h2 期待帧却收到 HTTP/1.1 文本。 */
    setenv("NETLEAF_DISABLE_UPSTREAM_H2", "1", 1);
    /* c3. 非阻塞 TLS 握手接口（事件循环驱动）：建立 TCP 后由调用方
     * 按 want 方向等待并逐步推进握手，握手完成后可正常收发。 */
    {
        int sfd = (int)socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)port);
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int conn_ok = (sfd >= 0 && connect(sfd, (struct sockaddr*)&sa, sizeof(sa)) == 0);
        expect("非阻塞握手测试 TCP 连接", conn_ok);
        if (conn_ok) {
            const char* alpn = NULL;
            void* tconn = nlh_tls_conn_wrap_nb(sfd, "127.0.0.1", &alpn);
            expect("nlh_tls_conn_wrap_nb 创建会话", tconn != NULL);
            if (tconn) {
                int done = 0, fail = 0, steps = 0;
                while (!done && !fail && steps++ < 200) {
                    int want = 0;
                    int r = nlh_tls_conn_handshake(tconn, sfd, &want);
                    if (r == 1) { done = 1; break; }
                    if (r < 0) { fail = 1; break; }
                    int ev = (want == 2) ? NL_PX_WANT_WRITE : NL_PX_WANT_READ;
                    (void)nl_px_wait_fd(sfd, ev, 5000);
                }
                expect("非阻塞握手完成未失败", done && !fail);
                expect("握手后 ALPN 可取（可空）", done == 1);
                if (done) {
                    const char* req = "GET / HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
                    int off = 0, rl = (int)strlen(req);
                    int wdone = 0;
                    for (int g = 0; g < 200 && !wdone; g++) {
                        int w = nlh_tls_conn_write(tconn, req + off, rl - off);
                        if (w > 0) { off += w; if (off >= rl) { wdone = 1; break; } }
                        else if (w == 0) (void)nl_px_wait_fd(sfd, NL_PX_WANT_READ|NL_PX_WANT_WRITE, 5000);
                        else break;
                    }
                    expect("非阻塞会话请求发送", wdone);
                    char rb[2048];
                    int rn = 0, got = 0;
                    for (int g = 0; g < 200 && !got; g++) {
                        int n = nlh_tls_conn_read(tconn, rb + rn, (int)sizeof(rb) - 1 - rn);
                        if (n > 0) {
                            rn += n;
                            rb[rn] = '\0';
                            if (strstr(rb, "tls-hello")) got = 1;
                        } else if (n == 0) {
                            (void)nl_px_wait_fd(sfd, NL_PX_WANT_READ, 5000);
                        } else break;
                    }
                    expect("非阻塞会话读到完整 HTTPS 响应", got && strstr(rb, "200") != NULL);
                }
                nlh_tls_conn_free(tconn);
            }
            close(sfd);
        }
    }

#endif
    nl_https_server_stop(srv);
    nl_https_server_destroy(srv);

    /* f. nl_https_server = core HTTP 服务端 + tls2/3 传输适配（https 库），
     *    接口上 nl_http_server 只管明文 HTTP，HTTPS 由 nl_https_server 启动。 */
    {
        int core_port = 18994;
        nl_https_server_t* hs = nl_https_server_create(core_port, &scfg);
        expect("nl_https_server 创建", hs != NULL);
        if (hs) {
            nl_https_server_enable_http2(hs, 0);
            nl_https_server_set_handler(hs, tls_http_handler, NULL);
            expect("nl_https_server 启动", nl_https_server_start(hs) == 0);
            msleep(100);
            nl_http_client_t* c3 = nlh_client_connect("127.0.0.1", core_port, &ccfg);
            expect("nl_https_server 客户端连接", c3 != NULL);
            if (c3) {
                char resp[2048];
                size_t blen = 0;
                int rc = nlh_client_request(c3, "GET", "/", NULL, 0,
                                            resp, sizeof(resp), &blen);
                expect("nl_https_server 请求成功", rc == 200);
                const char* body = resp + nlh_resp_body_offset(resp, strlen(resp));
                expect("nl_https_server body 正确",
                       rc == 200 && blen > 0 && memcmp(body, "tls-hello", 9) == 0);
                nlh_client_close(c3);
            }
            nl_https_server_stop(hs);
            nl_https_server_destroy(hs);
        }
    }

    /* g. core WebSocket 服务端经 https 扩展契约启用 TLS（core WS -> WSS） */
    {
        int ws_port = 18995;
        nl_websocket_server_t* ws = nl_ws_server_create(ws_port);
        expect("core WS 服务端创建", ws != NULL);
        if (ws) {
            expect("core WS 启用 TLS（WSS）",
                   nl_ws_server_enable_tls(ws, cert, key) == 0);
#ifndef _WIN32
            signal(SIGPIPE, SIG_DFL);   /* 验证 WS 服务端启动会忽略 SIGPIPE */
#endif
            expect("core WS 服务端启动", nl_ws_server_start(ws) == 0);
#ifndef _WIN32
            expect("core WS 服务启动后忽略 SIGPIPE", sig_ignored(SIGPIPE));
#endif
            msleep(100);
            nl_http_client_t* c4 = nlh_client_connect("127.0.0.1", ws_port, &ccfg);
            expect("WSS 客户端连接", c4 != NULL);
            if (c4) {
                const char* up = "GET /ws HTTP/1.1\r\nHost: t\r\n"
                                 "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                                 "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                 "Sec-WebSocket-Version: 13\r\n\r\n";
                /* 分两段发送升级请求：验证服务端按 \r\n\r\n 拼接收到的分片，
                 * 而不是假设一次 recv 就能拿到完整请求头（TLS 记录可能分片）。 */
                size_t uplen = strlen(up);
                size_t split = uplen / 2;
                int w1 = nlh_client_write(c4, up, split);
                msleep(50);
                int w2 = nlh_client_write(c4, up + split, uplen - split);
                expect("WSS 升级请求分两段发送", w1 == 0 && w2 == 0);
                char buf[4096];
                int n = read_until(c4, buf, sizeof(buf), "\r\n\r\n");
                expect("WSS 101 Switching Protocols",
                       n > 0 && strncmp(buf, "HTTP/1.1 101", 12) == 0);
                nlh_client_close(c4);
            }
            nl_ws_server_stop(ws);
            nl_ws_server_destroy(ws);
        }
    }

    /* h. core HTTP 服务端明文路径回归（统一会话循环的 socket 传输分支） */
    {
        int plain_port = 18996;
        nl_http_server_t* ps = nl_http_server_create(plain_port);
        expect("core 明文 HTTP 服务端创建", ps != NULL);
        if (ps) {
            nl_http_server_enable_http2(ps, 0);
            nl_http_server_set_handler(ps, tls_http_handler, NULL);
            expect("core 明文 HTTP 启动", nl_http_server_start(ps) == 0);
            msleep(100);
            nl_http_client_t* c5 = nlh_client_connect("127.0.0.1", plain_port, NULL);
            expect("core 明文 HTTP 客户端连接", c5 != NULL);
            if (c5) {
                char resp[2048];
                size_t blen = 0;
                int rc = nlh_client_request(c5, "GET", "/", NULL, 0,
                                            resp, sizeof(resp), &blen);
                expect("core 明文 HTTP 请求成功", rc == 200);
                const char* body = resp + nlh_resp_body_offset(resp, strlen(resp));
                expect("core 明文 HTTP body 正确",
                       rc == 200 && blen > 0 && memcmp(body, "tls-hello", 9) == 0);
                nlh_client_close(c5);
            }
            nl_http_server_stop(ps);
            nl_http_server_destroy(ps);
        }
    }

    printf("\n[%s] 断言 %d 项，通过 %d，失败 %d\n",
           g_pass == g_total ? "汇总: PASS" : "汇总: FAIL",
           g_total, g_pass, g_total - g_pass);
    return g_pass == g_total ? 0 : 1;
}
