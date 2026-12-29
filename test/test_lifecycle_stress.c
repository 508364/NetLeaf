/*
 * test_lifecycle_stress.c - 服务端启停生命周期回归测试
 *
 * 反复 create/start/stop/destroy 覆盖：
 *   - core HTTP 服务端：启动后并发有客户端连接循环，再 stop；
 *   - legacy nl_server（TCP）：多轮启停；
 *   - Web 引擎（nl_web_server）：多轮启停；
 *   - LinkAgg 服务端：多轮启停（关闭池服务，池由 LinkAggPullTest 覆盖）。
 *
 * 把“反复启停验证”固化进 ctest，覆盖 running 原子化后的生命周期路径。
 * POSIX only，端口 19761-19764。
 */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifndef _WIN32
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/time.h>
#endif

#include "netleaf.h"
#include "optimize/netleaf_http.h"
#include "netleaf_linkagg.h"

static int g_total = 0;
static int g_pass = 0;

static void expect(const char* what, int ok) {
    g_total++;
    if (ok) { g_pass++; printf("  PASS: %s\n", what); }
    else { printf("  FAIL: %s\n", what); }
}

#ifndef _WIN32
static double now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

static int g_conn_run = 0;

static void* connector_thread(void* arg) {
    int port = *(int*)arg;
    while (__atomic_load_n(&g_conn_run, __ATOMIC_RELAXED)) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct sockaddr_in a;
            memset(&a, 0, sizeof(a));
            a.sin_family = AF_INET;
            a.sin_port = htons((uint16_t)port);
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            (void)connect(fd, (struct sockaddr*)&a, sizeof(a));
            close(fd);
        }
        usleep(1000);
    }
    return NULL;
}

static void simple_http_handler(const nl_http_request_t* req,
                                nl_http_response_t* resp, void* user_data) {
    (void)req;
    (void)user_data;
    nlh_resp_body(resp, "ok", 2);
}

static void test_http_core_cycles(void) {
    const int port = 19761;
    const int rounds = 8;
    int all_ok = 1;
    double max_stop_ms = 0.0;
    for (int r = 0; r < rounds; r++) {
        nl_http_server_t* s = nlh_server_create(port);
        if (!s) { all_ok = 0; break; }
        nlh_server_set_handler(s, simple_http_handler, NULL);
        if (nlh_server_start(s) != 0) {
            nlh_server_destroy(s);
            all_ok = 0;
            break;
        }
        __atomic_store_n(&g_conn_run, 1, __ATOMIC_RELAXED);
        pthread_t th;
        int th_ok = (pthread_create(&th, NULL, connector_thread, (void*)&port) == 0);
        usleep(20 * 1000);
        double t0 = now_ms();
        nlh_server_stop(s);
        double dt = now_ms() - t0;
        if (dt > max_stop_ms) max_stop_ms = dt;
        __atomic_store_n(&g_conn_run, 0, __ATOMIC_RELAXED);
        if (th_ok) pthread_join(th, NULL);
        nlh_server_destroy(s);
        if (dt > 3000.0) all_ok = 0;
    }
    expect("HTTP core 8 轮启停成功", all_ok);
    {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "HTTP core stop 最长耗时在限时内 (%.1fms)", max_stop_ms);
        expect(msg, max_stop_ms < 3000.0);
    }
}

static void test_legacy_cycles(void) {
    const int rounds = 8;
    int ok = 1;
    for (int r = 0; r < rounds; r++) {
        nl_server_t* s = nl_server_create(NL_PROTO_TCP, 19762);
        if (!s) { ok = 0; break; }
        if (nl_server_start(s) != NL_OK) {
            nl_server_destroy(s);
            ok = 0;
            break;
        }
        usleep(5000);
        nl_server_stop(s);
        nl_server_destroy(s);
    }
    expect("legacy nl_server 8 轮启停成功", ok);
}

static void test_web_cycles(void) {
    const int rounds = 3;
    int ok = 1;
    for (int r = 0; r < rounds; r++) {
        nl_web_server_t* w = nl_web_create(19763);
        if (!w) { ok = 0; break; }
        if (nl_web_start(w) != NL_OK) {
            nl_web_destroy(w);
            ok = 0;
            break;
        }
        usleep(20 * 1000);
        double t0 = now_ms();
        nl_web_stop(w);
        double dt = now_ms() - t0;
        nl_web_destroy(w);
        if (dt > 3000.0) ok = 0;
    }
    expect("Web 引擎 3 轮启停成功且在限时内", ok);
}

static void test_linkagg_cycles(void) {
    const int rounds = 6;
    int ok = 1;
    for (int r = 0; r < rounds; r++) {
        nl_lagg_server_t* l = nl_lagg_create(19764);
        if (!l) { ok = 0; break; }
        (void)nl_lagg_set_pool_service(l, 0);
        if (nl_lagg_start(l) != NL_LINKAGG_OK) {
            nl_lagg_destroy(l);
            ok = 0;
            break;
        }
        usleep(5000);
        nl_lagg_stop(l);
        nl_lagg_destroy(l);
    }
    expect("LinkAgg 6 轮启停成功", ok);
}
#endif

int main(void) {
    printf("=== LifecycleStressTest ===\n");
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
    test_http_core_cycles();
    test_legacy_cycles();
    test_web_cycles();
    test_linkagg_cycles();
#else
    printf("  SKIP: POSIX-only lifecycle stress test\n");
#endif
    printf("\n[%s] 断言 %d 项，通过 %d，失败 %d\n",
           g_pass == g_total ? "汇总: PASS" : "汇总: FAIL",
           g_total, g_pass, g_total - g_pass);
    return g_pass == g_total ? 0 : 1;
}