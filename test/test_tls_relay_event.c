/*
 * test_tls_relay_event.c - 6i：Web 引擎 TLS 中继事件化端到端回归
 *
 * NETLEAF_WEB_TLS_EVENT=1 时，HTTPS 上游（ALPN http/1.1）握手完成后的
 * 双向中继不再移交隧道线程，由引擎 epoll 状态机推进。覆盖：
 *   a. 基本 HTTPS 反代 GET → 200 + body（日志确认走事件中继而非线程）
 *   b. 大响应（512KB）→ 慢客户端触发 send EAGAIN / remain 补发路径
 *   c. 大请求体 POST（512KB）→ 客户端→上游 conn_write / pend 路径
 *   d. 8 并发连接全部收到正确响应（单引擎多槽交错推进）
 *   e. 客户端半截请求早关 → 槽位回收，后续请求仍正常（无 fd/槽泄漏）
 *   f. 中继在途时 nl_web_stop → 及时返回（退出清理不挂死）
 *
 * 构建：test/CMakeLists.txt（仅非 Windows 且启用 HTTPS 目标）；
 *       证书使用 mbedtls 自带 server1 自签，NL_TEST_CERT_DIR 注入路径。
 */
#ifndef _WIN32
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netleaf.h"
#include "optimize/netleaf_http.h"
#include "../src/common/nl_px_h2.h"

#ifdef _WIN32
#error "test_tls_relay_event 仅在 Linux/macOS 运行（6i 事件中继首发 Linux）"
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <signal.h>
#include <fcntl.h>
#include <errno.h>
#endif

extern nl_extension_info_t* nl_https_get_extension_info(void);
extern void* nlh_tls_conn_wrap(int sock, const char* host, const char** out_alpn);
extern void* nlh_tls_conn_wrap_nb(int sock, const char* host, const char** out_alpn);
extern int nlh_tls_conn_handshake(void* conn, int sock, int* want);
extern const char* nlh_tls_conn_alpn(void* conn);
extern int nlh_tls_conn_read(void* conn, void* buf, int len);
extern int nlh_tls_conn_write(void* conn, const void* buf, int len);
extern void nlh_tls_conn_free(void* conn);

static int g_total = 0;
static int g_pass = 0;

static void expect(const char* what, int ok) {
    g_total++;
    if (ok) { g_pass++; printf("  PASS: %s\n", what); }
    else    { printf("  FAIL: %s\n", what); }
}

static void msleep(int ms) { usleep((useconds_t)ms * 1000u); }

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---------------- 日志捕获 ---------------- */
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_logs[65536];
static size_t g_log_len = 0;

static void log_cb(nl_log_level_t level, const char* msg, void* ud) {
    (void)level; (void)ud;
    pthread_mutex_lock(&g_log_mu);
    size_t n = strlen(msg);
    if (g_log_len + n + 2 < sizeof(g_logs)) {
        memcpy(g_logs + g_log_len, msg, n);
        g_log_len += n;
        g_logs[g_log_len++] = '\n';
        g_logs[g_log_len] = '\0';
    }
    pthread_mutex_unlock(&g_log_mu);
}

static int logs_contain(const char* s) {
    pthread_mutex_lock(&g_log_mu);
    int ok = strstr(g_logs, s) != NULL;
    pthread_mutex_unlock(&g_log_mu);
    return ok;
}

/* ---------------- 上游 TLS 服务端 ---------------- */
#define BIG_SZ (512 * 1024)
static char g_big_body[BIG_SZ];
static volatile int g_slow_hits = 0;

/* 小发送缓冲 + 暂停读端，确定性覆盖短写、EAGAIN 和 DONE 后重复调用。 */
typedef struct { unsigned char bytes[100000]; size_t size, pos; } frame_feed;
static int feed_read(void* ctx, void* dst, int n) {
    frame_feed* f = ctx;
    if (f->pos == f->size) return -1;
    if ((size_t)n > f->size - f->pos) n = (int)(f->size - f->pos);
    memcpy(dst, f->bytes + f->pos, (size_t)n);
    f->pos += (size_t)n;
    return n;
}
static int feed_write(void* ctx, const void* src, int n) {
    (void)ctx; (void)src; return n;
}
static int check_backpressure(int frames) {
    int fd[2], cap = 4096, ok = 0, progress = 0, blocked = 0;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd)) return 0;
    nl_px_h2u_ev_t* ev = NULL;
    if (setsockopt(fd[0], SOL_SOCKET, SO_SNDBUF, &cap, sizeof(cap)) ||
        fcntl(fd[0], F_SETFL, O_NONBLOCK) || fcntl(fd[1], F_SETFL, O_NONBLOCK)) goto end;
    /* SETTINGS，随后是 HPACK 静态索引 8（:status 200）。 */
    frame_feed f = {{0,0,0,4,0,0,0,0,0, 0,0,1,1,4,0,0,0,1,0x88},19,0};
    for (int i = 0; i < frames; ++i) {
        unsigned char hdr[] = {0,64,0,0,(unsigned char)(i+1 == frames),0,0,0,1};
        memcpy(f.bytes+f.size, hdr, sizeof(hdr)); f.size += sizeof(hdr);
        memcpy(f.bytes+f.size, g_big_body + i*16384, 16384); f.size += 16384;
    }
    nl_px_tls_api api = {0}; api.conn_read = feed_read; api.conn_write = feed_write;
    const char req[] = "GET / HTTP/1.1\r\nHost: test\r\n\r\n";
    ev = nl_px_h2u_ev_create(-1, &f, &api, req, sizeof(req)-1, 60000);
    if (!ev) goto end;
    char received[100000]; size_t used = 0;
    for (int i = 0; i < 512; ++i) {
        int rc = nl_px_h2u_ev_relay(ev, fd[0], &progress);
        if (rc != NL_PX_H2U_EV_CLIENT_WRITE && rc != NL_PX_H2U_EV_DONE) goto end;
        if (!progress && rc == NL_PX_H2U_EV_CLIENT_WRITE) blocked = 1;
        if (!blocked && rc != NL_PX_H2U_EV_DONE) continue;
        ssize_t n;
        while ((n = recv(fd[1], received+used, sizeof(received)-used, 0)) > 0) used += (size_t)n;
        if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) goto end;
        if (rc == NL_PX_H2U_EV_DONE) {
            size_t len = 0;
            const char* expected = nl_px_h2u_ev_response(ev, &len);
            ok = blocked && expected && used == len && len > (size_t)frames*16384 &&
                 !memcmp(received, expected, len) &&
                 nl_px_h2u_ev_relay(ev, fd[0], &progress) == NL_PX_H2U_EV_DONE && !progress &&
                 recv(fd[1], received, 1, 0) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
            break;
        }
    }
end:
    nl_px_h2u_ev_destroy(ev); close(fd[0]); close(fd[1]); return ok;
}

static void big_handler(const nl_http_request_t* req,
                        nl_http_response_t* resp, void* user_data) {
    (void)user_data;
    const char* path = nlh_req_path(req);
    if (path && strcmp(path, "/big") == 0) {
        nlh_resp_status(resp, 200);
        nlh_resp_header(resp, "Content-Type", "application/octet-stream");
        nlh_resp_header(resp, "Connection", "close");
        nlh_resp_body(resp, g_big_body, BIG_SZ);
        return;
    }
    if (path && strcmp(path, "/echo") == 0) {
        size_t n = nlh_req_body_size(req);
        char msg[64];
        int m = snprintf(msg, sizeof(msg), "got-%zu", n);
        nlh_resp_status(resp, 200);
        nlh_resp_header(resp, "Connection", "close");
        nlh_resp_body(resp, msg, (size_t)m);
        return;
    }
    if (path && strcmp(path, "/slow") == 0) {
        __atomic_add_fetch(&g_slow_hits, 1, __ATOMIC_RELAXED);
        msleep(1200);
        nlh_resp_status(resp, 200);
        nlh_resp_header(resp, "Connection", "close");
        nlh_resp_body(resp, "slow-ok", 7);
        return;
    }
    nlh_resp_status(resp, 200);
    nlh_resp_header(resp, "Connection", "close");
    nlh_resp_body(resp, "relay-upstream-ok", 17);
}

/* ---------------- 极简 HTTP 客户端 ---------------- */
static int open_client(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(0x7F000001);
    struct timeval tv = {10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int send_all(int fd, const char* p, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = send(fd, p + off, n - off, 0);
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

static int send_get(int fd, const char* path) {
    char req[512];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n", path);
    if (n <= 0 || n >= (int)sizeof(req)) return -1;
    return send_all(fd, req, (size_t)n);
}

/* 收尽到 EOF；slow_ms>0 时每块间休眠（制造引擎侧 send EAGAIN） */
static size_t recv_all_slow(int fd, char* out, size_t cap, int slow_ms) {
    size_t total = 0;
    while (total < cap) {
        ssize_t n = recv(fd, out + total, cap - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
        if (slow_ms > 0) msleep(slow_ms);
    }
    return total;
}

/* ---------------- 静态注册 https 扩展 ---------------- */
static void* static_https_resolver(const char* id, const char* name) {
    (void)id;
    if (!name) return NULL;
    if (strcmp(name, "nlh_tls_conn_wrap") == 0)  return (void*)nlh_tls_conn_wrap;
    if (strcmp(name, "nlh_tls_conn_wrap_nb") == 0) return (void*)nlh_tls_conn_wrap_nb;
    if (strcmp(name, "nlh_tls_conn_handshake") == 0) return (void*)nlh_tls_conn_handshake;
    if (strcmp(name, "nlh_tls_conn_alpn") == 0) return (void*)nlh_tls_conn_alpn;
    if (strcmp(name, "nlh_tls_conn_read") == 0)  return (void*)nlh_tls_conn_read;
    if (strcmp(name, "nlh_tls_conn_write") == 0) return (void*)nlh_tls_conn_write;
    if (strcmp(name, "nlh_tls_conn_free") == 0)  return (void*)nlh_tls_conn_free;
    return NULL;
}

static nl_extension_info_t g_https_static_info;

static int register_static_https(void) {
    nl_extension_info_t* src = nl_https_get_extension_info();
    if (!src) return -1;
    g_https_static_info = *src;
    g_https_static_info.get_extension_function = static_https_resolver;
    if (nl_extension_register(&g_https_static_info) != 0) return -1;
    if (g_https_static_info.init && g_https_static_info.init() != 0) return -1;
    return 0;
}

static nl_https_server_t* start_upstream(int base, int* out_port,
                                         const char* cert, const char* key) {
    nl_http_tls_server_cfg_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.cert_file = cert;
    scfg.key_file = key;
    for (int i = 0; i < 8; i++) {
        int p = base + i;
        nl_https_server_t* srv = nl_https_server_create(p, &scfg);
        if (!srv) continue;
        nl_https_server_set_handler(srv, big_handler, NULL);
        if (nl_https_server_start(srv) == 0) { *out_port = p; return srv; }
        nl_https_server_destroy(srv);
    }
    return NULL;
}

static nl_web_server_t* start_web(int base, int up_port, int* out_port) {
    for (int i = 0; i < 8; i++) {
        int p = base + i;
        nl_web_server_t* cand = nl_web_create(p);
        if (!cand) continue;
        nl_web_set_engine_threads(cand, 1);   /* 固定单引擎：多槽交错可断言 */
        char target[64];
        snprintf(target, sizeof(target), "https://127.0.0.1:%d", up_port);
        nl_web_add_proxy_dir(cand, "/", target);   /* 目录转发：全路径进上游 */
        if (nl_web_start(cand) != 0) { nl_web_destroy(cand); continue; }
        *out_port = p;
        return cand;
    }
    return NULL;
}

int main(void) {
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    char cert[512], key[512];
    snprintf(cert, sizeof(cert), "%s/server1.crt", NL_TEST_CERT_DIR);
    snprintf(key, sizeof(key), "%s/server1.key", NL_TEST_CERT_DIR);
    for (int i = 0; i < BIG_SZ; i++) g_big_body[i] = (char)('a' + (i % 26));

    printf("=== TlsRelayEventTest (6i) ===\n");
    expect("H2 32KiB 短写后不重发", check_backpressure(2));
    expect("H2 96KiB 写满后不截断", check_backpressure(6));
    setenv("NETLEAF_WEB_TLS_EVENT", "1", 1);
    /* 6i 只覆盖 http/1.1 中继：强制上游 ALPN 纯 http/1.1（h2 仍走线程桥） */
    setenv("NETLEAF_DISABLE_UPSTREAM_H2", "1", 1);

    expect("注册 https 扩展（静态解析器）", register_static_https() == 0);

    int up_port = 0, web_port = 0;
    nl_https_server_t* srv = start_upstream(18960, &up_port, cert, key);
    expect("TLS 上游服务端启动", srv != NULL);
    if (!srv) return 1;
    nl_web_server_t* s = start_web(18950, up_port, &web_port);
    expect("Web 引擎(单实例)启动", s != NULL);
    if (!s) { nl_https_server_stop(srv); nl_https_server_destroy(srv); return 1; }
    nl_log_set_callback(log_cb, NULL);
    msleep(150);

    /* a. 基本 GET */
    {
        int c = open_client(web_port);
        expect("a: 客户端建连", c >= 0);
        char buf[4096]; size_t n = 0;
        if (c >= 0) {
            expect("a: 发送 GET", send_get(c, "/hello") == 0);
            n = recv_all_slow(c, buf, sizeof(buf) - 1, 0);
            buf[n] = '\0';
            close(c);
        }
        expect("a: 200 + body", n > 0 && strstr(buf, "200") && strstr(buf, "relay-upstream-ok"));
        expect("a: 日志确认事件中继（非线程移交）", logs_contain("TLS relay event mode"));
    }

    /* b. 大响应 + 慢客户端（remain/EPOLLOUT 补发路径） */
    {
        int c = open_client(web_port);
        expect("b: 客户端建连", c >= 0);
        size_t n = 0;
        if (c >= 0) {
            expect("b: 发送 GET /big", send_get(c, "/big") == 0);
            char* big = (char*)malloc(BIG_SZ + 4096);
            n = recv_all_slow(c, big, BIG_SZ + 4096, 2);   /* 每块 2ms：制造 EAGAIN */
            int body_ok = (n >= BIG_SZ);
            if (body_ok) {
                /* body 位于头之后：找 \r\n\r\n 后校验首尾图案 */
                char* sep = strstr(big, "\r\n\r\n");
                if (sep) {
                    char* body = sep + 4;
                    size_t bl = n - (size_t)(body - big);
                    body_ok = bl >= BIG_SZ &&
                              body[0] == 'a' && body[BIG_SZ - 1] == g_big_body[BIG_SZ - 1] &&
                              memcmp(body, g_big_body, BIG_SZ) == 0;
                } else body_ok = 0;
            }
            expect("b: 512KB 响应完整且图案一致", body_ok);
            free(big);
            close(c);
        }
    }

    /* c. 大请求体 POST（客户端→上游 pend 路径） */
    {
        int c = open_client(web_port);
        expect("c: 客户端建连", c >= 0);
        if (c >= 0) {
            char hdr[256];
            int hn = snprintf(hdr, sizeof(hdr),
                              "POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: %d\r\n"
                              "Connection: close\r\n\r\n", BIG_SZ);
            expect("c: 发送头+512KB body",
                   send_all(c, hdr, (size_t)hn) == 0 && send_all(c, g_big_body, BIG_SZ) == 0);
            char buf[4096];
            size_t n = recv_all_slow(c, buf, sizeof(buf) - 1, 0);
            buf[n] = '\0';
            char want[64];
            snprintf(want, sizeof(want), "got-%d", BIG_SZ);
            expect("c: 上游收齐 body 并回显长度", n > 0 && strstr(buf, want) != NULL);
            close(c);
        }
    }

    /* d. 8 并发 */
    {
        int fds[8];
        int ok_send = 1;
        for (int i = 0; i < 8; i++) {
            fds[i] = open_client(web_port);
            if (fds[i] < 0 || send_get(fds[i], "/hello") != 0) ok_send = 0;
        }
        expect("d: 8 并发建连+发送", ok_send);
        int ok_all = 1;
        for (int i = 0; i < 8; i++) {
            if (fds[i] < 0) { ok_all = 0; continue; }
            char buf[4096];
            size_t n = recv_all_slow(fds[i], buf, sizeof(buf) - 1, 0);
            buf[n] = '\0';
            if (n == 0 || !strstr(buf, "relay-upstream-ok")) ok_all = 0;
            close(fds[i]);
        }
        expect("d: 8 并发全部收到正确响应", ok_all);
    }

    /* e. 半截请求早关 → 槽位回收，后续仍正常 */
    {
        int c = open_client(web_port);
        if (c >= 0) {
            (void)send_all(c, "GET /hel", 8);   /* 半截请求 */
            close(c);
        }
        msleep(300);
        int c2 = open_client(web_port);
        expect("e: 早关后新连接可用", c2 >= 0);
        if (c2 >= 0) {
            (void)send_get(c2, "/hello");
            char buf[4096];
            size_t n = recv_all_slow(c2, buf, sizeof(buf) - 1, 0);
            buf[n] = '\0';
            expect("e: 后续请求正常（无槽/fd 泄漏）", n > 0 && strstr(buf, "relay-upstream-ok"));
            close(c2);
        }
    }

    /* g. h2 上游（ALPN=h2）事件中继：7b 步进出路径
     *（DISABLE_UPSTREAM_H2 置 0 而非 unsetenv：nlh_env_on 只认 '1'/'y'，
     *  unsetenv 会改 environ，与引擎线程的 getenv 并发不安全） */
    {
        setenv("NETLEAF_DISABLE_UPSTREAM_H2", "0", 1);
        int c = open_client(web_port);
        expect("g: h2 客户端建连", c >= 0);
        char buf[8192];
        size_t n = 0;
        if (c >= 0) {
            expect("g: 发送 GET /hello（h2 上游）", send_get(c, "/hello") == 0);
            n = recv_all_slow(c, buf, sizeof(buf) - 1, 0);
            buf[n] = '\0';
            close(c);
        }
        expect("g: h2 事件中继 200 + body",
               n > 0 && strstr(buf, "200") && strstr(buf, "relay-upstream-ok"));
        expect("g: 日志确认 h2 事件模式", logs_contain("TLS h2 relay event mode"));
        /* h2 大响应（验证 DATA 多帧 + 窗口更新路径） */
        int c2 = open_client(web_port);
        size_t n2 = 0;
        if (c2 >= 0) {
            expect("g: 发送 GET /big（h2）", send_get(c2, "/big") == 0);
            char* big = (char*)malloc(BIG_SZ + 4097);
            if (big) {
                n2 = recv_all_slow(c2, big, BIG_SZ + 4096, 0);
                big[n2] = '\0';
            }
            int body_ok = 0;
            if (n2 >= BIG_SZ) {
                char* sep = strstr(big, "\r\n\r\n");
                if (sep) {
                    char* body = sep + 4;
                    body_ok = (n2 - (size_t)(body - big)) == BIG_SZ &&
                              memcmp(body, g_big_body, BIG_SZ) == 0;
                }
            }
            expect("g: h2 512KB 响应完整", body_ok);
            free(big);
            close(c2);
        }
        /* 恢复 http/1.1 保持后续（stop 用例）与既有语义 */
        setenv("NETLEAF_DISABLE_UPSTREAM_H2", "1", 1);   /* 恢复 http/1.1 */
    }

    /* f. 中继在途时 stop：及时返回、不挂死 */
    {
        int c = open_client(web_port);
        expect("f: 慢请求客户端建连", c >= 0);
        if (c >= 0) (void)send_get(c, "/slow");
        for (int i = 0; i < 100 && __atomic_load_n(&g_slow_hits, __ATOMIC_RELAXED) < 1; i++)
            msleep(20);
        expect("f: 上游已进入慢响应（中继在途）",
               __atomic_load_n(&g_slow_hits, __ATOMIC_RELAXED) >= 1);
        long long t0 = now_ms();
        nl_web_stop(s);
        long long dt = now_ms() - t0;
        expect("f: 在途中继 stop 及时返回（<5s）", dt < 5000);
        if (c >= 0) {
            char buf[256];
            (void)recv_all_slow(c, buf, sizeof(buf), 0);   /* 排空/EOF，不挂断言 */
            close(c);
        }
    }
    if (!s) { /* stop 已在 f 中调用；未走到 f 时兜底 */ }
    nl_web_destroy(s);

    nl_log_set_callback(NULL, NULL);
    nl_https_server_stop(srv);
    nl_https_server_destroy(srv);
    unsetenv("NETLEAF_WEB_TLS_EVENT");
    unsetenv("NETLEAF_DISABLE_UPSTREAM_H2");

    if (g_pass != g_total)
        printf("---- captured logs ----\n%s---- end logs ----\n", g_logs);
    printf("\n[%s] 断言 %d 项，通过 %d，失败 %d\n",
           g_pass == g_total ? "汇总: PASS" : "汇总: FAIL",
           g_total, g_pass, g_total - g_pass);
    return g_pass == g_total ? 0 : 1;
}
