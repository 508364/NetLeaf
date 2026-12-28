/*
 * test_tls_migration.c - TLS 隧道槽位线程间迁移端到端测试（auto 扩容窗口）
 *
 * 覆盖目标：
 *   a. auto 伸缩模式（engine_threads=0）下，活跃 TLS 上游隧道槽在扩容时被迁移
 *    b. 迁移后隧道会话不中断：两个慢响应客户端在迁移完成后仍收到完整响应
 *    c. 迁移过程有明确日志（TLS 槽迁移 + 迁移完成），确保错误/迁移可见
 *
 * 场景设计（确定性时间窗口）：
 *   - 上游 TLS 服务端 handler 延迟 1200ms 响应，让隧道线程/槽位保持活跃；
 *   - 引擎 auto 模式初始 1 实例；先发起 2 个慢请求（占用 2 个 TLS 槽），
 *     再于 650ms 后发新连接触发扩容（auto 每 500ms 才允许扩容一次）；
 *   - 扩容时源引擎活跃连接数=2（均 TLS），目标空闲槽充足，迁移批量=1，
 *     候选按槽号扫描，必然选中 TLS 槽并走 pr_mig_export_tls；
 *   - 等待慢响应返回，断言两个客户端都收到 200 与 body，且日志出现 TLS 槽迁移。
 *
 * 构建：test/CMakeLists.txt 注册（仅非 Windows 且启用 HTTPS 目标）；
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

#ifdef _WIN32
#error "test_tls_migration 仅在 Linux/macOS 运行（Windows IOCP 无线程间迁移）"
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#endif

/* https 扩展静态链接时的入口与 TLS 会话函数（netleaf_https 导出） */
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
    if (ok) {
        g_pass++;
        printf("  PASS: %s\n", what);
    } else {
        printf("  FAIL: %s\n", what);
    }
}

static void msleep(int ms) { usleep((useconds_t)ms * 1000u); }

/* ---------------- 日志捕获 ---------------- */
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_logs[32768];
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

/* ---------------- 上游 TLS 慢响应服务端 ---------------- */
static volatile int g_upstream_hits = 0;

static void slow_handler(const nl_http_request_t* req,
                         nl_http_response_t* resp, void* user_data) {
    (void)req; (void)user_data;
    __atomic_add_fetch(&g_upstream_hits, 1, __ATOMIC_RELAXED);
    msleep(1200);   /* 保持隧道线程与槽位活跃，覆盖迁移窗口 */
    nlh_resp_status(resp, 200);
    nlh_resp_header(resp, "Content-Type", "text/plain");
    nlh_resp_body(resp, "slow-upstream-ok", 16);
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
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
    struct timeval tv = {6, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int send_get(int fd, const char* path) {
    char req[512];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n", path);
    if (n <= 0 || n >= (int)sizeof(req)) return -1;
    return send(fd, req, (size_t)n, 0) == n ? 0 : -1;
}

static int recv_all(int fd, char* out, int cap) {
    int total = 0;
    while (total < cap - 1) {
        int n = (int)recv(fd, out + total, (size_t)(cap - 1 - total), 0);
        if (n <= 0) break;
        total += n;
    }
    out[total] = '\0';
    return total;
}

/* ---------------- 静态注册 https 扩展（供引擎 TLS 契约解析） ---------------- */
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
    int rc = nl_extension_register(&g_https_static_info);
    if (rc != 0) return -1;
    if (g_https_static_info.init && g_https_static_info.init() != 0) return -1;
    return 0;
}

int main(void) {
    int up_port = 0, web_port = 0;
    char cert[512], key[512];
    snprintf(cert, sizeof(cert), "%s/server1.crt", NL_TEST_CERT_DIR);
    snprintf(key, sizeof(key), "%s/server1.key", NL_TEST_CERT_DIR);

    printf("=== TlsMigrationTest ===\n");

    /* 引擎 TLS 上游依赖 https 扩展契约；测试直接链接 netleaf_https，需手动注册 */
    expect("注册 https 扩展（静态解析器）", register_static_https() == 0);

    /* a. 上游 TLS 慢响应服务端 */
    nl_http_tls_server_cfg_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.cert_file = cert;
    scfg.key_file = key;
    nl_https_server_t* srv = NULL;
    for (int i = 0; i < 5 && !srv; i++) {
        up_port = 18940 + i;
        srv = nl_https_server_create(up_port, &scfg);
    }
    expect("TLS 上游服务端创建", srv != NULL);
    if (!srv) return 1;
    nl_https_server_set_handler(srv, slow_handler, NULL);
    expect("TLS 上游服务端启动", nl_https_server_start(srv) == 0);

    /* b. NetLeaf Web 引擎 auto 模式 + HTTPS 反代路由 */
    nl_web_server_t* s = NULL;
    for (int i = 0; i < 5 && !s; i++) {
        web_port = 18930 + i;
        nl_web_server_t* cand = nl_web_create(web_port);
        if (!cand) continue;
        nl_web_set_engine_threads(cand, 0);   /* 0 = auto 伸缩 */
        char target[64];
        snprintf(target, sizeof(target), "https://127.0.0.1:%d", up_port);
        nl_web_add_proxy(cand, "/slow", target);
        nl_web_add_route(cand, "/health", "ok", "text/plain");
        if (nl_web_start(cand) != 0) {
            nl_web_destroy(cand);
            continue;
        }
        s = cand;
    }
    expect("Web 引擎(auto)启动", s != NULL);
    if (!s) {
        nl_https_server_stop(srv);
        nl_https_server_destroy(srv);
        return 1;
    }
    nl_log_set_callback(log_cb, NULL);
    msleep(150);   /* 等监听/伸缩线程就绪 */
    long long t_start = now_ms();

    /* c. 发起 2 个慢请求：占用源引擎 TLS 槽，隧道保持活跃 ~1.2s */
    int c1 = open_client(web_port);
    int c2 = open_client(web_port);
    expect("客户端 c1 建连", c1 >= 0);
    expect("客户端 c2 建连", c2 >= 0);
    expect("c1 发送 /slow", c1 >= 0 && send_get(c1, "/slow") == 0);
    expect("c2 发送 /slow", c2 >= 0 && send_get(c2, "/slow") == 0);

    /* d. 等两条 TLS 隧道都真正到达上游 handler（槽位已进入 PR_ST_TLS），
     *    再等过 auto 扩容冷却 500ms 后触发新连接到达速率信号。 */
    for (int i = 0; i < 100 && __atomic_load_n(&g_upstream_hits, __ATOMIC_RELAXED) < 2; i++)
        msleep(20);
    expect("两个 TLS 隧道均已进入上游慢响应",
           __atomic_load_n(&g_upstream_hits, __ATOMIC_RELAXED) >= 2);
    long long elapsed = now_ms() - t_start;
    if (elapsed < 650) msleep((int)(650 - elapsed));
    int h1 = open_client(web_port);
    int h2 = open_client(web_port);
    int h3 = open_client(web_port);
    if (h1 >= 0) { send_get(h1, "/health"); }
    if (h2 >= 0) { send_get(h2, "/health"); }
    if (h3 >= 0) { send_get(h3, "/health"); }

    /* e. 等待扩容、迁移与慢响应返回（迁移应发生在隧道结束前） */
    char buf1[4096], buf2[4096];
    int n1 = c1 >= 0 ? recv_all(c1, buf1, sizeof(buf1)) : 0;
    int n2 = c2 >= 0 ? recv_all(c2, buf2, sizeof(buf2)) : 0;

    expect("c1 收到完整响应且含 body",
           n1 > 0 && strstr(buf1, "slow-upstream-ok") != NULL);
    expect("c2 收到完整响应且含 body",
           n2 > 0 && strstr(buf2, "slow-upstream-ok") != NULL);
    expect("日志出现 TLS 隧道槽迁移",
           logs_contain("Web: TLS tunnel slot migrated"));
    expect("日志出现迁移完成",
           logs_contain("Web: migration done"));

    if (h1 >= 0) { char tmp[512]; (void)recv_all(h1, tmp, sizeof(tmp)); close(h1); }
    if (h2 >= 0) { char tmp[512]; (void)recv_all(h2, tmp, sizeof(tmp)); close(h2); }
    if (h3 >= 0) { char tmp[512]; (void)recv_all(h3, tmp, sizeof(tmp)); close(h3); }
    if (c1 >= 0) close(c1);
    if (c2 >= 0) close(c2);

    nl_log_set_callback(NULL, NULL);
    nl_web_stop(s);
    nl_web_destroy(s);
    nl_https_server_stop(srv);
    nl_https_server_destroy(srv);

    /* g. 隧道线程并发上限（可选保护）：上限=1 时第 2 个并发 HTTPS 请求快速 503 */
    {
        nl_https_server_t* srv2 = NULL;
        int up2 = 0;
        for (int i = 0; i < 5 && !srv2; i++) {
            up2 = 18945 + i;
            srv2 = nl_https_server_create(up2, &scfg);
        }
        expect("上限测试上游服务端创建", srv2 != NULL);
        if (srv2) {
            nl_https_server_set_handler(srv2, slow_handler, NULL);
            expect("上限测试上游服务端启动", nl_https_server_start(srv2) == 0);

            setenv("NETLEAF_ENGINE_TLS_THREADS", "1", 1);
            nl_web_server_t* w2 = NULL;
            int web2 = 0;
            for (int i = 0; i < 5 && !w2; i++) {
                web2 = 18935 + i;
                nl_web_server_t* cand = nl_web_create(web2);
                if (!cand) continue;
                nl_web_set_engine_threads(cand, 1);   /* 固定单引擎，便于上限=1 验证 */
                char target2[64];
                snprintf(target2, sizeof(target2), "https://127.0.0.1:%d", up2);
                nl_web_add_proxy(cand, "/slow", target2);
                if (nl_web_start(cand) != 0) { nl_web_destroy(cand); continue; }
                w2 = cand;
            }
            expect("上限测试 Web 服务启动", w2 != NULL);
            if (w2) {
                msleep(150);
                int hits_before = __atomic_load_n(&g_upstream_hits, __ATOMIC_RELAXED);
                int q1 = open_client(web2);
                int q2 = open_client(web2);
                expect("上限测试两客户端建连", q1 >= 0 && q2 >= 0);
                if (q1 >= 0 && q2 >= 0) {
                    (void)send_get(q1, "/slow");
                    (void)send_get(q2, "/slow");
                    char r1[4096], r2[4096];
                    int m1 = recv_all(q1, r1, sizeof(r1));
                    int m2 = recv_all(q2, r2, sizeof(r2));
                    int ok1 = (m1 > 0 && strstr(r1, "slow-upstream-ok") != NULL);
                    int ok2 = (m2 > 0 && strstr(r2, "slow-upstream-ok") != NULL);
                    int lim1 = (m1 > 0 && strstr(r1, "503") != NULL);
                    int lim2 = (m2 > 0 && strstr(r2, "503") != NULL);
                    expect("上限测试：一个请求成功", ok1 != ok2);
                    expect("上限测试：另一个请求被 503 拒绝",
                           (ok1 && lim2) || (ok2 && lim1));
                    int hits = __atomic_load_n(&g_upstream_hits, __ATOMIC_RELAXED) - hits_before;
                    expect("上限测试：上游只被访问 1 次", hits == 1);
                }
                if (q1 >= 0) close(q1);
                if (q2 >= 0) close(q2);
                nl_web_stop(w2);
                nl_web_destroy(w2);
            }
            unsetenv("NETLEAF_ENGINE_TLS_THREADS");
            nl_https_server_stop(srv2);
            nl_https_server_destroy(srv2);
        }
    }

    if (g_pass != g_total) {
        printf("---- captured logs ----\n%s---- end logs ----\n", g_logs);
    }

    printf("\n[%s] 断言 %d 项，通过 %d，失败 %d\n",
           g_pass == g_total ? "汇总: PASS" : "汇总: FAIL",
           g_total, g_pass, g_total - g_pass);
    return g_pass == g_total ? 0 : 1;
}
