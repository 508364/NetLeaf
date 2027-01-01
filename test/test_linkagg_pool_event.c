/**
 * @file test_linkagg_pool_event.c
 * @brief 6k：LinkAgg 池服务宿主连接事件化端到端回归（POSIX）
 *
 * NETLEAF_LINKAGG_EVENT=1 时池服务宿主连接不再每连接建线程，由 pool
 * reactor owner 按 FETCH/RESP 协议状态机推进。覆盖（真实跨进程协议，
 * 用 nl_ipc 客户端连 pool endpoint 手工走协议）：
 *   a. FETCH 空池超时 → NONE
 *   b. 客户端请求入池后 FETCH → ITEM 头+数据；RESP 回送 → 客户端收 200
 *   c. FETCH timeout 内 tick 重试取池（请求晚到 300ms 仍能取到）
 *   d. DROP 丢弃请求 → 客户端 503（abort 语义）
 *   e. 多宿主连接并发（4 连接各自 FETCH/RESP 交错）
 *   f. 宿主在途（WAIT_ITEM/已取 ITEM）时 nl_lagg_stop 及时返回
 *
 * 构建：test/CMakeLists.txt（仅 POSIX；Windows 命名管道保持线程模式）。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define _DEFAULT_SOURCE

#include "netleaf_linkagg.h"
#include "netleaf_ipc.h"
#include "netleaf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#error "test_linkagg_pool_event 仅在 POSIX 运行（6k 池事件化 POSIX 首发）"
#else
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

static int g_total = 0, g_pass = 0;
#ifdef __linux__
/* DROP 后仅对第一份 503 注入短写和 EAGAIN，确保可写回调能再入并完成。 */
static int status_stage;
static __thread int status_fd = -1;
ssize_t send(int fd, const void* p, size_t n, int flags) {
    int stage = __atomic_load_n(&status_stage, __ATOMIC_RELAXED);
    if (stage == 1 && n > 12 && !memcmp(p, "HTTP/1.1 503", 12)) {
        status_fd = fd;
        n = 5;
        __atomic_store_n(&status_stage, 2, __ATOMIC_RELAXED);
    } else if (fd == status_fd && stage == 2) {
        __atomic_store_n(&status_stage, 3, __ATOMIC_RELAXED);
        errno = EAGAIN;
        return -1;
    } else if (fd == status_fd && stage == 3) {
        __atomic_store_n(&status_stage, 4, __ATOMIC_RELAXED);
        status_fd = -1;
    }
    return sendto(fd, p, n, flags, NULL, 0);
}
#endif
static int mismatch_logs;
static void capture(nl_log_level_t level, const char* msg, void* arg) {
    (void)arg;
    if (level == NL_LOG_DEBUG && strstr(msg, "LinkAgg: pool protocol mismatch") &&
        strstr(msg, "expected=") && strstr(msg, "received=0,") && !strstr(msg, "private-data"))
        __atomic_add_fetch(&mismatch_logs, 1, __ATOMIC_RELAXED);
}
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

/* ---- 前端 HTTP 客户端 ---- */
static int http_client(int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = inet_addr("127.0.0.1");
    struct timeval tv = {6, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(s, (struct sockaddr*)&a, sizeof(a)) != 0) { close(s); return -1; }
    return s;
}
static int http_get(int s, const char* path) {
    char req[256];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n", path);
    return (n > 0 && send(s, req, (size_t)n, 0) == n) ? 0 : -1;
}
static int read_all(int s, char* buf, int cap) {
    int total = 0;
    while (total < cap - 1) {
        int n = (int)recv(s, buf + total, (size_t)(cap - 1 - total), 0);
        if (n <= 0) break;
        total += n;
    }
    buf[total] = '\0';
    return total;
}

/* ---- 池协议宿主端（nl_ipc 客户端） ---- */
typedef struct { nl_ipc_t* ipc; void* conn; } host_t;

static int host_open(host_t* h, const char* ep) {
    h->ipc = nl_ipc_create(ep);
    h->conn = NULL;
    if (!h->ipc) return -1;
    if (nl_ipc_connect_timeout(h->ipc, &h->conn, 2000) != 0) {
        nl_ipc_destroy(h->ipc); h->ipc = NULL; return -1;
    }
    return 0;
}
static void host_close(host_t* h) {
    if (h->conn) nl_ipc_close(h->conn);
    if (h->ipc) nl_ipc_destroy(h->ipc);
    h->conn = NULL; h->ipc = NULL;
}
static int host_send(host_t* h, const char* s) {
    return nl_ipc_send_timeout(h->conn, s, strlen(s), 2000);
}
/* 收一行（\n 结尾，剥 \r）；带超时 */
static int host_line(host_t* h, char* out, size_t cap, int timeout_ms) {
    size_t n = 0;
    long long deadline = now_ms() + timeout_ms;
    while (n + 1 < cap) {
        char c;
        size_t got = 0;
        int remain = (int)(deadline - now_ms());
        if (remain <= 0) return -1;
        if (nl_ipc_recv_timeout(h->conn, &c, 1, &got, remain) != 0) return -1;
        if (got == 0) return -1;
        if (c == '\n') {
            while (n > 0 && (out[n-1] == '\r' || out[n-1] == ' ')) n--;
            out[n] = '\0';
            return 0;
        }
        out[n++] = c;
    }
    return -1;
}
static int host_exact(host_t* h, char* dst, size_t n, int timeout_ms) {
    size_t done = 0;
    long long deadline = now_ms() + timeout_ms;
    while (done < n) {
        int remain = (int)(deadline - now_ms());
        if (remain <= 0) return -1;
        size_t got = 0;
        if (nl_ipc_recv_timeout(h->conn, dst + done, n - done, &got, remain) != 0) return -1;
        if (got == 0) return -1;
        done += got;
    }
    return 0;
}

/* FETCH → 期待 ITEM；返回 id/len；NONE 返回 0；错误 -1 */
static int host_fetch_item(host_t* h, const char* endpoint, int timeout_ms,
                           unsigned long long* id, size_t* len, char* data, size_t data_cap) {
    char cmd[640];
    snprintf(cmd, sizeof(cmd), "FETCH %s %d\n", endpoint, timeout_ms);
    if (host_send(h, cmd) != 0) return -1;
    char line[640];
    if (host_line(h, line, sizeof(line), timeout_ms + 3000) != 0) return -1;
    if (strcmp(line, "NONE") == 0) return 0;
    unsigned long long i = 0; size_t l = 0;
    if (sscanf(line, "ITEM %llu %zu", &i, &l) != 2) return -1;
    if (l >= data_cap) return -1;
    if (l > 0 && host_exact(h, data, l, 3000) != 0) return -1;
    data[l] = '\0';
    *id = i; *len = l;
    return 1;
}
static int host_resp(host_t* h, unsigned long long id, const char* resp, size_t len) {
    char head[128];
    snprintf(head, sizeof(head), "RESP %llu %zu\n", id, len);
    if (host_send(h, head) != 0) return -1;
    if (len > 0 && nl_ipc_send_timeout(h->conn, resp, len, 2000) != 0) return -1;
    return 0;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    printf("=== LinkAggPoolEventTest (6k) ===\n");
    setenv("NETLEAF_LINKAGG_EVENT", "1", 1);
    nl_log_set_callback(capture, NULL);
    nl_log_set_level(NL_LOG_DEBUG);

    int port = 0;
    nl_lagg_server_t* s = NULL;
    for (int i = 0; i < 8 && !s; i++) {
        port = 18975 + i;
        nl_lagg_server_t* cand = nl_lagg_create(port);
        if (!cand) continue;
        nl_lagg_add_ipc_backend(cand, "ev.a", 1);
        if (nl_lagg_start(cand) == NL_LINKAGG_OK) { s = cand; break; }
        nl_lagg_destroy(cand);
    }
    expect("LinkAgg 服务启动（事件模式）", s != NULL);
    if (!s) return 1;
    const char* ep = nl_lagg_get_pool_endpoint(s, NULL, 0);
    expect("池端点可用", ep != NULL && ep[0] != '\0');
    msleep(150);

    const char* resp200 = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\nEV-OK";

    /* a. FETCH 空池 → NONE */
    {
        host_t h;
        expect("a: 宿主连接", host_open(&h, ep) == 0);
        unsigned long long id = 0; size_t len = 0; char data[8192];
        int rc = host_fetch_item(&h, "ev.a", 300, &id, &len, data, sizeof(data));
        expect("a: 空池 FETCH 返回 NONE", rc == 0);
        host_close(&h);
    }

    /* b. 入池请求 FETCH → ITEM → RESP → 客户端 200 */
    {
        host_t h;
        expect("b: 宿主连接", host_open(&h, ep) == 0);
        int c = http_client(port);
        expect("b: 前端客户端连接", c >= 0);
        expect("b: 发送 GET /ev", c >= 0 && http_get(c, "/ev") == 0);
        unsigned long long id = 0; size_t len = 0; char data[8192];
        int rc = host_fetch_item(&h, "ev.a", 3000, &id, &len, data, sizeof(data));
        expect("b: FETCH 取到 ITEM", rc == 1);
        expect("b: ITEM 数据为前端请求", rc == 1 && len > 0 && strstr(data, "GET /ev") != NULL);
        expect("b: RESP 回送", rc == 1 && host_resp(&h, id, resp200, strlen(resp200)) == 0);
        char buf[1024];
        int n = c >= 0 ? read_all(c, buf, sizeof(buf)) : 0;
        expect("b: 客户端收到 200 + EV-OK", n > 0 && strstr(buf, "200 OK") && strstr(buf, "EV-OK"));
        if (c >= 0) close(c);
        /* 同一宿主连接复用：再走一轮（验证状态机回 PE_LINE） */
        int c2 = http_client(port);
        expect("b2: 复用宿主连接第二轮", c2 >= 0 && http_get(c2, "/ev2") == 0);
        rc = host_fetch_item(&h, "ev.a", 3000, &id, &len, data, sizeof(data));
        expect("b2: 第二轮 ITEM", rc == 1 && strstr(data, "GET /ev2") != NULL);
        expect("b2: 第二轮 RESP", rc == 1 && host_resp(&h, id, resp200, strlen(resp200)) == 0);
        n = c2 >= 0 ? read_all(c2, buf, sizeof(buf)) : 0;
        expect("b2: 第二轮客户端 200", n > 0 && strstr(buf, "EV-OK"));
        if (c2 >= 0) close(c2);

        /* b3: 宿主响应后前端应立即回送，而不是等待 100ms tick。 */
        long long wake_total = 0;
        int wake_ok = 1;
        for (int i = 0; i < 8; i++) {
            int wc = http_client(port);
            if (wc < 0 || http_get(wc, "/wake") != 0) { wake_ok = 0; if (wc >= 0) close(wc); break; }
            msleep(20);   /* 确保请求已入池，只测响应回送阶段 */
            unsigned long long wid = 0; size_t wlen = 0;
            char wdata[8192], wbuf[1024];
            if (host_fetch_item(&h, "ev.a", 3000, &wid, &wlen, wdata, sizeof(wdata)) != 1) {
                wake_ok = 0; close(wc); break;
            }
            long long t0 = now_ms();
            if (host_resp(&h, wid, resp200, strlen(resp200)) != 0) wake_ok = 0;
            int wn = read_all(wc, wbuf, sizeof(wbuf));
            long long dt = now_ms() - t0;
            wake_total += dt;
            if (wn <= 0 || !strstr(wbuf, "EV-OK")) wake_ok = 0;
            close(wc);
        }
        printf("  [INFO] b3: 8 次宿主响应到前端总耗时 %lld ms\n", wake_total);
        expect("b3: 宿主响应即时唤醒前端 (<200ms/8次)", wake_ok && wake_total < 200);
        host_close(&h);
    }

    /* c. FETCH 长 timeout：请求晚到 300ms，tick 重试取池 */
    {
        host_t h;
        expect("c: 宿主连接", host_open(&h, ep) == 0);
        int c = http_client(port);
        expect("c: 前端连接", c >= 0);
        /* 先 FETCH（池空），300ms 后才发请求 */
        char cmd[640];
        snprintf(cmd, sizeof(cmd), "FETCH ev.a 3000\n");
        expect("c: 先 FETCH", host_send(&h, cmd) == 0);
        msleep(300);
        expect("c: 晚到请求", http_get(c, "/late") == 0);
        char line[640] = {0};
        expect("c: tick 重试后收到 ITEM", host_line(&h, line, sizeof(line), 4000) == 0 &&
               strncmp(line, "ITEM ", 5) == 0);
        unsigned long long id = 0; size_t len = 0;
        sscanf(line, "ITEM %llu %zu", &id, &len);
        char data[8192] = {0};
        expect("c: ITEM 数据", len < sizeof(data) && host_exact(&h, data, len, 3000) == 0 &&
               strstr(data, "GET /late") != NULL);
        expect("c: RESP", host_resp(&h, id, resp200, strlen(resp200)) == 0);
        char buf[1024];
        int n = read_all(c, buf, sizeof(buf));
        expect("c: 客户端 200", n > 0 && strstr(buf, "EV-OK"));
        close(c);
        host_close(&h);
    }

    /* c2: 宿主已挂 WAIT_ITEM 时，新请求入池应立即唤醒池事件线程。 */
    {
        host_t h;
        expect("c2: 宿主连接", host_open(&h, ep) == 0);
        long long total = 0;
        int ok = 1;
        for (int i = 0; i < 8; i++) {
            char cmd[64], line[640] = {0};
            snprintf(cmd, sizeof(cmd), "FETCH ev.a 3000\n");
            if (host_send(&h, cmd) != 0) { ok = 0; break; }
            msleep(30);   /* 让宿主进入 WAIT_ITEM */
            int c = http_client(port);
            if (c < 0 || http_get(c, "/wake-item") != 0) { ok = 0; if (c >= 0) close(c); break; }
            long long t0 = now_ms();
            if (host_line(&h, line, sizeof(line), 3000) != 0 || strncmp(line, "ITEM ", 5) != 0) {
                ok = 0; close(c); break;
            }
            total += now_ms() - t0;
            unsigned long long id = 0; size_t len = 0;
            sscanf(line, "ITEM %llu %zu", &id, &len);
            char data[8192], buf[1024];
            if (len >= sizeof(data) || host_exact(&h, data, len, 3000) != 0 ||
                host_resp(&h, id, resp200, strlen(resp200)) != 0) { ok = 0; close(c); break; }
            int n = read_all(c, buf, sizeof(buf));
            if (n <= 0 || !strstr(buf, "EV-OK")) ok = 0;
            close(c);
        }
        printf("  [INFO] c2: 8 次入池唤醒取 ITEM 总耗时 %lld ms\n", total);
        expect("c2: 新请求入池即时唤醒池线程 (<200ms/8次)", ok && total < 200);
        host_close(&h);
    }

    /* d. DROP → 客户端 503 */
    {
        host_t h;
        expect("d: 宿主连接", host_open(&h, ep) == 0);
        int c = http_client(port);
        expect("d: 前端连接", c >= 0 && http_get(c, "/drop") == 0);
        unsigned long long id = 0; size_t len = 0; char data[8192];
        int rc = host_fetch_item(&h, "ev.a", 3000, &id, &len, data, sizeof(data));
        expect("d: ITEM", rc == 1);
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "DROP %llu 0\n", id);
#ifdef __linux__
        __atomic_store_n(&status_stage, 1, __ATOMIC_RELAXED);
#endif
        expect("d: DROP", rc == 1 && host_send(&h, cmd) == 0);
        char buf[1024];
        int n = c >= 0 ? read_all(c, buf, sizeof(buf)) : 0;
        expect("d: 完整且唯一的 503", n > 0 && !strcmp(buf,
               "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"));
#ifdef __linux__
        expect("d: 短写和 EAGAIN 后续发", __atomic_load_n(&status_stage, __ATOMIC_RELAXED) == 4);
#endif
        if (c >= 0) close(c);
        host_close(&h);
    }

    /* 错误 ID 只终止当前宿主连接；下一组验证其他请求仍可完成。 */
    {
        host_t h = {0};
        int c = http_client(port);
        char data[8192], buf[512];
        unsigned long long id = 0;
        size_t len = 0;
        int ok = c >= 0 && host_open(&h, ep) == 0 && http_get(c, "/bad-id") == 0 &&
                 host_fetch_item(&h, "ev.a", 3000, &id, &len, data, sizeof(data)) == 1 && id &&
                 host_send(&h, "RESP 0 0 private-data\n") == 0;
        expect("错误 ID 触发 503", ok && read_all(c, buf, sizeof(buf)) > 0 && strstr(buf, "503"));
        expect("仅记录一次 DEBUG 错序元数据", __atomic_load_n(&mismatch_logs, __ATOMIC_RELAXED) == 1);
        if (c >= 0) close(c);
        host_close(&h);
    }

    /* e. 4 宿主连接并发交错 */
    {
        host_t hs[4];
        int cs[4];
        int ok = 1;
        for (int i = 0; i < 4; i++) {
            if (host_open(&hs[i], ep) != 0) ok = 0;
            cs[i] = http_client(port);
            if (cs[i] < 0 || http_get(cs[i], "/par") != 0) ok = 0;
        }
        expect("e: 4 宿主 + 4 前端就绪", ok);
        int all_ok = 1;
        for (int i = 0; i < 4; i++) {
            unsigned long long id = 0; size_t len = 0; char data[8192];
            int rc = host_fetch_item(&hs[i], "ev.a", 4000, &id, &len, data, sizeof(data));
            if (rc != 1 || host_resp(&hs[i], id, resp200, strlen(resp200)) != 0) all_ok = 0;
        }
        for (int i = 0; i < 4; i++) {
            char buf[1024];
            int n = cs[i] >= 0 ? read_all(cs[i], buf, sizeof(buf)) : 0;
            if (n <= 0 || !strstr(buf, "EV-OK")) all_ok = 0;
            if (cs[i] >= 0) close(cs[i]);
            host_close(&hs[i]);
        }
        expect("e: 4 并发全部 200", all_ok);
    }

    /* f. 在途 stop：WAIT_ITEM + 已取 ITEM 两种状态 */
    {
        host_t h1 = {0}, h2 = {0};
        expect("f: 宿主连接", host_open(&h1, ep) == 0 && host_open(&h2, ep) == 0);
        /* h1 挂 WAIT_ITEM（长 timeout）；h2 取 ITEM 不回 RESP */
        char cmd[640];
        /* h1 用无后端端点：永远空池，确定性挂 WAIT_ITEM（不会抢走 ev.a 的请求） */
        snprintf(cmd, sizeof(cmd), "FETCH ev.z 30000\n");
        expect("f: h1 长 FETCH", host_send(&h1, cmd) == 0);
        int c = http_client(port);
        expect("f: 前端请求", c >= 0 && http_get(c, "/stop") == 0);
        unsigned long long id = 0; size_t len = 0; char data[8192];
        int rc = host_fetch_item(&h2, "ev.a", 3000, &id, &len, data, sizeof(data));
        expect("f: h2 取到 ITEM 不回 RESP", rc == 1);
        long long t0 = now_ms();
        nl_lagg_stop(s);
        long long dt = now_ms() - t0;
        expect("f: 在途 stop 及时返回（<3s）", dt < 3000);
        if (c >= 0) { char buf[512]; (void)read_all(c, buf, sizeof(buf)); close(c); }
        host_close(&h1); host_close(&h2);
    }
    nl_lagg_destroy(s);
    nl_log_set_callback(NULL, NULL);
    unsetenv("NETLEAF_LINKAGG_EVENT");

    printf("\n[%s] 断言 %d 项，通过 %d，失败 %d\n",
           g_pass == g_total ? "汇总: PASS" : "汇总: FAIL",
           g_total, g_pass, g_total - g_pass);
    return g_pass == g_total ? 0 : 1;
}
