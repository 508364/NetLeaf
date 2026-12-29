/*
 * test_http_event.c - 事件驱动明文 HTTP/1.1 与 WS 服务端回归测试
 *
 * 验证 nl_http_server 的 reactor 路径（明文 HTTP/1.1 + 同端口 H1 WS）：
 *   a. keep-alive 连接连续两条请求
 *   b. POST 请求体完整派发、100-continue 场景
 *   c. 多条并发连接互不阻塞
 *   d. 连接：close 语义
 *   e. WS Upgrade/101 与 TEXT 回显
 *   f. 慢客户端分片发送请求头/请求体仍能正确拼接
 *
 * 端口 18997（避开其他测试端口），失败即非零退出。
 */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/time.h>
#ifndef _WIN32
#include <pthread.h>
#include <signal.h>
#endif

#include "netleaf.h"
#include "optimize/netleaf_http.h"
#include "optimize/netleaf_websocket.h"

static int g_total = 0;
static int g_pass = 0;

static double test_now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

#ifndef _WIN32
static int sig_ignored(int sig) {
    struct sigaction sa;
    if (sigaction(sig, NULL, &sa) != 0) return 0;
    return sa.sa_handler == SIG_IGN;
}
#endif

#ifndef _WIN32
/* 慢速滴流服务端：先回状态行/头，再每 100ms 发 1 字节，用于验证请求总时限 */
static void* trickle_server_thread(void* arg) {
    int lfd = *(int*)arg;
    int cfd = accept(lfd, NULL, NULL);
    if (cfd < 0) return NULL;
    const char* head = "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n";
    (void)send(cfd, head, strlen(head), 0);
    for (int i = 0; i < 50; i++) {
        usleep(100 * 1000);
        if (send(cfd, "x", 1, 0) <= 0) break;
    }
    close(cfd);
    return NULL;
}
#endif

static void expect(const char* what, int ok) {
    g_total++;
    if (ok) { g_pass++; printf("  PASS: %s\n", what); }
    else { printf("  FAIL: %s\n", what); }
}

static int g_ws_msg_kind = 0;
static size_t g_ws_msg_len = 0;
static char g_ws_msg[256];

static void on_ws_message(void* conn, const void* data, size_t len, int opcode,
                          void* user_data) {
    (void)user_data;
    g_ws_msg_kind = opcode;
    g_ws_msg_len = len;
    if (len < sizeof(g_ws_msg)) {
        memcpy(g_ws_msg, data, len);
        g_ws_msg[len] = '\0';
    }
    /* 回显：同一帧 POST 回连接 */
    (void)nlh_ws_send(conn, data, len, opcode);
}

static void echo_handler(const nl_http_request_t* req, nl_http_response_t* resp,
                         void* user_data) {
    (void)user_data;
    const char* path = nlh_req_path(req);
    if (path && strcmp(path, "/echo") == 0) {
        const char* body = nlh_req_body(req);
        size_t blen = nlh_req_body_size(req);
        nlh_resp_body(resp, body ? body : "", blen);
        return;
    }
    nlh_resp_body(resp, "ok", 2);
}

/* 连接并发送原始字节，读取直到收到至少 need 字节或超时。 */
static int raw_connect_port(int port, int* out_fd) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv;
    tv.tv_sec = 3;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    *out_fd = fd;
    return 0;
}

static int raw_connect(int* out_fd) {
    return raw_connect_port(18997, out_fd);
}

static int raw_read_until(int fd, char* buf, size_t cap, size_t* out_len,
                          const char* needle) {
    size_t len = 0;
    while (len < cap - 1) {
        ssize_t n = recv(fd, buf + len, cap - 1 - len, 0);
        if (n <= 0) break;
        len += (size_t)n;
        buf[len] = '\0';
        if (strstr(buf, needle)) break;
    }
    *out_len = len;
    return len > 0;
}

static int raw_write_all(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, 0);
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

/* 构造掩码文本帧（客户端→服务端必须掩码）。返回帧长度。 */
static size_t build_client_text_frame(const char* text, size_t len, int first,
                                      unsigned char* out) {
    size_t plen = len;
    out[0] = (unsigned char)((first ? 0x81 : 0x80) | (first ? 0 : 0));
    /* 便于测试把文本长度限制在 125 以内，单字节长度即可。 */
    out[1] = (unsigned char)(0x80 | plen);
    unsigned char mask[4] = {0x12, 0x34, 0x56, 0x78};
    memcpy(out + 2, mask, 4);
    for (size_t i = 0; i < plen; i++)
        out[6 + i] = (unsigned char)text[i] ^ mask[i % 4];
    return 6 + plen;
}

int main(void) {
    printf("=== HTTP Event Server Test ===\n");
#ifndef _WIN32
    signal(SIGPIPE, SIG_DFL);   /* 先恢复默认，验证服务端启动会忽略 SIGPIPE */
#endif
    nl_http_server_t* s = nlh_server_create(18997);
    nlh_server_enable_http2(s, 0);
    nlh_server_set_handler(s, echo_handler, NULL);
    nlh_server_set_ws_handler(s, on_ws_message, NULL, NULL);
    expect("事件服务启动", nl_http_server_start(s) == 0);
#ifndef _WIN32
    expect("HTTP 服务启动后忽略 SIGPIPE", sig_ignored(SIGPIPE));
#endif

    /* a. keep-alive 连续两条请求 + 第二条为 POST */
    {
        int fd = -1;
        expect("keep-alive 连接", raw_connect(&fd) == 0);
        if (fd >= 0) {
            const char* req1 =
                "GET / HTTP/1.1\r\nHost: t\r\nConnection: keep-alive\r\n\r\n";
            expect("keep-alive 发送第一条", raw_write_all(fd, req1, strlen(req1)) == 0);
            char buf[8192]; size_t len = 0;
            raw_read_until(fd, buf, sizeof(buf), &len, "ok");
            expect("keep-alive 第一条 200", strstr(buf, "HTTP/1.1 200") != NULL);
            expect("keep-alive 第一条 body", strstr(buf, "ok") != NULL);

            const char* req2 =
                "POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhello";
            expect("keep-alive 发送第二条", raw_write_all(fd, req2, strlen(req2)) == 0);
            char b2[8192]; size_t l2 = 0;
            raw_read_until(fd, b2, sizeof(b2), &l2, "hello");
            expect("keep-alive 第二条 POST 200", strstr(b2, "HTTP/1.1 200") != NULL);
            expect("keep-alive 第二条 body=hello", strstr(b2, "hello") != NULL);
            close(fd);
        }
    }

    /* b. 分片发送请求头与请求体（慢客户端） */
    {
        int fd = -1;
        expect("分片连接", raw_connect(&fd) == 0);
        if (fd >= 0) {
            const char* hdr =
                "POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 10\r\n\r\n";
            expect("分片发送头前半", raw_write_all(fd, hdr, 20) == 0);
            usleep(20000);
            expect("分片发送头后半", raw_write_all(fd, hdr + 20, strlen(hdr) - 20) == 0);
            usleep(20000);
            expect("分片发送体前半", raw_write_all(fd, "01234", 5) == 0);
            usleep(20000);
            expect("分片发送体后半 + close", 
                   raw_write_all(fd, "56789", 5) == 0);
            char buf[8192]; size_t len = 0;
            raw_read_until(fd, buf, sizeof(buf), &len, "0123456789");
            expect("分片 POST 完整回显", strstr(buf, "0123456789") != NULL);
            close(fd);
        }
    }

    /* c. 并发连接：同时发起 4 个请求 */
    {
        int fds[4] = {-1, -1, -1, -1};
        const char* req =
            "GET / HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
        int ok = 1;
        for (int i = 0; i < 4; i++) {
            if (raw_connect(&fds[i]) != 0) ok = 0;
            else if (raw_write_all(fds[i], req, strlen(req)) != 0) ok = 0;
        }
        expect("并发 4 连接建立", ok);
        for (int i = 0; i < 4; i++) {
            if (fds[i] >= 0) {
                char buf[4096]; size_t len = 0;
                raw_read_until(fds[i], buf, sizeof(buf), &len, "ok");
                expect("并发连接收到 200", strstr(buf, "HTTP/1.1 200") != NULL);
                close(fds[i]);
            }
        }
    }

    /* d. Connection: close 后服务端主动关闭 */
    {
        int fd = -1;
        expect("close 语义连接", raw_connect(&fd) == 0);
        if (fd >= 0) {
            const char* req =
                "GET / HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
            raw_write_all(fd, req, strlen(req));
            char buf[4096];
            size_t rlen = 0;
            raw_read_until(fd, buf, sizeof(buf), &rlen, "ok");
            (void)rlen;
            /* 服务端应在响应后主动关闭：继续读到 recv 返回 0 */
            char tmp[16];
            ssize_t n;
            for (;;) {
                n = recv(fd, tmp, sizeof(tmp), 0);
                if (n <= 0) break;
            }
            expect("Connection: close 服务端关闭连接", n == 0);
            close(fd);
        }
    }

    /* e. WS Upgrade/101 + TEXT 回显（掩码帧） */
    {
        int fd = -1;
        expect("WS 连接建立", raw_connect(&fd) == 0);
        if (fd >= 0) {
            const char* up =
                "GET /ws HTTP/1.1\r\nHost: t\r\nUpgrade: websocket\r\n"
                "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                "Sec-WebSocket-Version: 13\r\n\r\n";
            expect("WS 升级请求发送", raw_write_all(fd, up, strlen(up)) == 0);
            char buf[4096]; size_t len = 0;
            raw_read_until(fd, buf, sizeof(buf), &len, "\r\n\r\n");
            expect("WS 101 Switching Protocols",
                   strstr(buf, "HTTP/1.1 101") != NULL);
            unsigned char frame[128];
            size_t flen = build_client_text_frame("ping-ws", 7, 1, frame);
            expect("WS TEXT 帧发送", raw_write_all(fd, (char*)frame, flen) == 0);
            unsigned char echo[256];
            size_t got = 0;
            while (got < 9) {
                ssize_t n = recv(fd, echo + got, sizeof(echo) - got, 0);
                if (n <= 0) break;
                got += (size_t)n;
            }
            expect("WS 收到回显帧", got > 0);
            /* 服务端帧：首字节 0x81（FIN+TEXT），无掩码 */
            expect("WS 回显帧 TEXT", got > 2 && (echo[0] & 0x0F) == 1);
            expect("WS 回显 payload 正确",
                   got >= 9 && memcmp(echo + 2, "ping-ws", 7) == 0);
            close(fd);
        }
        usleep(50000);
        expect("WS on_message 被调用", g_ws_msg_len == 7 && 
               memcmp(g_ws_msg, "ping-ws", 7) == 0);
    }

    nlh_server_stop(s);
    nlh_server_destroy(s);

    /* f. h2c（明文 HTTP/2）事件驱动路径端到端 */
    {
        int h2port = 18998;
        nl_http_server_t* hs = nlh_server_create(h2port);
        nlh_server_enable_http2(hs, 1);
        nlh_server_set_handler(hs, echo_handler, NULL);
        expect("h2c 事件服务创建", hs != NULL);
        expect("h2c 事件服务启动", hs != NULL && nlh_server_start(hs) == 0);
        int fd = -1;
        expect("h2c 连接建立", raw_connect_port(h2port, &fd) == 0);
        if (fd >= 0) {
            uint8_t req[128];
            size_t n = 0;
            const char preface[24] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
            memcpy(req, preface, 24);
            n = 24;
            /* 空 SETTINGS 帧（客户端必须发） */
            req[n++] = 0; req[n++] = 0; req[n++] = 0;
            req[n++] = NL_H2_FRAME_SETTINGS; req[n++] = 0;
            req[n++] = 0; req[n++] = 0; req[n++] = 0; req[n++] = 0;
            /* HEADERS stream 1：END_HEADERS|END_STREAM，:method GET :path / */
            req[n++] = 0; req[n++] = 0; req[n++] = 2;
            req[n++] = NL_H2_FRAME_HEADERS; req[n++] = 0x05;
            req[n++] = 0; req[n++] = 0; req[n++] = 0; req[n++] = 1;
            req[n++] = 0x82; req[n++] = 0x84;
            expect("h2c 请求发送", raw_write_all(fd, (char*)req, n) == 0);

            uint8_t out[4096];
            size_t out_len = 0;
            int parsed_data = 0;
            while (out_len < sizeof(out)) {
                ssize_t r = recv(fd, out + out_len, sizeof(out) - out_len, 0);
                if (r <= 0) break;
                out_len += (size_t)r;
                size_t off = 0;
                parsed_data = 0;
                while (off + 9 <= out_len) {
                    size_t flen = ((size_t)out[off] << 16) |
                                  ((size_t)out[off + 1] << 8) | out[off + 2];
                    if (off + 9 + flen > out_len) break;
                    if (out[off + 3] == NL_H2_FRAME_DATA && flen > 0)
                        parsed_data = 1;
                    off += 9 + flen;
                }
                if (parsed_data) break;
            }
            expect("h2c 收到 DATA 帧", parsed_data);
            int got_settings = 0, got_headers = 0, got_ok = 0;
            for (size_t off = 0; off + 9 <= out_len; ) {
                size_t flen = ((size_t)out[off] << 16) |
                              ((size_t)out[off + 1] << 8) | out[off + 2];
                if (off + 9 + flen > out_len) break;
                uint8_t type = out[off + 3];
                if (type == NL_H2_FRAME_SETTINGS) got_settings = 1;
                if (type == NL_H2_FRAME_HEADERS) got_headers = 1;
                if (type == NL_H2_FRAME_DATA && flen >= 2 &&
                    memcmp(out + off + 9, "ok", 2) == 0) got_ok = 1;
                off += 9 + flen;
            }
            expect("h2c 服务端 SETTINGS 已发送", got_settings);
            expect("h2c 响应 HEADERS 已发送", got_headers);
            expect("h2c 响应 DATA 含 body=ok", got_ok);
            close(fd);
        }
        if (hs) {
            nlh_server_stop(hs);
            nlh_server_destroy(hs);
        }
    }

#ifdef NL_HTTPS_ENABLE
    /* g. HTTP 客户端 wrapper：限时非阻塞连接（明文 HTTP；域名 / 拒绝 / 不可达） */
    {
        /* 主服务 s 已在上方停止，另起一个明文服务验证客户端连接与请求 */
        nl_http_server_t* cs = nlh_server_create(18996);
        nlh_server_enable_http2(cs, 0);
        nlh_server_set_handler(cs, echo_handler, NULL);
        expect("客户端测试明文服务启动", cs != NULL && nl_http_server_start(cs) == 0);

        double t0 = test_now_ms();
        nl_http_client_t* hc = nlh_client_connect("127.0.0.1", 18996, NULL);
        expect("HTTP 客户端连接明文服务", hc != NULL);
        if (hc) {
            char rbuf[4096];
            size_t body_len = 0;
            int st = nlh_client_request(hc, "GET", "/", NULL, 0, rbuf, sizeof(rbuf), &body_len);
            expect("HTTP 客户端 GET 返回 200", st == 200);
            nlh_client_close(hc);
        }
        expect("HTTP 客户端 IP 连接耗时合理 (<3s)", test_now_ms() - t0 < 3000.0);

        nl_http_client_t* dc = nlh_client_connect("localhost", 18996, NULL);
        expect("HTTP 客户端 localhost 域名连接成功", dc != NULL);
        if (dc) nlh_client_close(dc);

        int dead_port = 0;
        int dl = socket(AF_INET, SOCK_STREAM, 0);
        if (dl >= 0) {
            struct sockaddr_in da;
            memset(&da, 0, sizeof(da));
            da.sin_family = AF_INET;
            da.sin_port = 0;
            da.sin_addr.s_addr = htonl(0x7F000001);
            if (bind(dl, (struct sockaddr*)&da, sizeof(da)) == 0) {
                socklen_t dlen = sizeof(da);
                getsockname(dl, (struct sockaddr*)&da, &dlen);
                dead_port = (int)ntohs(da.sin_port);
            }
            close(dl);
        }
        expect("取得已关闭端口", dead_port > 0);
        if (dead_port > 0) {
            double t1 = test_now_ms();
            nl_http_client_t* fc = nlh_client_connect("127.0.0.1", dead_port, NULL);
            double dms = test_now_ms() - t1;
            expect("HTTP 客户端关闭端口连接失败", fc == NULL);
            expect("HTTP 客户端关闭端口快速失败 (<1s)", dms < 1000.0);
            if (fc) nlh_client_close(fc);
        }

        double t2 = test_now_ms();
        nl_http_client_t* uc = nlh_client_connect("192.0.2.1", 18999, NULL);
        double ums = test_now_ms() - t2;
        if (uc == NULL) expect("HTTP 客户端不可达地址连接失败", 1);
        else printf("  SKIP: 不可达地址 192.0.2.1 连接被环境接受，跳过连接失败断言\n");
        expect("HTTP 客户端不可达地址限时返回 (<7s)", ums < 7000.0);
        if (uc) nlh_client_close(uc);

        /* 静默服务端（listen 但不 accept/不响应）：读超时内请求应失败，
         * 不再无限阻塞或把空响应当作 200。 */
        {
            int slfd = socket(AF_INET, SOCK_STREAM, 0);
            struct sockaddr_in sla;
            memset(&sla, 0, sizeof(sla));
            sla.sin_family = AF_INET;
            sla.sin_port = 0;
            sla.sin_addr.s_addr = htonl(0x7F000001);
            int sl_ok = (slfd >= 0 &&
                         bind(slfd, (struct sockaddr*)&sla, sizeof(sla)) == 0 &&
                         listen(slfd, 4) == 0);
            int sl_port = 0;
            if (sl_ok) {
                socklen_t sll = sizeof(sla);
                getsockname(slfd, (struct sockaddr*)&sla, &sll);
                sl_port = (int)ntohs(sla.sin_port);
            }
            expect("静默服务端端口准备", sl_ok && sl_port > 0);
            if (sl_port > 0) {
                setenv("NETLEAF_HTTP_CLIENT_TIMEOUT_MS", "300", 1);
                nl_http_client_t* sc = nlh_client_connect("127.0.0.1", sl_port, NULL);
                expect("HTTP 客户端连接静默服务端", sc != NULL);
                if (sc) {
                    char sbuf[1024];
                    size_t sbl = 0;
                    double t0s = test_now_ms();
                    int st = nlh_client_request(sc, "GET", "/", NULL, 0, sbuf, sizeof(sbuf), &sbl);
                    double s_ms = test_now_ms() - t0s;
                    expect("HTTP 客户端读超时返回错误", st < 0);
                    expect("HTTP 客户端读超时在限时内返回 (<3s)", s_ms < 3000.0);
                    nlh_client_close(sc);
                }
                unsetenv("NETLEAF_HTTP_CLIENT_TIMEOUT_MS");
            }
            if (slfd >= 0) close(slfd);
        }

        /* 慢速滴流服务端：单次读不超时（每 100ms 有数据 < 300ms 单次超时），
         * 但请求总时限 600ms 应生效，且已收到的部分响应不得返回 200。 */
        {
            int tlfd = socket(AF_INET, SOCK_STREAM, 0);
            struct sockaddr_in tla;
            memset(&tla, 0, sizeof(tla));
            tla.sin_family = AF_INET;
            tla.sin_port = 0;
            tla.sin_addr.s_addr = htonl(0x7F000001);
            int tl_ok = (tlfd >= 0 &&
                         bind(tlfd, (struct sockaddr*)&tla, sizeof(tla)) == 0 &&
                         listen(tlfd, 4) == 0);
            int tl_port = 0;
            if (tl_ok) {
                socklen_t tll = sizeof(tla);
                getsockname(tlfd, (struct sockaddr*)&tla, &tll);
                tl_port = (int)ntohs(tla.sin_port);
            }
            expect("滴流服务端端口准备", tl_ok && tl_port > 0);
            if (tl_port > 0) {
                setenv("NETLEAF_HTTP_CLIENT_TIMEOUT_MS", "300", 1);
                setenv("NETLEAF_HTTP_CLIENT_TOTAL_TIMEOUT_MS", "600", 1);
                pthread_t tt;
                int tstarted = (pthread_create(&tt, NULL, trickle_server_thread, &tlfd) == 0);
                nl_http_client_t* tc = nlh_client_connect("127.0.0.1", tl_port, NULL);
                expect("HTTP 客户端连接滴流服务端", tstarted && tc != NULL);
                if (tc) {
                    char tbuf[1024];
                    size_t tbl = 0;
                    double t0t = test_now_ms();
                    int st = nlh_client_request(tc, "GET", "/", NULL, 0, tbuf, sizeof(tbuf), &tbl);
                    double tms = test_now_ms() - t0t;
                    expect("HTTP 客户端总时限把截断响应当作失败", st < 0);
                    expect("HTTP 客户端总时限在限时内返回 (<3s)", tms < 3000.0);
                    nlh_client_close(tc);
                }
                if (tstarted) {
                    shutdown(tlfd, SHUT_RDWR);
                    pthread_join(tt, NULL);
                }
                unsetenv("NETLEAF_HTTP_CLIENT_TIMEOUT_MS");
                unsetenv("NETLEAF_HTTP_CLIENT_TOTAL_TIMEOUT_MS");
            }
            if (tlfd >= 0) close(tlfd);
        }

        if (cs) { nlh_server_stop(cs); nlh_server_destroy(cs); }
    }
#endif /* NL_HTTPS_ENABLE */

    printf("\n[%s] 断言 %d 项，通过 %d，失败 %d\n",
           g_pass == g_total ? "汇总: PASS" : "汇总: FAIL",
           g_total, g_pass, g_total - g_pass);
    return g_pass == g_total ? 0 : 1;
}
