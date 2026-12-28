/*
 * test_pipeline.c - HTTP 管道化请求回归测试（auto 引擎模式）
 *
 * 背景：Linux 事件引擎在 keep-alive 复用时通过递归 models pr_parse_dispatch
 * 处理 hbuf 中的管道化残留请求；单连接连续 100 个请求（约 2.9KB）一次到达时，
 * 递归深度=请求数，每层栈帧含数 KB 数组（path[4096] 等），超出引擎线程
 * 512KB 栈导致静默崩溃（SIGSEGV，无日志）。本测试直接复现该场景并断言
 * 全部响应完整返回。
 */
#ifndef _WIN32
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netleaf.h"

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <windows.h>
    static void slp_ms(int ms) { Sleep((DWORD)ms); }
    #define nlsock_close closesocket
    typedef SOCKET nlsock_t;
    #define NLSOCK_INVALID INVALID_SOCKET
#else
    #include <sys/socket.h>
    #include <sys/time.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <errno.h>
    #include <signal.h>
    static void slp_ms(int ms) { usleep((useconds_t)ms * 1000u); }
    #define nlsock_close close
    typedef int nlsock_t;
    #define NLSOCK_INVALID (-1)
#endif

static int g_total = 0, g_fail = 0;
static void expect(const char* what, int ok) {
    g_total++;
    if (ok) printf("  PASS: %s\n", what);
    else { g_fail++; printf("  FAIL: %s\n", what); }
}

#ifdef _WIN32
int main(void) {
    printf("PipelineTest: skipped on Windows (recursive dispatch is POSIX engine path)\n");
    return 0;
}
#else

#define PIPE_PORT 19057
#define PIPE_REQ_COUNT 100
#define PIPE_REQ "GET /p HTTP/1.1\r\nHost: t\r\n\r\n"

int main(void) {
    printf("=== PipelineTest: %d pipelined requests on auto engine ===\n", PIPE_REQ_COUNT);
    signal(SIGPIPE, SIG_IGN);

    nl_web_server_t* s = nl_web_create(PIPE_PORT);
    if (!s) { printf("  FAIL: nl_web_create\n"); return 1; }
    /* 不调用 nl_web_set_engine_threads → 默认 auto 伸缩模式 */
    if (nl_web_start(s) != 0) { printf("  FAIL: nl_web_start\n"); nl_web_destroy(s); return 1; }
    nl_web_add_route(s, "/p", "ok", "text/plain");
    slp_ms(150);

    nlsock_t c = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(PIPE_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int connected = 0;
    for (int i = 0; i < 50 && !connected; i++) {
        if (connect(c, (struct sockaddr*)&a, sizeof(a)) == 0) connected = 1;
        else slp_ms(20);
    }
    expect("客户端连接 auto 引擎", connected);
    if (!connected) { nlsock_close(c); nl_web_stop(s); nl_web_destroy(s); return 1; }

    struct timeval tv; tv.tv_sec = 5; tv.tv_usec = 0;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    size_t rl = strlen(PIPE_REQ);
    char* out = (char*)malloc(rl * PIPE_REQ_COUNT);
    if (!out) { printf("  FAIL: malloc\n"); return 1; }
    for (int i = 0; i < PIPE_REQ_COUNT; i++) memcpy(out + rl * i, PIPE_REQ, rl);
    size_t sent = 0, total = rl * PIPE_REQ_COUNT;
    while (sent < total) {
        ssize_t w = send(c, out + sent, total - sent, 0);
        if (w <= 0) { printf("  FAIL: send errno=%d\n", errno); break; }
        sent += (size_t)w;
    }
    expect("全部请求已写入连接", sent == total);
    free(out);

    char buf[8192];
    int responses = 0, bytes = 0;
    char carry[32]; size_t carry_len = 0;
    for (int loops = 0; loops < 200 && responses < PIPE_REQ_COUNT; loops++) {
        ssize_t n = recv(c, buf, sizeof(buf), 0);
        if (n <= 0) { printf("  recv结束 n=%zd errno=%d（已收到 %d/%d 响应）\n",
                             n, errno, responses, PIPE_REQ_COUNT); break; }
        bytes += (int)n;
        /* 跨分片计数：把上次尾部未成行的字节拼到扫描缓冲前 */
        char scan[8192 + 32];
        memcpy(scan, carry, carry_len);
        memcpy(scan + carry_len, buf, (size_t)n);
        size_t sl = carry_len + (size_t)n;
        size_t matched = 0;
        const char* tag = "HTTP/1.1 200";
        size_t tl = 12;
        for (size_t i = 0; i + tl <= sl; i++) {
            if (memcmp(scan + i, tag, tl) == 0) {
                responses++;
                i += tl - 1;
                matched = i + 1;
            }
        }
        /* 保留最后 tl-1 字节避免把跨分片的状态行截断丢掉 */
        carry_len = sl > tl ? tl - 1 : sl;
        memcpy(carry, scan + sl - carry_len, carry_len);
        (void)matched;
    }
    expect("收到全部 100 个响应状态行", responses >= PIPE_REQ_COUNT);
    printf("  info: 收到 %d 个状态行 / %d 字节\n", responses, bytes);

    nlsock_close(c);
    nl_web_stop(s);
    nl_web_destroy(s);
    printf("PipelineTest: %d/%d PASS\n", g_total - g_fail, g_total);
    return g_fail ? 1 : 0;
}
#endif