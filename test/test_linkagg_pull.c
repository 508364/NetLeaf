/**
 * @file test_linkagg_pull.c
 * @brief 链路聚合反向数据池（宿主主动拉取）回归测试
 *
 * 覆盖：
 *  1. 接入请求进入指定端点的数据池，宿主 pull 后 respond，客户端收到响应；
 *  2. 宿主不拉取时，超时重试一次后返回 503，并把端点标记为异常；
 *  3. 宿主再次拉取并响应后端点恢复健康。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* usleep / setenv 在严格 c99 + glibc 下可见 */
#endif
#define _DEFAULT_SOURCE

#include "netleaf_linkagg.h"
#include "netleaf_ipc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(NL_TEST_TIMER_FAILURE) || defined(NL_TEST_WAIT_FAILURE)
#include "netleaf.h"
#include "../src/common/nl_reactor.h"
/* 仅故障测试可执行文件覆盖动态符号，不给运行库增加测试开关。 */
static int fe_fallback, pool_fallback;
#ifdef NL_TEST_WAIT_FAILURE
static __thread int wait_calls;
int nl_reactor_run_once(nl_reactor_t* r, int timeout_ms) {
    (void)r; (void)timeout_ms;
    if (++wait_calls > 1) { fprintf(stderr,"FAIL: retry after reactor failure\n"); abort(); }
    return NL_REACTOR_FAIL;
}
#define NL_FAILURE_STAGE "wait"
#else
#define NL_FAILURE_STAGE "schedule timer"
uint64_t nl_reactor_call_every(nl_reactor_t* r, int ms, nl_reactor_task_cb cb, void* ud) {
    (void)r; (void)ms; (void)cb; (void)ud;
    return 0;
}
#endif
static void capture_fallback(nl_log_level_t level, const char* msg, void* ud) {
    (void)ud;
    if (level != NL_LOG_WARN || !strstr(msg, "falling back to thread mode")) return;
    if (strstr(msg, "frontend reactor failed to " NL_FAILURE_STAGE))
        __atomic_store_n(&fe_fallback, 1, __ATOMIC_RELAXED);
    if (strstr(msg, "pool reactor failed to " NL_FAILURE_STAGE))
        __atomic_store_n(&pool_fallback, 1, __ATOMIC_RELAXED);
}
#endif

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <windows.h>
    typedef SOCKET test_sock_t;
    #define TEST_SOCK_INVALID INVALID_SOCKET
    #define test_close(s) closesocket(s)
#else
    #include <unistd.h>
    #include <signal.h>
    #include <sys/socket.h>
    #include <sys/time.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    typedef int test_sock_t;
    #define TEST_SOCK_INVALID (-1)
    #define test_close(s) close(s)
#endif

static int net_init(void) {
#ifdef _WIN32
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0 ? 0 : -1;
#else
    return 0;
#endif
}

#ifndef _WIN32
static int sig_ignored(int sig) {
    struct sigaction sa;
    if (sigaction(sig, NULL, &sa) != 0) return 0;
    return sa.sa_handler == SIG_IGN;
}
#endif

static void test_sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    usleep((useconds_t)ms * 1000u);
#endif
}

static double test_now_ms(void) {
#ifdef _WIN32
    return (double)GetTickCount64();
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
#endif
}

static double now_ms_delta(double t0) { return test_now_ms() - t0; }

/* 临时设置/清除连接上限环境变量（传 NULL 清除） */
static void set_max_conns_env(const char* v) {
#ifdef _WIN32
    _putenv_s("NETLEAF_LINKAGG_MAX_CONNS", v ? v : "");
#else
    if (v) setenv("NETLEAF_LINKAGG_MAX_CONNS", v, 1);
    else unsetenv("NETLEAF_LINKAGG_MAX_CONNS");
#endif
}

/* 跨平台 IPC 端点名（POSIX unix socket 路径 / Windows 命名管道路径） */
static void make_ipc_endpoint(char* buf, size_t n, const char* tag) {
#ifdef _WIN32
    snprintf(buf, n, "\\\\.\\pipe\\netleaf_test_%s_%lu", tag,
             (unsigned long)GetCurrentProcessId());
#else
    snprintf(buf, n, "/tmp/netleaf_test_%s_%d.sock", tag, (int)getpid());
#endif
}

static void cleanup_ipc_endpoint(const char* path) {
#ifndef _WIN32
    unlink(path);
#else
    (void)path;
#endif
}

static test_sock_t connect_client(int port) {
    test_sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == TEST_SOCK_INVALID) return TEST_SOCK_INVALID;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (connect(s, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        test_close(s);
        return TEST_SOCK_INVALID;
    }
#ifdef _WIN32
    DWORD tv = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
#else
    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    return s;
}

static int contains_text(const void* data, size_t len, const char* needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || len < nlen) return 0;
    const char* p = (const char*)data;
    for (size_t i = 0; i + nlen <= len; i++) {
        if (memcmp(p + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

static int send_request(test_sock_t s, const char* path) {
    char req[256];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\nHost: test.local\r\nConnection: close\r\n\r\n", path);
    if (n <= 0) return -1;
    size_t sent = 0;
    while (sent < (size_t)n) {
        int w = (int)send(s, req + sent, n - (int)sent, 0);
        if (w <= 0) return -1;
        sent += (size_t)w;
    }
    return 0;
}

static int read_all(test_sock_t s, char* buf, int cap) {
    int total = 0;
    while (total < cap - 1) {
        int n = (int)recv(s, buf + total, cap - 1 - total, 0);
        if (n <= 0) break;
        total += n;
    }
    buf[total] = '\0';
    return total;
}

int main(void) {
#if defined(NL_TEST_TIMER_FAILURE) || defined(NL_TEST_WAIT_FAILURE)
    nl_log_set_callback(capture_fallback, NULL);
#endif
    if (net_init() != 0) {
        printf("FAIL: network init\n");
        return 1;
    }

    /* ---- 0. IPC endpoint 超长拒绝（第212轮：sun_path 截断修复） ---- */
    {
        int ipc_failures = 0;
        char longep[601];
        memset(longep, 'a', sizeof(longep) - 1);
        longep[sizeof(longep) - 1] = '\0';

        /* 600 字符超过所有平台上限（Linux 108 / macOS·Windows 512），必须拒绝 */
        nl_ipc_t* rej = nl_ipc_create(longep);
        if (rej != NULL) {
            printf("FAIL: over-long endpoint (600) should be rejected\n");
            nl_ipc_destroy(rej);
            ipc_failures++;
        }
#ifdef __linux__
        /* 边界：sun_path 含 NUL 共 108，107 字符应接受、108 应拒绝 */
        char edge[109];
        memset(edge, 'b', 107);
        edge[107] = '\0';
        nl_ipc_t* ok = nl_ipc_create(edge);
        if (ok == NULL) {
            printf("FAIL: 107-char endpoint should be accepted on Linux\n");
            ipc_failures++;
        } else {
            nl_ipc_destroy(ok);
        }
        edge[107] = 'b'; /* 108 字符 */
        edge[108] = '\0';
        nl_ipc_t* no = nl_ipc_create(edge);
        if (no != NULL) {
            printf("FAIL: 108-char endpoint should be rejected on Linux\n");
            nl_ipc_destroy(no);
            ipc_failures++;
        }
#endif
        if (ipc_failures == 0) printf("PASS: ipc endpoint length checks\n");
        else printf("FAIL: %d ipc endpoint check(s) failed\n", ipc_failures);
        if (ipc_failures) return 1;
    }

    /* 端口与 test_https_ws(18991)、test_web_engine(18881..)、bench(18925-18927)
     * 错开：原为 18991，与 HttpsWsTest 撞车，`ctest -j` 并行时两者必挂其一 */
    int port = 18960;
    int failures = 0;
#ifndef _WIN32
    signal(SIGPIPE, SIG_DFL);   /* 验证 nl_lagg_start 会忽略 SIGPIPE */
#endif
    nl_lagg_server_t* server = NULL;
    for (int i = 0; i < 5 && !server; i++) {
        server = nl_lagg_create(port + i);
        if (server) {
            if (nl_lagg_start(server) == NL_LINKAGG_OK) {
                port = port + i;
                break;
            }
            nl_lagg_destroy(server);
            server = NULL;
        }
    }
    if (!server) {
        printf("FAIL: cannot start linkagg server\n");
        return 1;
    }
#ifndef _WIN32
    if (!sig_ignored(SIGPIPE)) {
        printf("FAIL: nl_lagg_start did not ignore SIGPIPE\n");
        failures++;
    }
    {
        /* nl_ipc_listen 也应忽略 SIGPIPE（独立使用 IPC 库的场景） */
        char ipc_path[128];
        snprintf(ipc_path, sizeof(ipc_path), "/tmp/netleaf_ipc_sig_%d.sock", (int)getpid());
        nl_ipc_t* ipt = nl_ipc_create(ipc_path);
        signal(SIGPIPE, SIG_DFL);
        int listen_ok = (ipt && nl_ipc_listen(ipt) == 0);
        if (!listen_ok || !sig_ignored(SIGPIPE)) {
            printf("FAIL: nl_ipc_listen did not ignore SIGPIPE\n");
            failures++;
        }
        if (ipt) nl_ipc_destroy(ipt);
        unlink(ipc_path);
    }
    {
        /* nl_ipc_accept_timeout：无客户端时按超时返回 -1，有连接后成功 accept */
        char ipc_path2[128];
        snprintf(ipc_path2, sizeof(ipc_path2), "/tmp/netleaf_ipc_to_%d.sock", (int)getpid());
        nl_ipc_t* srv_ipc = nl_ipc_create(ipc_path2);
        int ok_listen = (srv_ipc && nl_ipc_listen(srv_ipc) == 0);
        if (!ok_listen) { printf("FAIL: ipc timeout listen\n"); failures++; }
        else {
            void* conn = NULL;
            int r0 = nl_ipc_accept_timeout(srv_ipc, &conn, 100);
            if (r0 == 0 || conn != NULL) { printf("FAIL: ipc accept_timeout should timeout\n"); failures++; }
            nl_ipc_t* cli = nl_ipc_create(ipc_path2);
            void* cconn = NULL;
            int cok = (cli && nl_ipc_connect(cli, &cconn) == 0);
            if (!cok) { printf("FAIL: ipc timeout client connect\n"); failures++; }
            void* sconn = NULL;
            int r1 = nl_ipc_accept_timeout(srv_ipc, &sconn, 1000);
            if (r1 != 0 || !sconn) { printf("FAIL: ipc accept_timeout after connect\n"); failures++; }
            if (sconn) nl_ipc_close(sconn);
            if (cconn) nl_ipc_close(cconn);
            if (cli) nl_ipc_destroy(cli);
        }
        if (srv_ipc) nl_ipc_destroy(srv_ipc);
        unlink(ipc_path2);
    }
    {
        /* nl_ipc_connect_timeout：不存在端点快速失败；存在端点成功连接 */
        char bad_path[128];
        snprintf(bad_path, sizeof(bad_path), "/tmp/netleaf_ipc_bad_%d.sock", (int)getpid());
        nl_ipc_t* bad = nl_ipc_create(bad_path);
        void* bconn = NULL;
        int brc = bad ? nl_ipc_connect_timeout(bad, &bconn, 200) : -1;
        if (brc == 0 || bconn != NULL) { printf("FAIL: ipc connect_timeout should fail for missing endpoint\n"); failures++; }
        if (bad) nl_ipc_destroy(bad);
        unlink(bad_path);

        char path3[128];
        snprintf(path3, sizeof(path3), "/tmp/netleaf_ipc_ct_%d.sock", (int)getpid());
        nl_ipc_t* srv3 = nl_ipc_create(path3);
        if (srv3 == NULL || nl_ipc_listen(srv3) != 0) { printf("FAIL: ipc connect_timeout listen\n"); failures++; }
        else {
            nl_ipc_t* cli3 = nl_ipc_create(path3);
            void* cconn3 = NULL;
            int crc = cli3 ? nl_ipc_connect_timeout(cli3, &cconn3, 1000) : -1;
            if (crc != 0 || !cconn3) { printf("FAIL: ipc connect_timeout to listener\n"); failures++; }
            if (cconn3) nl_ipc_close(cconn3);
            if (cli3) nl_ipc_destroy(cli3);
        }
        if (srv3) nl_ipc_destroy(srv3);
        unlink(path3);
    }
    {
        /* nl_ipc_send_timeout / nl_ipc_recv_timeout：收发与超时 */
        char path4[128];
        snprintf(path4, sizeof(path4), "/tmp/netleaf_ipc_io_%d.sock", (int)getpid());
        nl_ipc_t* srv4 = nl_ipc_create(path4);
        if (srv4 == NULL || nl_ipc_listen(srv4) != 0) { printf("FAIL: ipc io listen\n"); failures++; }
        else {
            nl_ipc_t* cli4 = nl_ipc_create(path4);
            void* cconn4 = NULL;
            void* sconn4 = NULL;
            int cok4 = (cli4 && nl_ipc_connect(cli4, &cconn4) == 0);
            int sok4 = (cok4 && nl_ipc_accept_timeout(srv4, &sconn4, 1000) == 0 && sconn4);
            if (!cok4 || !sok4) { printf("FAIL: ipc io connect\n"); failures++; }
            else {
                char rbuf[64];
                size_t rlen = 99;
                int trc = nl_ipc_recv_timeout(sconn4, rbuf, sizeof(rbuf), &rlen, 100);
                if (trc == 0 || rlen != 99) { printf("FAIL: ipc recv_timeout should timeout\n"); failures++; }
                const char* msg = "hello-ipc";
                int src = nl_ipc_send_timeout(cconn4, msg, strlen(msg), 1000);
                if (src != 0) { printf("FAIL: ipc send_timeout\n"); failures++; }
                int rrc = nl_ipc_recv_timeout(sconn4, rbuf, sizeof(rbuf), &rlen, 1000);
                if (rrc != 0 || rlen != strlen(msg) || memcmp(rbuf, msg, rlen) != 0) { printf("FAIL: ipc recv_timeout data\n"); failures++; }
            }
            if (sconn4) nl_ipc_close(sconn4);
            if (cconn4) nl_ipc_close(cconn4);
            if (cli4) nl_ipc_destroy(cli4);
        }
        if (srv4) nl_ipc_destroy(srv4);
        unlink(path4);
    }
#endif

    {
        /* 跨平台 IPC 限时接口回归（Windows 命名管道同样覆盖） */
        char ep[256];
        make_ipc_endpoint(ep, sizeof(ep), "to");
        nl_ipc_t* srv_ipc = nl_ipc_create(ep);
        if (!srv_ipc || nl_ipc_listen(srv_ipc) != 0) {
            printf("FAIL: ipc timeout listen\n");
            failures++;
        } else {
            void* conn = NULL;
            int r0 = nl_ipc_accept_timeout(srv_ipc, &conn, 100);
            if (r0 == 0 || conn != NULL) {
                printf("FAIL: ipc accept_timeout should timeout\n");
                failures++;
            }
            nl_ipc_t* cli = nl_ipc_create(ep);
            void* cconn = NULL;
            int cok = (cli && nl_ipc_connect_timeout(cli, &cconn, 1000) == 0);
            if (!cok) {
                printf("FAIL: ipc timeout client connect\n");
                failures++;
            }
            void* sconn = NULL;
            int r1 = nl_ipc_accept_timeout(srv_ipc, &sconn, 1000);
            if (r1 != 0 || !sconn) {
                printf("FAIL: ipc accept_timeout after connect\n");
                failures++;
            }
            if (sconn && cconn) {
                char rbuf[64];
                size_t rlen = 99;
                int trc = nl_ipc_recv_timeout(sconn, rbuf, sizeof(rbuf), &rlen, 100);
                if (trc == 0 || rlen != 99) {
                    printf("FAIL: ipc recv_timeout should timeout\n");
                    failures++;
                }
                const char* msg = "hello-ipc";
                int src = nl_ipc_send_timeout(cconn, msg, strlen(msg), 1000);
                if (src != 0) {
                    printf("FAIL: ipc send_timeout\n");
                    failures++;
                }
                int rrc = nl_ipc_recv_timeout(sconn, rbuf, sizeof(rbuf), &rlen, 1000);
                if (rrc != 0 || rlen != strlen(msg) ||
                    memcmp(rbuf, msg, rlen) != 0) {
                    printf("FAIL: ipc recv_timeout data\n");
                    failures++;
                }

                /* 对端不读大块数据：限时发送必须按超时返回，不能阻塞 */
                size_t big_len = 4u * 1024u * 1024u;
                char* big = (char*)malloc(big_len);
                if (!big) {
                    printf("FAIL: ipc send_timeout big alloc\n");
                    failures++;
                } else {
                    memset(big, 'x', big_len);
                    double bt0 = test_now_ms();
                    int bsrc = nl_ipc_send_timeout(cconn, big, big_len, 200);
                    double bdt = test_now_ms() - bt0;
                    if (bsrc == 0 || bdt > 2000.0) {
                        printf("FAIL: ipc send_timeout big should timeout in time (rc=%d %.1fms)\n",
                               bsrc, bdt);
                        failures++;
                    }
                    free(big);
                }
            }
            if (sconn) {
                if (nl_ipc_close_nowait(sconn) != 0) {
                    printf("FAIL: ipc close_nowait\n");
                    failures++;
                }
            }
            if (cconn) nl_ipc_close(cconn);
            if (cli) nl_ipc_destroy(cli);
        }
        if (srv_ipc) nl_ipc_destroy(srv_ipc);
        cleanup_ipc_endpoint(ep);
    }
    {
        /* 不存在端点应限时快速失败；存在监听者时 connect_timeout 成功 */
        char ep[256];
        make_ipc_endpoint(ep, sizeof(ep), "bad");
        nl_ipc_t* bad = nl_ipc_create(ep);
        void* bconn = NULL;
        int brc = bad ? nl_ipc_connect_timeout(bad, &bconn, 200) : -1;
        if (brc == 0 || bconn != NULL) {
            printf("FAIL: ipc connect_timeout should fail for missing endpoint\n");
            failures++;
        }
        if (bad) nl_ipc_destroy(bad);
        cleanup_ipc_endpoint(ep);

        char ep2[256];
        make_ipc_endpoint(ep2, sizeof(ep2), "ct");
        nl_ipc_t* srv3 = nl_ipc_create(ep2);
        if (srv3 == NULL || nl_ipc_listen(srv3) != 0) {
            printf("FAIL: ipc connect_timeout listen\n");
            failures++;
        } else {
            nl_ipc_t* cli3 = nl_ipc_create(ep2);
            void* cconn3 = NULL;
            int crc = cli3 ? nl_ipc_connect_timeout(cli3, &cconn3, 1000) : -1;
            if (crc != 0 || !cconn3) {
                printf("FAIL: ipc connect_timeout to listener\n");
                failures++;
            }
            if (cconn3) nl_ipc_close(cconn3);
            if (cli3) nl_ipc_destroy(cli3);
        }
        if (srv3) nl_ipc_destroy(srv3);
        cleanup_ipc_endpoint(ep2);
    }

    if (nl_lagg_add_ipc_backend(server, "node.a", 1) != NL_LINKAGG_OK) {
        printf("FAIL: add backend\n");
        nl_lagg_destroy(server);
        return 1;
    }
    nl_lagg_set_pull_timeout(server, 300, 1); // 总等待 ≈ 600ms 后判定超时

    // ---- 1. 正常拉取 / 响应 ----
    test_sock_t c1 = connect_client(port);
    if (c1 == TEST_SOCK_INVALID || send_request(c1, "/ok") != 0) {
        printf("FAIL: client connect/send\n");
        failures++;
    } else {
        nl_lagg_request_t* req = nl_lagg_pull(server, "node.a", 1500);
        if (!req) {
            printf("FAIL: pull returned NULL\n");
            failures++;
        } else {
            size_t len = 0;
            const void* data = nl_lagg_request_get_data(req, &len);
            if (!data || len == 0 || !contains_text(data, len, "GET /ok")) {
                printf("FAIL: request payload mismatch\n");
                failures++;
            }
            uint64_t id = 0;
            nl_lagg_request_get_id(req, &id);
            const char* resp = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nOK";
            if (nl_lagg_request_respond(req, resp, strlen(resp)) != NL_LINKAGG_OK) {
                printf("FAIL: respond\n");
                failures++;
            }
        }
        char buf[512];
        read_all(c1, buf, sizeof(buf));
        if (strstr(buf, "200 OK") == NULL || strstr(buf, "OK") == NULL) {
            printf("FAIL: client did not receive 200 response: %s\n", buf);
            failures++;
        }
        test_close(c1);
    }

    // ---- 2. 不拉取 → 超时重试后 503，端点标记异常 ----
    test_sock_t c2 = connect_client(port);
    if (c2 == TEST_SOCK_INVALID || send_request(c2, "/timeout") != 0) {
        printf("FAIL: client2 connect/send\n");
        failures++;
    } else {
        char buf[512];
        read_all(c2, buf, sizeof(buf));
        if (strstr(buf, "503") == NULL) {
            printf("FAIL: expected 503 on pull timeout, got: %s\n", buf);
            failures++;
        }
        test_close(c2);
    }
    if (nl_lagg_get_backend_health(server, "node.a") != 0) {
        printf("FAIL: backend should be marked unhealthy after timeout\n");
        failures++;
    }

    // ---- 3. 再次拉取响应后恢复健康 ----
    test_sock_t c3 = connect_client(port);
    if (c3 == TEST_SOCK_INVALID || send_request(c3, "/recover") != 0) {
        printf("FAIL: client3 connect/send\n");
        failures++;
    } else {
        nl_lagg_request_t* req = nl_lagg_pull(server, "node.a", 1500);
        if (!req) {
            printf("FAIL: recovery pull returned NULL\n");
            failures++;
        } else {
            const char* resp = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";
            nl_lagg_request_respond(req, resp, strlen(resp));
        }
        char buf[512];
        read_all(c3, buf, sizeof(buf));
        if (strstr(buf, "204") == NULL) {
            printf("FAIL: expected 204 after recovery, got: %s\n", buf);
            failures++;
        }
        test_close(c3);
    }
    if (nl_lagg_get_backend_health(server, "node.a") != 1) {
        printf("FAIL: backend health not restored\n");
        failures++;
    }

    // ---- 4. 可选连接上限：达到上限后新连接快速 503，且请求不进入数据池 ----
    {
        nl_lagg_server_t* s2 = NULL;
        int port2 = 18970;
        for (int i = 0; i < 5 && !s2; i++) {
            s2 = nl_lagg_create(port2 + i);
            if (s2) {
                if (nl_lagg_start(s2) == NL_LINKAGG_OK) { port2 = port2 + i; break; }
                nl_lagg_destroy(s2);
                s2 = NULL;
            }
        }
        if (!s2) {
            printf("FAIL: cap server start\n");
            failures++;
        } else {
            (void)nl_lagg_add_ipc_backend(s2, "cap.a", 1);
            set_max_conns_env("1");
            test_sock_t a = connect_client(port2);
            if (a == TEST_SOCK_INVALID) {
                printf("FAIL: cap first connect\n");
                failures++;
            } else {
                test_sleep_ms(200);   /* 等 accept 线程把连接计入 active_conns */
                test_sock_t b = connect_client(port2);
                if (b == TEST_SOCK_INVALID) {
                    printf("FAIL: cap second connect\n");
                    failures++;
                } else {
                    (void)send_request(b, "/overcap");
                    /* 若上限失效，B 的请求会进入数据池，pull 能取到 */
                    nl_lagg_request_t* leaked = nl_lagg_pull(s2, "cap.a", 300);
                    if (leaked) {
                        printf("FAIL: over-cap request entered pool\n");
                        failures++;
                        nl_lagg_request_free(leaked);
                    }
                    char buf[512];
                    read_all(b, buf, sizeof(buf));
                    if (!strstr(buf, "503 Service Unavailable") || !strstr(buf, "\r\n\r\n")) {
                        printf("FAIL: expected 503 over conn cap, got: %s\n", buf);
                        failures++;
                    }
                    test_close(b);
                }
                test_close(a);
            }
            set_max_conns_env(NULL);
            nl_lagg_destroy(s2);
        }
    }

    /* ---- 5. 停止时中止等待宿主响应的前端连接，不再等 pull timeout+重试 ---- */
    {
        nl_lagg_server_t* s3 = NULL;
        int port3 = 18975;
        for (int i = 0; i < 5 && !s3; i++) {
            s3 = nl_lagg_create(port3 + i);
            if (s3) {
                if (nl_lagg_start(s3) == NL_LINKAGG_OK) { port3 = port3 + i; break; }
                nl_lagg_destroy(s3);
                s3 = NULL;
            }
        }
        if (!s3) {
            printf("FAIL: stop server start\n");
            failures++;
        } else {
            nl_lagg_set_pull_timeout(s3, 5000, 1);
            (void)nl_lagg_add_ipc_backend(s3, "stop.a", 1);
            test_sock_t sc = connect_client(port3);
            if (sc == TEST_SOCK_INVALID || send_request(sc, "/stop") != 0) {
                printf("FAIL: stop test client connect/send\n");
                failures++;
            } else {
                test_sleep_ms(200);   /* 等连接线程进入等待宿主响应 */
                double t0 = test_now_ms();
                nl_lagg_stop(s3);
                double dt = test_now_ms() - t0;
                if (dt > 2500.0) {
                    printf("FAIL: nl_lagg_stop waited %.0fms (expected < 2500ms)\n", dt);
                    failures++;
                }
                char buf[512];
                (void)read_all(sc, buf, sizeof(buf));
                if (strstr(buf, "503") == NULL) {
                    printf("FAIL: stop-aborted client expected 503, got: %s\n", buf);
                    failures++;
                }
                test_close(sc);
            }
            nl_lagg_destroy(s3);
        }
    }

    /* ---- 6. 停止时中止前端读等待（6d）：半截请求的连接不再等满 3s 空闲预算 ---- */
    {
        nl_lagg_server_t* s4 = NULL;
        int port4 = 18980;
        for (int i = 0; i < 5 && !s4; i++) {
            s4 = nl_lagg_create(port4 + i);
            if (s4) {
                if (nl_lagg_start(s4) == NL_LINKAGG_OK) { port4 = port4 + i; break; }
                nl_lagg_destroy(s4);
                s4 = NULL;
            }
        }
        if (!s4) {
            printf("FAIL: read-stop server start\n");
            failures++;
        } else {
            (void)nl_lagg_add_ipc_backend(s4, "rd.a", 1);
            test_sock_t rc = connect_client(port4);
            if (rc == TEST_SOCK_INVALID) {
                printf("FAIL: read-stop client connect\n");
                failures++;
            } else {
                /* 只发半截头（无 \r\n\r\n），连接线程停在读等待 */
                const char* partial = "GET /half HTTP/1.1\r\nHost: x\r\n";
                (void)send(rc, partial, (int)strlen(partial), 0);
                test_sleep_ms(200);
                double t0 = test_now_ms();
                nl_lagg_stop(s4);
                double dt = now_ms_delta(t0);
                if (dt > 2000.0) {
                    printf("FAIL: stop with half-request waited %.0fms (expected < 2000ms)\n", dt);
                    failures++;
                }
                test_close(rc);
            }
            nl_lagg_destroy(s4);
        }
    }

    nl_lagg_destroy(server);

#if defined(NL_TEST_TIMER_FAILURE) || defined(NL_TEST_WAIT_FAILURE)
    nl_log_set_callback(NULL, NULL);
    if (!__atomic_load_n(&fe_fallback, __ATOMIC_RELAXED) ||
        !__atomic_load_n(&pool_fallback, __ATOMIC_RELAXED)) {
        printf("FAIL: missing frontend or pool fallback warning: %s\n", NL_FAILURE_STAGE);
        failures++;
    }
#endif
    if (failures == 0) {
        printf("PASS: linkagg pull pool tests\n");
        return 0;
    }
    printf("FAIL: %d check(s) failed\n", failures);
    return 1;
}
