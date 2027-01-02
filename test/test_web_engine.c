/*
 * test_web_engine.c - Web 引擎集成测试（P12 测试体系）
 *
 * 覆盖点（每用例独立起服/停服，端口 18881 起递增）：
 *   a. CONTENT 路由：状态码 / Content-Type / body
 *   b. FILE 路由：1MB 文件 Content-Length 与实际 body 字节数一致（流式/零拷贝正确性）
 *   c. REDIRECT 路由：302 + Location 头
 *   d. PROXY 路由：经回环上游（第二个引擎实例）转发拿到上游 body
 *   e. HEAD 请求：有 Content-Length 头但无 body
 *   f. 404：未注册路径
 *   g. 连续独立请求：同一服务器连续 3 次请求全部成功
 *   h. slowloris：半行请求 20 连接 + idle_timeout=2000ms，2.6s 后正常请求仍成功
 *     （服务器未被拖死，空闲槽位已回收）
 *   i. 客户端提前断开：发完完整请求立刻 close，随后正常请求仍成功
 *   j. WS 升级隧道反代：101 切换 + 双向裸字节回显 + 头透传
 *   k. PROXY 目录转发（第195轮）：nginx location 语义——透传 / 最长前缀 /
 *      精确优先 / proxy_pass URI 拼接 / query 保留 / 前缀边界
 *   l. keep-alive 同连接顺序二次请求 + 错误响应固定 close（第204轮缺陷1/5）
 *   m. FILE 流式响应后同连接下一请求非 400（第204轮缺陷2）
 *   n. POST body 分片到达（DRAIN 阶段）后同连接复用（第204轮 body 消费）
 *   q. WS 同端口升级（第206轮：HTTP 与 WS 同一监听端口，101 切帧阶段）
 *
 * 构建：随 test/CMakeLists.txt 注册（WebEngineTest）。
 * 跨平台：POSIX socket + Windows winsock（netleaf.h 内部已含 winsock2.h）。
 */

#ifndef _WIN32
#define _GNU_SOURCE   /* usleep 等 POSIX 扩展 */
#endif

#include "netleaf.h"
/* 第195轮：目录转发的公共层纯逻辑（前缀匹配 / 路径改写）直测 */
#include "../src/common/nl_proxy_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
    #include <windows.h>
    #include <process.h>   /* WS 反代用例的上游线程 */
    #include <direct.h>    /* 第203轮：_mkdir 建目录端点测试目录 */
    static void nl_sleep_ms(int ms) { Sleep((DWORD)ms); }
    /* nl_sock_t 由 netleaf.h 定义（_WIN32 下 = SOCKET） */
    #define NL_SOCK_INVALID INVALID_SOCKET
    #define nl_sock_close closesocket
    #define nl_sock_send send
    #define nl_sock_recv recv
    #define nl_test_mkdir(p) _mkdir(p)
    #define nl_test_rmdir(p) _rmdir(p)
#else
    #include <sys/socket.h>
    #include <sys/time.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <signal.h>
    #include <strings.h>
    #include <fcntl.h>
    #include <time.h>
    #include <pthread.h>   /* WS 反代用例的上游线程 */
    #include <sys/stat.h>  /* 第203轮：mkdir 建目录端点测试目录 */
    static void nl_sleep_ms(unsigned int ms) { usleep(ms * 1000u); }
    /* nl_sock_t 由 netleaf.h 定义（POSIX 下 = int） */
    #define NL_SOCK_INVALID (-1)
    #define nl_sock_close close
    #define nl_sock_send send
    #define nl_sock_recv recv
    #define nl_test_mkdir(p) mkdir(p, 0755)
    #define nl_test_rmdir(p) rmdir(p)
#endif

#define BASE_PORT 18881
#define UPSTREAM_PORT 18999   /* PROXY 用回环上游（第二个引擎实例） */

static int g_total = 0;
static int g_fail  = 0;
static int g_port  = BASE_PORT;

static void expect(const char* what, int ok) {
    g_total++;
    if (ok) {
        printf("  [PASS] %s\n", what);
    } else {
        g_fail++;
        printf("  [FAIL] %s\n", what);
    }
}

/* ------------------------------------------------------------------ */
/* 极简阻塞 HTTP 客户端：connect -> send -> recv 到对端关闭或超时       */
/* 返回总收字节数，-1 表示连接失败。recv 设 5s 超时防挂死。            */
/* ------------------------------------------------------------------ */
static int http_exchange(int port, const char* req, char* out, int out_cap) {
    nl_sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == NL_SOCK_INVALID) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(0x7F000001);   /* 127.0.0.1 */

    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        nl_sock_close(fd);
        return -1;
    }
    /* 接收超时 5s：对端不关连接也不至于挂死测试 */
#ifdef _WIN32
    DWORD rto = 5000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rto, sizeof(rto));
#else
    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif

    if (nl_sock_send(fd, req, (int)strlen(req), 0) <= 0) {
        nl_sock_close(fd);
        return -1;
    }

    int total = 0;
    for (;;) {
        int n = nl_sock_recv(fd, out + total, out_cap - 1 - total, 0);
        if (n <= 0) break;          /* 关闭 / 超时 / 错误：均结束 */
        total += n;
        if (total >= out_cap - 1) break;
    }
    out[total] = '\0';
    nl_sock_close(fd);
    return total;
}

/* 解析响应状态码（失败返回 -1）。 */
static int http_status(const char* resp) {
    int major = 0, minor = 0, code = 0;
    if (sscanf(resp, "HTTP/%d.%d %d", &major, &minor, &code) != 3) return -1;
    return code;
}

/* 定位响应头结束位置（\r\n\r\n 后首字节），失败返回 NULL。 */
static const char* http_body(const char* resp) {
    const char* p = strstr(resp, "\r\n\r\n");
    return p ? p + 4 : NULL;
}

/* 大小写不敏感前缀比较（跨平台小助手）。 */
static int _strnicmp_compat(const char* a, const char* b, size_t n);

/* 查找响应头（大小写不敏感前缀匹配），返回值起始指针或 NULL。 */
static const char* http_header_val(const char* resp, const char* name) {
    const char* p = strstr(resp, "\r\n");
    if (!p) return NULL;
    p += 2;
    size_t nlen = strlen(name);
    while (p && *p) {
        if (_strnicmp_compat(p, name, nlen) == 0) return p + nlen;
        const char* eol = strstr(p, "\r\n");
        if (!eol) return NULL;
        if (eol == p) return NULL;   /* 空行=头结束 */
        p = eol + 2;
    }
    return NULL;
}

static int _strnicmp_compat(const char* a, const char* b, size_t n) {
#ifdef _WIN32
    return _strnicmp(a, b, n);
#else
    return strncasecmp(a, b, n);
#endif
}

/* ------------------------------------------------------------------ */
/* 用例辅助：起一个引擎服务器                                         */
/* ------------------------------------------------------------------ */
static nl_web_server_t* engine_start(int port, int engine_threads, int idle_ms) {
    nl_web_server_t* s = nl_web_create(port);
    if (!s) return NULL;
    if (engine_threads > 0) nl_web_set_engine_threads(s, engine_threads);
    if (idle_ms > 0) nl_web_set_idle_timeout(s, idle_ms);
    if (nl_web_start(s) != 0) {
        nl_web_destroy(s);
        return NULL;
    }
    nl_sleep_ms(150);   /* 等监听就绪 */
    return s;
}

static void engine_stop(nl_web_server_t* s) {
    nl_web_stop(s);
    nl_web_destroy(s);
}

/* ------------------------------------------------------------------ */
/* 用例 a：CONTENT 路由                                                */
/* ------------------------------------------------------------------ */
static void case_content(void) {
    printf("\n[用例] a. CONTENT 路由\n");
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start server", 0); return; }
    nl_web_add_route(s, "/c", "hello-netleaf", "text/plain");
    nl_sleep_ms(50);

    char buf[8192];
    int n = http_exchange(port,
        "GET /c HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("收到响应", n > 0);
    expect("状态码 200", n > 0 && http_status(buf) == 200);
    expect("Content-Type: text/plain",
           n > 0 && strstr(buf, "Content-Type: text/plain") != NULL);
    expect("body 匹配", n > 0 && strstr(buf, "hello-netleaf") != NULL);

    engine_stop(s);
}

/* ------------------------------------------------------------------ */
/* 用例 b：FILE 路由（1MB，Content-Length 与实际 body 一致）           */
/* Windows 基线遗留：nl_web_add_html_file 仅 Linux/macOS 实现，        */
/* netleaf_windows.c 从未提供（bench_web 因此亦标记 NOT WIN32），      */
/* 故 FILE/REDIRECT 用例在 Windows 上条件编译跳过。                    */
/* ------------------------------------------------------------------ */
#ifndef _WIN32
#define FILE_BODY_BYTES (1024 * 1024)

static void case_file(void) {
    printf("\n[用例] b. FILE 路由 1MB\n");
    const char* path = "nl_test_web_1mb.tmp";
    FILE* fp = fopen(path, "wb");
    if (!fp) { expect("创建临时文件", 0); return; }
    char block[4096];
    memset(block, 'A', sizeof(block));
    for (int i = 0; i < FILE_BODY_BYTES / (int)sizeof(block); i++)
        fwrite(block, 1, sizeof(block), fp);
    fclose(fp);

    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start server", 0); remove(path); return; }
    nl_web_add_html_file(s, "/f", path);
    nl_sleep_ms(50);

    char* buf = (char*)malloc(FILE_BODY_BYTES + 8192);
    if (!buf) { expect("malloc", 0); engine_stop(s); remove(path); return; }
    int n = http_exchange(port,
        "GET /f HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, FILE_BODY_BYTES + 8192);
    expect("收到响应", n > 0);
    expect("状态码 200", n > 0 && http_status(buf) == 200);

    const char* body = (n > 0) ? http_body(buf) : NULL;
    if (body) {
        long cl = -1;
        const char* clv = http_header_val(buf, "Content-Length:");
        if (clv) cl = strtol(clv, NULL, 10);
        expect("Content-Length == 1MB", cl == FILE_BODY_BYTES);
        expect("body 实际字节数 == 1MB",
               (long)(n - (body - buf)) == FILE_BODY_BYTES);
    } else {
        expect("解析响应头", 0);
    }
    free(buf);
    engine_stop(s);
    remove(path);
}

static void case_local_error(void) {
    printf("\n[用例] s. 本地 404 错误响应异步输出\n");
    const char* src = "nl_test_local_err_10k.tmp";
    FILE* fp = fopen(src, "wb");
    if (fp) { fputs("x", fp); fclose(fp); }
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start local error server", 0); remove(src); return; }
    nl_web_add_html_file(s, "/missing", src);
    nl_sleep_ms(50);
    remove(src);   /* 注册成功后删除源文件，触发本地 plan 404 */
    char buf[2048];
    int n = http_exchange(port,
        "GET /missing HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("收到响应", n > 0);
    expect("本地缺失文件 404", n > 0 && http_status(buf) == 404);
    expect("404 响应头完整",
           n > 0 && strstr(buf, "Content-Length: 0\r\n") != NULL &&
           strstr(buf, "Connection: close\r\n\r\n") != NULL);
    engine_stop(s);
}

#ifdef NL_TEST_FIRST_WRITE
static void case_parse_error(void) {
    printf("\n[用例] t. 解析错误响应异步输出\n");
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start parse error server", 0); return; }
    nl_sleep_ms(50);
    char buf[2048];
    int n = http_exchange(port, "BADREQUESTLINE\r\n\r\n", buf, sizeof(buf));
    expect("收到响应", n > 0);
    expect("解析错误返回 400", n > 0 && http_status(buf) == 400);
    expect("错误响应正文完整", n > 0 && strstr(buf, "Bad Request") != NULL);
    engine_stop(s);
}
static void case_proxy_502(void) {
    printf("\n[用例] u. 反代失败 502 异步输出\n");
    int dead = g_port++;   /* 未监听端口：回环 connect 被拒 */
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start proxy 502 server", 0); return; }
    char target[64];
    snprintf(target, sizeof(target), "http://127.0.0.1:%d", dead);
    nl_web_add_proxy(s, "/dead", target);
    nl_sleep_ms(50);
    char buf[2048];
    int n = http_exchange(port,
        "GET /dead HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("收到响应", n > 0);
    expect("反代失败返回 502", n > 0 && http_status(buf) == 502);
    expect("502 响应正文完整", n > 0 && strstr(buf, "Bad Gateway") != NULL);
    engine_stop(s);
}
#endif

/* ------------------------------------------------------------------ */
/* 用例 c：REDIRECT 302                                                */
/* ------------------------------------------------------------------ */
static void case_redirect(void) {
    printf("\n[用例] c. REDIRECT 302\n");
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start server", 0); return; }
    nl_web_add_redirect_302(s, "/r", "http://example.com/new");
    nl_sleep_ms(50);

    char buf[4096];
    int n = http_exchange(port,
        "GET /r HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("收到响应", n > 0);
    expect("状态码 302", n > 0 && http_status(buf) == 302);
    expect("Location 头",
           n > 0 && strstr(buf, "Location: http://example.com/new") != NULL);

    engine_stop(s);
}
#else /* _WIN32：API 未实现，提供空用例保持调用点一致 */
static void case_file(void)    { printf("\n[用例] b. FILE 路由 1MB [SKIP: Windows 未实现 nl_web_add_html_file]\n"); }
static void case_redirect(void){ printf("\n[用例] c. REDIRECT 302 [SKIP: Windows 未实现 nl_web_add_redirect_302]\n"); }
static void case_local_error(void){ printf("\n[用例] s. 本地 404 错误响应异步输出 [SKIP: Windows 未实现 nl_web_add_html_file]\n"); }
#endif

/* ------------------------------------------------------------------ */
/* 用例 d：PROXY（回环上游 = 第二个引擎实例的 CONTENT 路由）           */
/* ------------------------------------------------------------------ */
static void case_proxy(void) {
    printf("\n[用例] d. PROXY 经回环上游\n");
    /* 先起上游（简易 CONTENT 服务器）。引擎反代为原路径转发：
     * GET /p 被原样发给上游，故上游需注册同名路径。 */
    nl_web_server_t* up = engine_start(UPSTREAM_PORT, 0, 0);
    if (!up) { expect("start upstream", 0); return; }
    nl_web_add_route(up, "/p", "UPSTREAM-OK", "text/plain");
    nl_sleep_ms(50);

    int port = g_port++;
    char target[64];
    snprintf(target, sizeof(target), "http://127.0.0.1:%d", UPSTREAM_PORT);
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start proxy server", 0); engine_stop(up); return; }
    nl_web_add_proxy(s, "/p", target);
    nl_sleep_ms(50);

    char buf[8192];
    int n = http_exchange(port,
        "GET /p HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("收到响应", n > 0);
    expect("状态码 200", n > 0 && http_status(buf) == 200);
    expect("转发 body 来自上游", n > 0 && strstr(buf, "UPSTREAM-OK") != NULL);

    engine_stop(s);
    engine_stop(up);
}

/* ------------------------------------------------------------------ */
/* 用例 e：HEAD 无 body                                                */
/* ------------------------------------------------------------------ */
static void case_head(void) {
    printf("\n[用例] e. HEAD 无 body\n");
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start server", 0); return; }
    nl_web_add_route(s, "/c", "hello-netleaf", "text/plain");
    nl_sleep_ms(50);

    char buf[4096];
    int n = http_exchange(port,
        "HEAD /c HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("收到响应", n > 0);
    expect("状态码 200", n > 0 && http_status(buf) == 200);
    /* RFC 7231：HEAD 响应头应与 GET 相同，含 Content-Length，只是无 body */
    const char* clv = (n > 0) ? http_header_val(buf, "Content-Length:") : NULL;
    expect("带 Content-Length 头", clv && strtol(clv, NULL, 10) == 13);
    const char* body = (n > 0) ? http_body(buf) : NULL;
    expect("无响应 body", body && *body == '\0');

    engine_stop(s);
}

/* ------------------------------------------------------------------ */
/* 用例 f：404                                                          */
/* ------------------------------------------------------------------ */
static void case_404(void) {
    printf("\n[用例] f. 404 未注册路径\n");
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start server", 0); return; }
    nl_web_add_route(s, "/c", "x", "text/plain");
    nl_sleep_ms(50);

    char buf[4096];
    int n = http_exchange(port,
        "GET /no-such-path HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("收到响应", n > 0);
    expect("状态码 404", n > 0 && http_status(buf) == 404);

    engine_stop(s);
}

/* ------------------------------------------------------------------ */
/* 用例 f2：RFC 3986 端点规范化 + 路径穿越拒绝（第192轮）              */
/* ------------------------------------------------------------------ */
static void case_uri(void) {
    printf("\n[用例] f2. RFC 3986 端点规范化 / 路径穿越\n");
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start server", 0); return; }
    nl_web_add_route(s, "/c", "uri-ok", "text/plain");
    nl_sleep_ms(50);

    char buf[4096];

    /* 1) 带 query 的请求命中路由（规范化剥掉 ?query，旧行为 404） */
    int n = http_exchange(port,
        "GET /c?a=1&b=2 HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("query 剥离后命中路由(200)", n > 0 && http_status(buf) == 200);
    expect("body 来自路由", n > 0 && strstr(buf, "uri-ok") != NULL);

    /* 2) percent-decode 后命中（%63 = 'c'） */
    n = http_exchange(port,
        "GET /%63 HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("percent-decode 命中路由(200)", n > 0 && http_status(buf) == 200);

    /* 3) dot-segment 归一：/./c 与 /x/../c 均归一到 /c */
    n = http_exchange(port,
        "GET /./c HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("dot-segment /./c 归一(200)", n > 0 && http_status(buf) == 200);
    n = http_exchange(port,
        "GET /x/../c HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("dot-segment /x/../c 归一(200)", n > 0 && http_status(buf) == 200);

    /* 4) 越根 ../ 一律拒绝（403/404，绝不 200） */
    n = http_exchange(port,
        "GET /../c HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("越根 /../c 被拒", n > 0 && http_status(buf) != 200);

    /* 5) 反斜杠端点一律 400（Windows 路径分隔符逃逸面） */
    n = http_exchange(port,
        "GET /..\\c HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("反斜杠端点被拒", n > 0 && http_status(buf) != 200);

    engine_stop(s);
}

/* ------------------------------------------------------------------ */
/* 用例 g：连续 3 次独立请求全部成功                                   */
/* ------------------------------------------------------------------ */
static void case_sequential(void) {
    printf("\n[用例] g. 连续独立请求\n");
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 2, 0);   /* 多实例模式（P6，TSan 竞争观测点） */
    if (!s) { expect("start server", 0); return; }
    nl_web_add_route(s, "/c", "seq-ok", "text/plain");
    nl_sleep_ms(50);

    char buf[4096];
    int ok3 = 1;
    for (int i = 0; i < 3; i++) {
        int n = http_exchange(port,
            "GET /c HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
            buf, sizeof(buf));
        if (n <= 0 || http_status(buf) != 200 || !strstr(buf, "seq-ok")) {
            ok3 = 0;
            printf("    第 %d 次请求失败\n", i + 1);
        }
    }
    expect("3 次请求全部 200", ok3);

    engine_stop(s);
}

/* ------------------------------------------------------------------ */
/* 用例 h：slowloris 半行请求 + idle_timeout=2000ms 回收              */
/* ------------------------------------------------------------------ */
static void case_slowloris(void) {
    printf("\n[用例] h. slowloris 空闲回收\n");
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 2000);
    if (!s) { expect("start server", 0); return; }
    nl_web_add_route(s, "/c", "alive", "text/plain");
    nl_sleep_ms(50);

    /* 20 个连接各发半行请求头（无 \r\n\r\n），永远不发完 */
    nl_sock_t socks[20];
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(0x7F000001);
    int opened = 0;
    for (int i = 0; i < 20; i++) {
        socks[i] = socket(AF_INET, SOCK_STREAM, 0);
        if (socks[i] == NL_SOCK_INVALID) continue;
        if (connect(socks[i], (struct sockaddr*)&addr, sizeof(addr)) != 0) {
            nl_sock_close(socks[i]);
            continue;
        }
        const char* partial = "GET /c HTTP/1.1\r\nX-Slow: ";
        nl_sock_send(socks[i], partial, (int)strlen(partial), 0);
        opened++;
    }
    expect("20 个半开连接建立", opened == 20);

    /* 等 idle_timeout(2s) + 扫描节流(~0.5s) + 余量 */
    nl_sleep_ms(3100);

    /* 服务器应仍可正常服务（半开槽位已被回收，未拖死引擎） */
    char buf[4096];
    int n = http_exchange(port,
        "GET /c HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("超时后正常请求仍成功", n > 0 && http_status(buf) == 200);

    for (int i = 0; i < 20; i++)
        if (socks[i] != NL_SOCK_INVALID) nl_sock_close(socks[i]);
    engine_stop(s);
}

/* ------------------------------------------------------------------ */
/* 用例 i：客户端提前断开                                             */
/* ------------------------------------------------------------------ */
static void case_abort(void) {
    printf("\n[用例] i. 客户端提前断开\n");
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start server", 0); return; }
    nl_web_add_route(s, "/c", "still-alive", "text/plain");
    nl_sleep_ms(50);

    /* 发完整请求后立刻关闭（不读响应） */
    nl_sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd != NL_SOCK_INVALID) {
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons((unsigned short)port);
        addr.sin_addr.s_addr = htonl(0x7F000001);
        if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            const char* req = "GET /c HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
            nl_sock_send(fd, req, (int)strlen(req), 0);
        }
        nl_sock_close(fd);
    }
    nl_sleep_ms(200);

    char buf[4096];
    int n = http_exchange(port,
        "GET /c HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("断开后正常请求仍成功", n > 0 && http_status(buf) == 200
           && strstr(buf, "still-alive") != NULL);

    engine_stop(s);
}

/* ------------------------------------------------------------------ */
/* 用例 j：WS 升级隧道反代（101 → 双向裸字节）                          */
/* 上游为手写 TCP 服务：校验 Upgrade / Sec-WebSocket-Key 是否透传，     */
/* 回 101 后把收到的字节原样回显。同时验证：p2 头透传、p3 隧道状态机。  */
/* ------------------------------------------------------------------ */
#define WS_UPSTREAM_PORT 19002

typedef struct {
    int port;
    int ready;
    int saw_upgrade;
    int saw_key;
} ws_up_ctx_t;

#ifdef _WIN32
static unsigned __stdcall ws_upstream_proc(void* p) {
#else
static void* ws_upstream_proc(void* p) {
#endif
    ws_up_ctx_t* ctx = (ws_up_ctx_t*)p;
    nl_sock_t ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == NL_SOCK_INVALID) return 0;
    {
        int yes = 1;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)ctx->port);
    a.sin_addr.s_addr = htonl(0x7F000001);
    if (bind(ls, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(ls, 4) != 0) {
        nl_sock_close(ls);
        return 0;
    }
    ctx->ready = 1;
    nl_sock_t c = accept(ls, NULL, NULL);
    if (c != NL_SOCK_INVALID) {
        char req[4096];
        int n = nl_sock_recv(c, req, (int)sizeof(req) - 1, 0);
        if (n > 0) {
            req[n] = '\0';
            ctx->saw_upgrade = strstr(req, "Upgrade: websocket") != NULL;
            ctx->saw_key = strstr(req, "Sec-WebSocket-Key:") != NULL;
            const char* resp =
                "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                "Sec-WebSocket-Accept: test-accept\r\n\r\n";
            nl_sock_send(c, resp, (int)strlen(resp), 0);
            for (;;) {   /* 原样回显，验证隧道双向 */
                char b[512];
                int m = nl_sock_recv(c, b, (int)sizeof(b), 0);
                if (m <= 0) break;
                if (nl_sock_send(c, b, m, 0) <= 0) break;
            }
        }
        nl_sock_close(c);
    }
    nl_sock_close(ls);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

static void case_ws_proxy(void) {
    printf("\n[用例] j. WS 升级隧道反代\n");
    ws_up_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.port = WS_UPSTREAM_PORT;

#ifdef _WIN32
    HANDLE th = (HANDLE)_beginthreadex(NULL, 0, ws_upstream_proc, &ctx, 0, NULL);
#else
    pthread_t th;
    if (pthread_create(&th, NULL, ws_upstream_proc, &ctx) != 0) {
        expect("启动 WS 上游线程", 0);
        return;
    }
#endif
    nl_sleep_ms(200);

    int port = g_port++;
    char target[64];
    snprintf(target, sizeof(target), "http://127.0.0.1:%d", WS_UPSTREAM_PORT);
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start proxy server", 0); return; }
    nl_web_add_proxy(s, "/ws", target);
    nl_sleep_ms(50);

    nl_sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(0x7F000001);
    int conn_ok = (fd != NL_SOCK_INVALID &&
                   connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0);
    expect("连接反代服务器", conn_ok);
    if (conn_ok) {
#ifdef _WIN32
        DWORD rto = 5000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rto, sizeof(rto));
#else
        struct timeval tv = {5, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
        const char* upreq =
            "GET /ws HTTP/1.1\r\n"
            "Host: t\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n";
        nl_sock_send(fd, upreq, (int)strlen(upreq), 0);

        char resp[4096];
        int total = 0;
        resp[0] = '\0';
        while (total < (int)sizeof(resp) - 1 && !strstr(resp, "\r\n\r\n")) {
            int n = nl_sock_recv(fd, resp + total, (int)sizeof(resp) - 1 - total, 0);
            if (n <= 0) break;
            total += n;
            resp[total] = '\0';
        }
        expect("下游收到 101 Switching Protocols",
               strstr(resp, "101 Switching Protocols") != NULL);
        expect("101 响应头透传 Upgrade",
               strstr(resp, "Upgrade: websocket") != NULL);

        /* 隧道建立后双向裸字节：发什么回什么 */
        const char* ping = "PING-PONG-123";
        nl_sock_send(fd, ping, (int)strlen(ping), 0);
        char echo[512];
        int et = 0;
        echo[0] = '\0';
        while (et < (int)sizeof(echo) - 1 && et < (int)strlen(ping)) {
            int n = nl_sock_recv(fd, echo + et, (int)sizeof(echo) - 1 - et, 0);
            if (n <= 0) break;
            et += n;
            echo[et] = '\0';
        }
        expect("隧道双向回显", strcmp(echo, ping) == 0);
        nl_sock_close(fd);
    }

#ifdef _WIN32
    if (th) { WaitForSingleObject(th, 5000); CloseHandle(th); }
#else
    pthread_join(th, NULL);
#endif
    expect("上游收到 Upgrade 头（请求头透传）", ctx.saw_upgrade);
    expect("上游收到 Sec-WebSocket-Key", ctx.saw_key);
    engine_stop(s);
}

/* ------------------------------------------------------------------ */
/* 用例 k：PROXY 目录转发（第195轮，nginx location 语义）              */
/* 上游 = 回显请求行的极简 TCP 线程：body 即上游收到的请求行，          */
/* 由此直接断言透传 / 前缀剥离 / URI 拼接 / query 保留 / 优先级。        */
/* ------------------------------------------------------------------ */
#define DIR_UPSTREAM_PORT 19003

typedef struct {
    int port;
    volatile int stop;
    int ready;
} dir_up_ctx_t;

#ifdef _WIN32
static unsigned __stdcall dir_upstream_proc(void* p) {
#else
static void* dir_upstream_proc(void* p) {
#endif
    dir_up_ctx_t* ctx = (dir_up_ctx_t*)p;
    nl_sock_t ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == NL_SOCK_INVALID) return 0;
    {
        int yes = 1;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)ctx->port);
    a.sin_addr.s_addr = htonl(0x7F000001);
    if (bind(ls, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(ls, 8) != 0) {
        nl_sock_close(ls);
        return 0;
    }
    ctx->ready = 1;
    while (!ctx->stop) {
        nl_sock_t c = accept(ls, NULL, NULL);
        if (c == NL_SOCK_INVALID) break;
        if (ctx->stop) { nl_sock_close(c); break; }
        char req[4096];
        int n = nl_sock_recv(c, req, (int)sizeof(req) - 1, 0);
        if (n > 0) {
            req[n] = '\0';
            char* eol = strstr(req, "\r\n");
            if (eol) *eol = '\0';            /* 只回显请求行（方法+路径+版本） */
            int bl = (int)strlen(req);
            char resp[4608];
            int hn = snprintf(resp, sizeof(resp),
                "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                "Content-Length: %d\r\nConnection: close\r\n\r\n", bl);
            if (hn > 0 && hn + bl < (int)sizeof(resp)) {
                memcpy(resp + hn, req, (size_t)bl);
                nl_sock_send(c, resp, hn + bl, 0);
            }
        }
        nl_sock_close(c);   /* Connection: close：每请求一条上游连接 */
    }
    nl_sock_close(ls);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

/* 发一个 GET 并断言上游回显的请求行（即上游实际收到的请求行）。 */
static void dir_req_expect(int port, const char* path, const char* want_line) {
    char req[512], buf[8192], name[160];
    snprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n", path);
    int n = http_exchange(port, req, buf, sizeof(buf));
    const char* body = (n > 0) ? http_body(buf) : NULL;
    int ok = (body != NULL && strcmp(body, want_line) == 0);
    snprintf(name, sizeof(name), "上游收到请求行 [%s] == [%s]", path, want_line);
    if (!ok)
        printf("    实得: %s\n", body ? body : "(无响应体)");
    expect(name, ok);
}

static void case_proxy_dir(void) {
    printf("\n[用例] k. PROXY 目录转发（nginx location 语义）\n");

    /* ---- 纯逻辑快检（公共层，无需起服） ---- */
    char rb[256];
    expect("前缀匹配: /api/ 命中 /api/echo",
           nl_px_path_match_prefix("/api/", "/api/echo") == 1);
    expect("前缀匹配: /api/ 不命中 /apifoo",
           nl_px_path_match_prefix("/api/", "/apifoo") == 0);
    expect("前缀匹配: 双方剥 query",
           nl_px_path_match_prefix("/api/", "/api/echo?x=1") == 1);
    expect("改写: 剥前缀+拼URI+保query",
           nl_px_dir_rewrite("/api/", 1, "/v1/", "/api/foo?a=1", rb, sizeof(rb)) > 0 &&
           strcmp(rb, "/v1/foo?a=1") == 0);
    expect("改写: up_uri 空=原样透传",
           nl_px_dir_rewrite("/api/", 1, "", "/api/foo?a=1", rb, sizeof(rb)) > 0 &&
           strcmp(rb, "/api/foo?a=1") == 0);
    expect("改写: 字面前缀不匹配→安全回退",
           nl_px_dir_rewrite("/api/", 1, "/v1/", "/apifoo", rb, sizeof(rb)) > 0 &&
           strcmp(rb, "/apifoo") == 0);

    /* ---- 端到端：回显上游 ---- */
    dir_up_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.port = DIR_UPSTREAM_PORT;
#ifdef _WIN32
    HANDLE th = (HANDLE)_beginthreadex(NULL, 0, dir_upstream_proc, &ctx, 0, NULL);
#else
    pthread_t th;
    if (pthread_create(&th, NULL, dir_upstream_proc, &ctx) != 0) {
        expect("启动目录回显上游线程", 0);
        return;
    }
#endif
    for (int i = 0; i < 100 && !ctx.ready; i++) nl_sleep_ms(10);
    if (!ctx.ready) {
        expect("回显上游就绪", 0);
        ctx.stop = 1;
#ifdef _WIN32
        if (th) { WaitForSingleObject(th, 5000); CloseHandle(th); }
#else
        pthread_join(th, NULL);
#endif
        return;
    }

    char target[80], target_v2[96], target_ex[96];
    snprintf(target, sizeof(target), "http://127.0.0.1:%d", DIR_UPSTREAM_PORT);
    snprintf(target_v2, sizeof(target_v2), "%s/v2/", target);
    snprintf(target_ex, sizeof(target_ex), "%s/exact/", target);

    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) {
        expect("start proxy server", 0);
        ctx.stop = 1;
        nl_sock_t w = socket(AF_INET, SOCK_STREAM, 0);   /* 唤醒 accept 后 join */
        if (w != NL_SOCK_INVALID) nl_sock_close(w);
#ifdef _WIN32
        if (th) { WaitForSingleObject(th, 5000); CloseHandle(th); }
#else
        pthread_join(th, NULL);
#endif
        return;
    }
    nl_web_add_proxy_dir(s, "/api/", target);            /* 不带 URI：原样透传 */
    nl_web_add_proxy_dir(s, "/api/v2/", target_v2);      /* 带 URI：剥前缀拼接 */
    nl_sleep_ms(50);

    /* 1) 透传：不带 URI 的目录路由原样转发完整路径（含 query） */
    dir_req_expect(port, "/api/echo", "GET /api/echo HTTP/1.1");

    /* 2) 最长前缀 + URI 拼接 + query 保留：/api/v2/x?a=1 → 上游 /v2/x?a=1 */
    dir_req_expect(port, "/api/v2/x?a=1", "GET /v2/x?a=1 HTTP/1.1");

    /* 3) 精确 > 最长前缀：精确路由剥整段拼 URI，/api/v2/x → 上游 /exact/ */
    nl_web_add_proxy(s, "/api/v2/x", target_ex);
    nl_sleep_ms(50);
    dir_req_expect(port, "/api/v2/x", "GET /exact/ HTTP/1.1");

    /* 4) 前缀边界：/api/ 不吞 /apifoo（nginx location 前缀字面语义） */
    {
        char buf[4096];
        int n = http_exchange(port,
            "GET /apifoo HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
            buf, sizeof(buf));
        expect("前缀边界: /api/ 不匹配 /apifoo（404）",
               n > 0 && http_status(buf) == 404);
    }

    engine_stop(s);

    /* 停上游：置位 + 本地 connect 唤醒阻塞中的 accept */
    ctx.stop = 1;
    {
        nl_sock_t w = socket(AF_INET, SOCK_STREAM, 0);
        if (w != NL_SOCK_INVALID) {
            struct sockaddr_in a;
            memset(&a, 0, sizeof(a));
            a.sin_family = AF_INET;
            a.sin_port = htons((unsigned short)DIR_UPSTREAM_PORT);
            a.sin_addr.s_addr = htonl(0x7F000001);
            connect(w, (struct sockaddr*)&a, sizeof(a));
            nl_sock_close(w);
        }
    }
#ifdef _WIN32
    if (th) { WaitForSingleObject(th, 5000); CloseHandle(th); }
#else
    pthread_join(th, NULL);
#endif
}

/* ------------------------------------------------------------------ */
/* 第203轮用例：DIR 端点（端点即根，../ clamp 不逃逸）                 */
/* ------------------------------------------------------------------ */
static void dir_write_text(const char* path, const char* content) {
    FILE* fp = fopen(path, "wb");
    if (!fp) return;
    fwrite(content, 1, strlen(content), fp);
    fclose(fp);
}

/* 发一个请求并返回状态码（连接失败 = -1）。 */
static int dir_get_status(int port, const char* path, char* buf, int buf_cap,
                          const char* method) {
    char req[512];
    snprintf(req, sizeof(req),
             "%s %s HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
             method, path);
    int n = http_exchange(port, req, buf, buf_cap);
    return (n > 0) ? http_status(buf) : -1;
}

static void case_dir_endpoint(void) {
    printf("\n[用例] l. DIR 端点（文件/目录即端点根，../ clamp）\n");

    /* 布置：目录端点根 + 其中文件/子目录 + 端点外同名诱饵文件 */
    nl_test_mkdir("nl_test_web_dir");
    nl_test_mkdir("nl_test_web_dir/sub");
    dir_write_text("nl_test_web_dir/index.html", "INDEX-OK");
    dir_write_text("nl_test_web_dir/page.html", "PAGE-OK");
    dir_write_text("nl_test_web_dir/sub/inner.txt", "INNER-OK");
    dir_write_text("nl_test_single.txt", "SINGLE-OK");
    dir_write_text("nl_test_outside.txt", "OUTSIDE-SECRET");   /* 端点外文件 */

    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start server", 0); return; }

    expect("注册目录端点 /d", nl_web_add_dir(s, "/d", "nl_test_web_dir") == 0);
    expect("注册文件端点 /single", nl_web_add_dir(s, "/single", "nl_test_single.txt") == 0);
    /* 对照路由：/dx 不得被 /d 吞掉（前缀边界） */
    expect("注册对照路由 /dx", nl_web_add_route(s, "/dx", "dx-content", "text/plain") == 0);
    /* 非法端点：根 / 与非绝对前缀必须被拒 */
    expect("拒绝根端点 /", nl_web_add_dir(s, "/", "nl_test_web_dir") != 0);
    expect("拒绝非绝对前缀", nl_web_add_dir(s, "bad", "nl_test_web_dir") != 0);
    nl_sleep_ms(50);

    char buf[8192];
    const char* body;

    /* 1) 目录根：/d/ 与 /d 均服务 index.html */
    int st = dir_get_status(port, "/d/", buf, sizeof(buf), "GET");
    body = http_body(buf);
    expect("GET /d/ → 200 index.html", st == 200 && body && strstr(body, "INDEX-OK"));
    st = dir_get_status(port, "/d", buf, sizeof(buf), "GET");
    body = http_body(buf);
    expect("GET /d → 200 index.html", st == 200 && body && strstr(body, "INDEX-OK"));
    expect("GET /d/ Content-Type: text/html",
           strstr(buf, "Content-Type: text/html") != NULL);

    /* 2) 端点内普通文件 + 子目录 */
    st = dir_get_status(port, "/d/page.html", buf, sizeof(buf), "GET");
    body = http_body(buf);
    expect("GET /d/page.html → 200", st == 200 && body && strstr(body, "PAGE-OK"));
    st = dir_get_status(port, "/d/sub/inner.txt", buf, sizeof(buf), "GET");
    body = http_body(buf);
    expect("GET /d/sub/inner.txt → 200", st == 200 && body && strstr(body, "INNER-OK"));

    /* 3) ../ clamp：端点内上跳等价于端点根解释，不逃逸 */
    st = dir_get_status(port, "/d/../page.html", buf, sizeof(buf), "GET");
    body = http_body(buf);
    expect("GET /d/../page.html → 端点内 200（clamp）",
           st == 200 && body && strstr(body, "PAGE-OK"));
    st = dir_get_status(port, "/d/../../page.html", buf, sizeof(buf), "GET");
    body = http_body(buf);
    expect("GET /d/../../page.html → 端点内 200（越根 .. 忽略）",
           st == 200 && body && strstr(body, "PAGE-OK"));

    /* 4) 越界不逃逸：../ 想拿端点外文件，clamp 后仍在端点内 → 404 且无泄露 */
    st = dir_get_status(port, "/d/../nl_test_outside.txt", buf, sizeof(buf), "GET");
    expect("GET /d/../nl_test_outside.txt → 404（不逃逸端点）", st == 404);
    expect("响应体不含端点外内容",
           strstr(buf, "OUTSIDE-SECRET") == NULL);

    /* 5) 文件端点：任意余段均服务该文件 */
    st = dir_get_status(port, "/single", buf, sizeof(buf), "GET");
    body = http_body(buf);
    expect("GET /single → 200 该文件", st == 200 && body && strstr(body, "SINGLE-OK"));
    st = dir_get_status(port, "/single/anything/deep?x=1", buf, sizeof(buf), "GET");
    body = http_body(buf);
    expect("GET /single/anything/deep?x=1 → 200 该文件",
           st == 200 && body && strstr(body, "SINGLE-OK"));

    /* 6) 前缀边界：/dx 不被 /d 吞 */
    st = dir_get_status(port, "/dx", buf, sizeof(buf), "GET");
    body = http_body(buf);
    expect("GET /dx → 200 对照路由（不被 /d 吞）",
           st == 200 && body && strstr(body, "dx-content"));

    /* 7) 端点内不存在 → 404 */
    st = dir_get_status(port, "/d/nonexist.txt", buf, sizeof(buf), "GET");
    expect("GET /d/nonexist.txt → 404", st == 404);

    /* 8) HEAD：200 且无响应体 */
    st = dir_get_status(port, "/d/page.html", buf, sizeof(buf), "HEAD");
    body = http_body(buf);
    expect("HEAD /d/page.html → 200 无 body",
           st == 200 && body && body[0] == '\0');

    engine_stop(s);

    /* 清理布置的临时文件/目录 */
    remove("nl_test_web_dir/index.html");
    remove("nl_test_web_dir/page.html");
    remove("nl_test_web_dir/sub/inner.txt");
    nl_test_rmdir("nl_test_web_dir/sub");
    nl_test_rmdir("nl_test_web_dir");
    remove("nl_test_single.txt");
    remove("nl_test_outside.txt");
}

/* ------------------------------------------------------------------ */
/* 第204轮：keep-alive 长连接状态机用例（缺陷1/2/5）                    */
/* ------------------------------------------------------------------ */

/* 按 Content-Length 收满一个完整响应（不依赖对端关闭；头分段到达安全）。
 * 返回总字节数；连接错误且一字节未收到时返回 <=0。 */
static int http_recv_full(nl_sock_t fd, char* out, int cap) {
    int total = 0;
    out[0] = '\0';
    /* 阶段1：等 \r\n\r\n（响应头完整） */
    while (total < cap - 1 && !strstr(out, "\r\n\r\n")) {
        int n = nl_sock_recv(fd, out + total, cap - 1 - total, 0);
        if (n <= 0) return total > 0 ? total : n;
        total += n;
        out[total] = '\0';
    }
    if (!strstr(out, "\r\n\r\n")) return total;
    /* 阶段2：头已完整，解析 Content-Length（无则按 0：204/空 body） */
    long cl = 0;
    const char* clv = http_header_val(out, "Content-Length:");
    if (clv) cl = strtol(clv, NULL, 10);
    const char* body = http_body(out);
    long have = body ? (long)(total - (body - out)) : 0;
    /* 阶段3：收满 body（不等服务端关闭 —— keep-alive 连接不会被关闭） */
    while (have < cl && total < cap - 1) {
        int n = nl_sock_recv(fd, out + total, cap - 1 - total, 0);
        if (n <= 0) break;
        total += n;
        out[total] = '\0';
        have += n;
    }
    return total;
}

/* 建立一条到 port 的阻塞长连接（5s 接收超时防挂死）。 */
static nl_sock_t ka_connect(int port) {
    nl_sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == NL_SOCK_INVALID) return fd;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(0x7F000001);   /* 127.0.0.1 */
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        nl_sock_close(fd);
        return NL_SOCK_INVALID;
    }
#ifdef _WIN32
    DWORD rto = 5000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rto, sizeof(rto));
#else
    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    return fd;
}

/* l. keep-alive：同一连接顺序两次请求均成功；错误响应固定 close 且真关。
 *    覆盖缺陷1（头与行为一致）与缺陷5（长连接复用用例）。 */
static void case_keepalive_reuse(void) {
    printf("\n[用例] l. keep-alive 同连接二次请求\n");
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start server", 0); return; }
    nl_web_add_route(s, "/ka", "ka-body", "text/plain");
    nl_sleep_ms(50);

    nl_sock_t fd = ka_connect(port);
    expect("建立长连接", fd != NL_SOCK_INVALID);
    if (fd == NL_SOCK_INVALID) { engine_stop(s); return; }

    char buf[4096];
    /* 请求1：显式 keep-alive */
    const char* req1 = "GET /ka HTTP/1.1\r\nHost: t\r\nConnection: keep-alive\r\n\r\n";
    expect("请求1 发送", nl_sock_send(fd, req1, (int)strlen(req1), 0) > 0);
    int n1 = http_recv_full(fd, buf, sizeof(buf));
    expect("请求1 收到响应", n1 > 0);
    expect("请求1 状态 200", n1 > 0 && http_status(buf) == 200);
    expect("请求1 Connection: keep-alive（缺陷1：头与行为一致）",
           n1 > 0 && strstr(buf, "Connection: keep-alive") != NULL);
    expect("请求1 body 匹配", n1 > 0 && strstr(buf, "ka-body") != NULL);

    /* 请求2：同一连接、不带 Connection 头（HTTP/1.1 默认持久） */
    const char* req2 = "GET /ka HTTP/1.1\r\nHost: t\r\n\r\n";
    expect("请求2 同连接发送", nl_sock_send(fd, req2, (int)strlen(req2), 0) > 0);
    int n2 = http_recv_full(fd, buf, sizeof(buf));
    expect("请求2 收到响应（连接被复用）", n2 > 0);
    expect("请求2 状态 200", n2 > 0 && http_status(buf) == 200);
    expect("请求2 body 匹配", n2 > 0 && strstr(buf, "ka-body") != NULL);
    nl_sock_close(fd);

    /* 错误响应固定 close：404 请求声明 keep-alive，服务端必须响应 close 并真关 */
    fd = ka_connect(port);
    if (fd != NL_SOCK_INVALID) {
        const char* req3 = "GET /no-such HTTP/1.1\r\nHost: t\r\nConnection: keep-alive\r\n\r\n";
        nl_sock_send(fd, req3, (int)strlen(req3), 0);
        int n3 = http_recv_full(fd, buf, sizeof(buf));
        expect("404 响应收到", n3 > 0 && http_status(buf) == 404);
        expect("404 Connection: close（缺陷1：错误固定关）",
               n3 > 0 && strstr(buf, "Connection: close") != NULL);
        char probe;
        int pr = nl_sock_recv(fd, &probe, 1, 0);
        expect("404 后服务端真关闭连接", pr == 0);
        nl_sock_close(fd);
    } else {
        expect("404 场景建连", 0);
    }

    engine_stop(s);
}

/* m. 文件路由流式响应完成后，同一连接的下一请求必须正常（非 400）——缺陷2。
 *    Windows 基线未实现 nl_web_add_html_file，条件编译跳过（与用例 b 同）。 */
#ifndef _WIN32
static void case_file_then_reuse(void) {
    printf("\n[用例] m. FILE 流式响应后同连接复用\n");
    const char* path = "nl_test_web_ka.tmp";
    FILE* fp = fopen(path, "wb");
    if (!fp) { expect("创建临时文件", 0); return; }
    char block[4096];
    memset(block, 'B', sizeof(block));
    for (int i = 0; i < 256; i++)   /* 256 * 4KB = 1MB */
        fwrite(block, 1, sizeof(block), fp);
    fclose(fp);

    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start server", 0); remove(path); return; }
    nl_web_add_html_file(s, "/fk", path);
    nl_web_add_route(s, "/ka2", "after-file", "text/plain");
    nl_sleep_ms(50);

    nl_sock_t fd = ka_connect(port);
    expect("建立长连接", fd != NL_SOCK_INVALID);
    if (fd == NL_SOCK_INVALID) { engine_stop(s); remove(path); return; }

    const long cap = 1024 * 1024 + 8192;
    char* buf = (char*)malloc((size_t)cap);
    if (!buf) { expect("malloc", 0); nl_sock_close(fd); engine_stop(s); remove(path); return; }

    const char* req1 = "GET /fk HTTP/1.1\r\nHost: t\r\nConnection: keep-alive\r\n\r\n";
    nl_sock_send(fd, req1, (int)strlen(req1), 0);
    int n1 = http_recv_full(fd, buf, (int)cap);
    expect("FILE 响应 200", n1 > 0 && http_status(buf) == 200);
    expect("FILE Connection: keep-alive",
           n1 > 0 && strstr(buf, "Connection: keep-alive") != NULL);
    {
        const char* body = (n1 > 0) ? http_body(buf) : NULL;
        expect("FILE body 1MB 完整",
               body && (long)(n1 - (body - buf)) == 1024 * 1024);
    }

    /* 同连接第二请求：旧实现在流式响应后此请求返回 400（缺陷2） */
    const char* req2 = "GET /ka2 HTTP/1.1\r\nHost: t\r\nConnection: keep-alive\r\n\r\n";
    nl_sock_send(fd, req2, (int)strlen(req2), 0);
    int n2 = http_recv_full(fd, buf, (int)cap);
    expect("FILE 后同连接请求非 400（缺陷2）", n2 > 0 && http_status(buf) == 200);
    expect("FILE 后 body 匹配", n2 > 0 && strstr(buf, "after-file") != NULL);

    free(buf);
    nl_sock_close(fd);
    engine_stop(s);
    remove(path);
}
#else
static void case_file_then_reuse(void) { printf("\n[用例] m. FILE 后复用 [SKIP: Windows 未实现 nl_web_add_html_file]\n"); }
#endif

/* n. POST 请求体分片到达（头先到、body 晚到）→ DRAIN 阶段收齐 body 后
 *    连接仍可复用（第204轮 body 消费状态机）。 */
static void case_post_drain_reuse(void) {
    printf("\n[用例] n. POST body 分片到达后同连接复用\n");
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start server", 0); return; }
    nl_web_add_route(s, "/p", "post-ok", "text/plain");
    nl_sleep_ms(50);

    nl_sock_t fd = ka_connect(port);
    expect("建立长连接", fd != NL_SOCK_INVALID);
    if (fd == NL_SOCK_INVALID) { engine_stop(s); return; }

    char buf[4096];
    /* 头先到（body 8 字节延后 100ms）：服务端应先响应，再进入 DRAIN 消费 body */
    const char* hdr = "POST /p HTTP/1.1\r\nHost: t\r\nContent-Length: 8\r\n"
                      "Connection: keep-alive\r\n\r\n";
    expect("POST 头发送", nl_sock_send(fd, hdr, (int)strlen(hdr), 0) > 0);
    nl_sleep_ms(100);
    expect("POST body 发送", nl_sock_send(fd, "12345678", 8, 0) > 0);

    int n1 = http_recv_full(fd, buf, sizeof(buf));
    expect("POST 响应 200", n1 > 0 && http_status(buf) == 200);
    expect("POST Connection: keep-alive",
           n1 > 0 && strstr(buf, "Connection: keep-alive") != NULL);

    const char* req2 = "GET /p HTTP/1.1\r\nHost: t\r\nConnection: keep-alive\r\n\r\n";
    expect("drain 后同连接 GET 发送", nl_sock_send(fd, req2, (int)strlen(req2), 0) > 0);
    int n2 = http_recv_full(fd, buf, sizeof(buf));
    expect("drain 后同连接 GET 200", n2 > 0 && http_status(buf) == 200);
    expect("drain 后 body 匹配", n2 > 0 && strstr(buf, "post-ok") != NULL);
    const char* chunks = "POST /p HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n3\r\na";
    expect("chunked 发送首片", nl_sock_send(fd, chunks, (int)strlen(chunks), 0) > 0);
    nl_sleep_ms(50);
    const char* last = "bc\r\n0\r\n\r\n";
    expect("chunked 发送末片", nl_sock_send(fd, last, (int)strlen(last), 0) > 0);
    expect("chunked 200", http_recv_full(fd, buf, sizeof(buf)) > 0 && http_status(buf) == 200);
    expect("chunked 后复用", nl_sock_send(fd, req2, (int)strlen(req2), 0) > 0 &&
           http_recv_full(fd, buf, sizeof(buf)) > 0 && http_status(buf) == 200);
    const char* conflict = "POST /p HTTP/1.1\r\nContent-Length: 0\r\nTransfer-Encoding: chunked\r\n\r\n";
    expect("CL+TE 400", nl_sock_send(fd, conflict, (int)strlen(conflict), 0) > 0 &&
           http_recv_full(fd, buf, sizeof(buf)) > 0 && http_status(buf) == 400);
    nl_sock_close(fd);
    engine_stop(s);
}

/* o. TRACE 回显（RFC 9110 §9.3.1）：200 + Content-Type: message/http，
 *    body = 原始请求（行+头），且 keep-alive 下同连接可继续复用。 */
static void case_trace(void) {
    printf("\n[用例] o. TRACE 回显 message/http\n");
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start server", 0); return; }
    nl_web_add_route(s, "/t", "trace-target", "text/plain");
    nl_sleep_ms(50);

    nl_sock_t fd = ka_connect(port);
    expect("建立长连接", fd != NL_SOCK_INVALID);
    if (fd == NL_SOCK_INVALID) { engine_stop(s); return; }

    char buf[8192];
    const char* req = "TRACE /t HTTP/1.1\r\nHost: trace.example\r\n"
                      "X-Custom: echo-me\r\nConnection: keep-alive\r\n\r\n";
    expect("TRACE 发送", nl_sock_send(fd, req, (int)strlen(req), 0) > 0);
    int n = http_recv_full(fd, buf, sizeof(buf) - 1);
    if (n > 0) buf[n] = '\0'; else buf[0] = '\0';

    expect("TRACE 200", n > 0 && http_status(buf) == 200);
    expect("TRACE Content-Type: message/http",
           n > 0 && strstr(buf, "Content-Type: message/http") != NULL);
    /* body 回显原始请求行与自定义头 */
    expect("TRACE 回显请求行", n > 0 && strstr(buf, "TRACE /t HTTP/1.1") != NULL);
    expect("TRACE 回显自定义头", n > 0 && strstr(buf, "X-Custom: echo-me") != NULL);
    expect("TRACE Connection: keep-alive",
           n > 0 && strstr(buf, "Connection: keep-alive") != NULL);

    /* keep-alive：TRACE 后同连接 GET 仍可用（回显不污染状态机） */
    const char* req2 = "GET /t HTTP/1.1\r\nHost: t\r\nConnection: keep-alive\r\n\r\n";
    expect("TRACE 后复用 GET 发送", nl_sock_send(fd, req2, (int)strlen(req2), 0) > 0);
    int n2 = http_recv_full(fd, buf, sizeof(buf) - 1);
    if (n2 > 0) buf[n2] = '\0'; else buf[0] = '\0';
    expect("TRACE 后复用 GET 200", n2 > 0 && http_status(buf) == 200);
    expect("TRACE 后 body 匹配", n2 > 0 && strstr(buf, "trace-target") != NULL);

    nl_sock_close(fd);
    engine_stop(s);
}

/* ------------------------------------------------------------------ */
/* 第205轮 CONNECT：本地 TCP echo 上游（accept 后 recv→原样 send 回）   */
/* ------------------------------------------------------------------ */
typedef struct {
    int port;
    volatile int ready;
} echo_ctx_t;

#ifdef _WIN32
static unsigned __stdcall echo_proc(void* p) {
#else
static void* echo_proc(void* p) {
#endif
    echo_ctx_t* ctx = (echo_ctx_t*)p;
    nl_sock_t ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == NL_SOCK_INVALID) return 0;
    {
        int yes = 1;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)ctx->port);
    a.sin_addr.s_addr = htonl(0x7F000001);   /* 127.0.0.1 */
    if (bind(ls, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(ls, 4) != 0) {
        nl_sock_close(ls);
        return 0;
    }
    ctx->ready = 1;
    nl_sock_t c = accept(ls, NULL, NULL);
    if (c != NL_SOCK_INVALID) {
        for (;;) {   /* 原样回显，验证隧道双向裸字节（不经 HTTP 解析） */
            char b[512];
            int m = nl_sock_recv(c, b, (int)sizeof(b), 0);
            if (m <= 0) break;
            if (nl_sock_send(c, b, m, 0) <= 0) break;
        }
        nl_sock_close(c);
    }
    nl_sock_close(ls);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

/* 裸 TCP 上游：读入请求后回固定数据并关闭，便于验证 200 包装头 + 原始字节。 */
#ifdef _WIN32
static unsigned __stdcall raw_reply_proc(void* p) {
#else
static void* raw_reply_proc(void* p) {
#endif
    echo_ctx_t* ctx = (echo_ctx_t*)p;
    nl_sock_t ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == NL_SOCK_INVALID) return 0;
    {
        int yes = 1;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)ctx->port);
    a.sin_addr.s_addr = htonl(0x7F000001);
    if (bind(ls, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(ls, 4) != 0) {
        nl_sock_close(ls);
        return 0;
    }
    ctx->ready = 1;
    nl_sock_t c = accept(ls, NULL, NULL);
    if (c != NL_SOCK_INVALID) {
        char b[1024];
        int m = nl_sock_recv(c, b, (int)sizeof(b), 0);
        if (m > 0) (void)nl_sock_send(c, "RAW-OK", 6, 0);
        nl_sock_close(c);
    }
    nl_sock_close(ls);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

/* p. CONNECT 真隧道 + 目标白名单（第205轮）：
 *    白名单命中 → 200 Connection Established + 同连接裸字节 echo 往返；
 *    白名单未命中（注册别的 host）→ 403 Forbidden（默认安全语义）。 */
#ifdef NL_TEST_FIRST_WRITE
#include <errno.h>
#include <sys/syscall.h>
/* 只在测试程序内拦截引擎首包：短写、EAGAIN、恢复可写。 */
static int injected, blocking, tail_port;
static __thread int stage, kind;
ssize_t send(int fd, const void* data, size_t n, int flags) {
    if (!stage && (flags & MSG_NOSIGNAL)) {
        if (n >= 7 && !memcmp(data, "GET /p ", 7)) kind=1;
        else if (n >= 23 && !memcmp(data, "HTTP/1.1 200 Connection", 23)) kind=2;
        else if (n >= 12 && !memcmp(data, "HTTP/1.1 101", 12)) kind=8;
        else if (n == 38 && !memcmp(data, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n", 38)) kind=16;
        else if (n >= 16 && !memcmp(data, "HTTP/1.1 404 Not", 16)) kind=32;
        else if (n >= 23 && !memcmp(data, "HTTP/1.1 400 Bad Request", 23)) kind=64;
        else if (n >= 23 && !memcmp(data, "HTTP/1.1 502 Bad Gateway", 23)) kind=128;
        else if (n == 9 && !memcmp(data,"tail-data",9)) {
            struct sockaddr_in peer;
            socklen_t size=sizeof(peer);
            if (!getpeername(fd,(void*)&peer,&size) && ntohs(peer.sin_port)==tail_port) kind=4;
        }
    }
    if (kind) {
        if (!(fcntl(fd,F_GETFL,0) & O_NONBLOCK)) __atomic_add_fetch(&blocking,1,__ATOMIC_RELAXED);
        if (!stage) { stage=1; n=3; }
        else if (stage==1) { stage=2; errno=EAGAIN; return -1; }
        else { stage=0; __atomic_fetch_or(&injected,kind,__ATOMIC_RELAXED); kind=0; }
    }
    return syscall(SYS_sendto,fd,data,n,flags,NULL,0);
}
#endif

static void case_connect(void) {
    printf("\n[用例] p. CONNECT 真隧道 + 目标白名单\n");
    int echo_port = g_port++;   /* 第205轮：echo 上游端口递增规避冲突 */
#ifdef NL_TEST_FIRST_WRITE
    tail_port = echo_port;
#endif
    echo_ctx_t ectx;
    memset(&ectx, 0, sizeof(ectx));
    ectx.port = echo_port;
#ifdef _WIN32
    HANDLE eth = (HANDLE)_beginthreadex(NULL, 0, echo_proc, &ectx, 0, NULL);
#else
    pthread_t eth;
    pthread_create(&eth, NULL, echo_proc, &ectx);
#endif
    for (int i = 0; i < 100 && !ectx.ready; i++) nl_sleep_ms(10);
    expect("echo 上游就绪", ectx.ready != 0);

    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start CONNECT server", 0); return; }
    expect("注册白名单 127.0.0.1", nl_web_connect_allow(s, "127.0.0.1", 0) == 0);
    nl_sleep_ms(50);

    nl_sock_t fd = ka_connect(port);
    expect("CONNECT 建连", fd != NL_SOCK_INVALID);
    if (fd != NL_SOCK_INVALID) {
        char req[256];
        snprintf(req, sizeof(req),
                 "CONNECT 127.0.0.1:%d HTTP/1.1\r\nHost: tun\r\n\r\n"
#ifdef NL_TEST_FIRST_WRITE
                 "tail-data"
#endif
                 , echo_port);
        expect("CONNECT 发送", nl_sock_send(fd, req, (int)strlen(req), 0) > 0);
        char buf[4096];
        int n = http_recv_full(fd, buf, sizeof(buf) - 1);
        if (n > 0) buf[n] = '\0'; else buf[0] = '\0';
        expect("CONNECT 200", n > 0 && http_status(buf) == 200);
        expect("CONNECT Connection Established",
               n > 0 && strstr(buf, "Connection Established") != NULL);
#ifdef NL_TEST_FIRST_WRITE
        char* tail = strstr(buf,"\r\n\r\n");
        if (tail) {
            tail += 4;
            while (buf+n-tail < 9 && n < (int)sizeof(buf)) {
                int r=recv(fd,buf+n,sizeof(buf)-n,0);
                if (r<=0) break;
                n+=r;
            }
        }
        expect("CONNECT 同包余量完整且不重复",tail && buf+n-tail==9 && !memcmp(tail,"tail-data",9));
#endif
        /* 同连接裸字节 → echo 上游原样返回（验证真隧道而非 HTTP 代理） */
        expect("隧道发 ping", nl_sock_send(fd, "ping", 4, 0) == 4);
        memset(buf, 0, sizeof(buf));
        int m = nl_sock_recv(fd, buf, sizeof(buf) - 1, 0);
        expect("隧道 echo ping", m == 4 && memcmp(buf, "ping", 4) == 0);
        nl_sock_close(fd);
    }

    /* 白名单拒绝：另一实例只放行别的 host → CONNECT 127.0.0.1 必须 403 */
    int port2 = g_port++;
    nl_web_server_t* s2 = engine_start(port2, 0, 0);
    if (s2) {
        expect("拒绝实例注册别的 host",
               nl_web_connect_allow(s2, "example.com", 0) == 0);
        nl_sleep_ms(50);
        char req2[256];
        snprintf(req2, sizeof(req2),
                 "CONNECT 127.0.0.1:%d HTTP/1.1\r\nHost: tun\r\n\r\n", echo_port);
        char buf2[4096];
        int n2 = http_exchange(port2, req2, buf2, sizeof(buf2));
        expect("白名单拒绝 403", n2 > 0 && http_status(buf2) == 403);
        engine_stop(s2);
    } else {
        expect("start deny server", 0);
    }
    engine_stop(s);

    /* 解除 echo 线程可能阻塞的 accept（隧道失败时它仍在等连接），再 join */
    {
        nl_sock_t ub = socket(AF_INET, SOCK_STREAM, 0);
        if (ub != NL_SOCK_INVALID) {
            struct sockaddr_in ua;
            memset(&ua, 0, sizeof(ua));
            ua.sin_family = AF_INET;
            ua.sin_port = htons((unsigned short)echo_port);
            ua.sin_addr.s_addr = htonl(0x7F000001);
            (void)connect(ub, (struct sockaddr*)&ua, sizeof(ua));
            nl_sock_close(ub);
        }
    }
#ifdef _WIN32
    if (eth) {
        WaitForSingleObject(eth, 5000);
        CloseHandle(eth);
    }
#else
    pthread_join(eth, NULL);
#endif
}

#if defined(__linux__) || defined(__APPLE__)
/* macOS 在启动时决定是否进入 kqueue。预先注册反代路由且固定单实例，
 * 避免多引擎或 worker 池掩盖 owner 被阻塞。 */
static nl_web_server_t* connect_test_start(int port, const char* path, const char* upstream) {
    nl_web_server_t* s = nl_web_create(port);
    if (!s) return NULL;
    nl_web_set_engine_threads(s, 1);
    nl_web_add_proxy(s, path, upstream);
    if (nl_web_start(s) != NL_OK) { nl_web_destroy(s); return NULL; }
    return s;
}

/* r. 上游非阻塞建连（第132轮）：占满 listen backlog 让上游 connect 挂起
 *    （SYN 被丢弃），验证：挂起期间引擎仍快速服务本地路由；5s 建连超时回 502；
 *    上游拒绝连接时快速回 502（走 EPOLLOUT + SO_ERROR 失败分支）。 */
static double nb_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

#include <poll.h>
#include <errno.h>
/* 所有挂起用例共享同一接收规则：信号中断不算断开，也不重置预算。 */
static int receive_502(int fd, int timeout_ms) {
    char buf[4096] = {0};
    size_t used = 0;
    double start = nb_now_ms();
    int error = 0;
    while (used < sizeof(buf)-1) {
        int left = timeout_ms - (int)(nb_now_ms()-start);
        if (left <= 0) { error = ETIMEDOUT; break; }
        struct pollfd pfd = {fd, POLLIN, 0};
        int ready = poll(&pfd, 1, left);
        if (!ready) { error = ETIMEDOUT; break; }
        if (ready < 0) {
            if (errno == EINTR) continue;
            error = errno; break;
        }
        ssize_t n = recv(fd, buf+used, sizeof(buf)-1-used, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            error = errno; break;
        }
        if (!n) break;
        used += (size_t)n;
        if (strstr(buf, "\r\n\r\n")) break;
    }
    if (http_status(buf) == 502 && strstr(buf, "502 Bad Gateway") && strstr(buf, "\r\n\r\n")) return 1;
    fprintf(stderr, "expected 502: status=%d bytes=%zu errno=%d elapsed=%.1fms\n",
            http_status(buf), used, error, nb_now_ms()-start);
    return 0;
}

static void case_upstream_connect_nonblocking(void) {
    printf("\n[用例] r. 上游非阻塞建连（不阻塞引擎 + 超时/拒绝 502）\n");
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    expect("创建挂起上游监听", ls >= 0);
    if (ls < 0) return;
    int yes = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in la;
    memset(&la, 0, sizeof(la));
    la.sin_family = AF_INET;
    la.sin_port = 0;
    la.sin_addr.s_addr = htonl(0x7F000001);
    if (bind(ls, (struct sockaddr*)&la, sizeof(la)) != 0 || listen(ls, 1) != 0) {
        nl_sock_close(ls);
        expect("挂起上游监听就绪", 0);
        return;
    }
    socklen_t llen = sizeof(la);
    getsockname(ls, (struct sockaddr*)&la, &llen);
    int stall_up_port = (int)ntohs(la.sin_port);

    /* 占满 accept 队列：后续 SYN 被内核丢弃，新 connect 保持 EINPROGRESS */
    int fill[8];
    int nfill = 0;
    for (int i = 0; i < 8; i++) {
        int f = socket(AF_INET, SOCK_STREAM, 0);
        if (f < 0) break;
        int fl = fcntl(f, F_GETFL, 0);
        if (fl >= 0) fcntl(f, F_SETFL, fl | O_NONBLOCK);
        (void)connect(f, (struct sockaddr*)&la, sizeof(la));
        fill[nfill++] = f;
        nl_sleep_ms(20);
    }

    /* 一个关闭后的本地端口：连接会被拒绝 */
    int refuse_port = 0;
    int dead_ls = socket(AF_INET, SOCK_STREAM, 0);
    if (dead_ls >= 0) {
        struct sockaddr_in da;
        memset(&da, 0, sizeof(da));
        da.sin_family = AF_INET;
        da.sin_port = 0;
        da.sin_addr.s_addr = htonl(0x7F000001);
        if (bind(dead_ls, (struct sockaddr*)&da, sizeof(da)) == 0) {
            socklen_t dl = sizeof(da);
            getsockname(dead_ls, (struct sockaddr*)&da, &dl);
            refuse_port = (int)ntohs(da.sin_port);
        }
        nl_sock_close(dead_ls);
    }

    int port = g_port++;
    char target[64];
    snprintf(target, sizeof(target), "http://127.0.0.1:%d", stall_up_port);
    nl_web_server_t* s = connect_test_start(port, "/stall", target);
    if (!s) {
        expect("start nonblock proxy server", 0);
        for (int i = 0; i < nfill; i++) nl_sock_close(fill[i]);
        nl_sock_close(ls);
        return;
    }
    nl_web_add_route(s, "/c", "fast-ok", "text/plain");
    if (refuse_port > 0) {
        char rtarget[64];
        snprintf(rtarget, sizeof(rtarget), "http://127.0.0.1:%d", refuse_port);
        nl_web_add_proxy(s, "/refuse", rtarget);
    }
    nl_sleep_ms(50);

    /* 发起会挂起的反代请求（不等待响应） */
    nl_sock_t st = socket(AF_INET, SOCK_STREAM, 0);
    int st_ok = 0;
    if (st != NL_SOCK_INVALID) {
        struct sockaddr_in pa;
        memset(&pa, 0, sizeof(pa));
        pa.sin_family = AF_INET;
        pa.sin_port = htons((unsigned short)port);
        pa.sin_addr.s_addr = htonl(0x7F000001);
        if (connect(st, (struct sockaddr*)&pa, sizeof(pa)) == 0) {
            const char* sreq = "GET /stall HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
            st_ok = nl_sock_send(st, sreq, (int)strlen(sreq), 0) > 0;
        }
    }
    expect("发起挂起反代请求", st_ok);
    nl_sleep_ms(200);   /* 让引擎进入 CONNECTING 阶段 */

    /* 挂起期间同引擎本地请求应快速完成（阻塞版会卡在 connect 上） */
    double t0 = nb_now_ms();
    char buf[4096];
    int n = http_exchange(port,
        "GET /c HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    double elapsed = nb_now_ms() - t0;
    expect("挂起期间本地请求成功", n > 0 && strstr(buf, "fast-ok") != NULL);
    expect("本地请求未被上游建连阻塞 (<1.5s)", elapsed < 1500.0);

    /* 挂起的连接应在 5s 建连超时后回 502 */
    if (st != NL_SOCK_INVALID) {
        expect("建连超时回 502", receive_502(st, 10000));
        nl_sock_close(st);
    }

    /* 上游拒绝连接：快速 502 */
    if (refuse_port > 0) {
        t0 = nb_now_ms();
        n = http_exchange(port,
            "GET /refuse HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
            buf, sizeof(buf));
        elapsed = nb_now_ms() - t0;
        expect("上游拒绝连接回 502", n > 0 && strstr(buf, "502 Bad Gateway") != NULL);
        expect("拒绝连接快速返回 (<1.5s)", elapsed < 1500.0);
    }

    engine_stop(s);
    for (int i = 0; i < nfill; i++) nl_sock_close(fill[i]);
    nl_sock_close(ls);
}

/* s. 域名异步解析（第133轮）：域名上游反代成功、域名 CONNECT 隧道、
 *    解析后连接失败快速 502、挂起期间引擎仍快速服务本地路由（5s 超时 502）。 */
static void case_dns_async_proxy(void) {
    printf("\n[用例] s. 域名异步解析（反代/CONNECT/失败/挂起）\n");
    int up_port = g_port++;
    nl_web_server_t* up = engine_start(up_port, 0, 0);
    if (!up) { expect("start dns upstream", 0); return; }
    nl_web_add_route(up, "/p", "DNS-UPSTREAM-OK", "text/plain");
    nl_sleep_ms(50);

    /* echo 上游：域名 CONNECT 隧道目标 */
    int echo_port = g_port++;
    echo_ctx_t ectx;
    memset(&ectx, 0, sizeof(ectx));
    ectx.port = echo_port;
    pthread_t eth;
    pthread_create(&eth, NULL, echo_proc, &ectx);
    for (int i = 0; i < 100 && !ectx.ready; i++) nl_sleep_ms(10);
    expect("echo 上游就绪", ectx.ready != 0);

    /* 挂起上游：占满 accept 队列让 connect 停在 EINPROGRESS */
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    expect("创建挂起上游监听", ls >= 0);
    int stall_port = 0;
    int fill[8];
    int nfill = 0;
    if (ls >= 0) {
        int yes = 1;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        struct sockaddr_in la;
        memset(&la, 0, sizeof(la));
        la.sin_family = AF_INET;
        la.sin_port = 0;
        la.sin_addr.s_addr = htonl(0x7F000001);
        if (bind(ls, (struct sockaddr*)&la, sizeof(la)) == 0 && listen(ls, 1) == 0) {
            socklen_t llen = sizeof(la);
            getsockname(ls, (struct sockaddr*)&la, &llen);
            stall_port = (int)ntohs(la.sin_port);
            for (int i = 0; i < 8; i++) {
                int f = socket(AF_INET, SOCK_STREAM, 0);
                if (f < 0) break;
                int fl = fcntl(f, F_GETFL, 0);
                if (fl >= 0) fcntl(f, F_SETFL, fl | O_NONBLOCK);
                (void)connect(f, (struct sockaddr*)&la, sizeof(la));
                fill[nfill++] = f;
                nl_sleep_ms(20);
            }
        }
    }
    expect("挂起上游就绪", stall_port > 0);

    /* 已关闭端口：localhost 可解析但连接被拒 → 解析线程返回失败 → 502 */
    int dead_port = 0;
    int dead_ls = socket(AF_INET, SOCK_STREAM, 0);
    if (dead_ls >= 0) {
        struct sockaddr_in da;
        memset(&da, 0, sizeof(da));
        da.sin_family = AF_INET;
        da.sin_port = 0;
        da.sin_addr.s_addr = htonl(0x7F000001);
        if (bind(dead_ls, (struct sockaddr*)&da, sizeof(da)) == 0) {
            socklen_t dl = sizeof(da);
            getsockname(dead_ls, (struct sockaddr*)&da, &dl);
            dead_port = (int)ntohs(da.sin_port);
        }
        nl_sock_close(dead_ls);
    }

    int port = g_port++;
    char t_up[64], t_dead[64], t_stall[64];
    snprintf(t_up, sizeof(t_up), "http://localhost:%d", up_port);
    nl_web_server_t* s = connect_test_start(port, "/p", t_up);
    if (!s) {
        expect("start dns proxy server", 0);
        for (int i = 0; i < nfill; i++) nl_sock_close(fill[i]);
        if (ls >= 0) nl_sock_close(ls);
        engine_stop(up);
        return;
    }
    nl_web_add_route(s, "/c", "dns-fast-ok", "text/plain");
    if (dead_port > 0) {
        snprintf(t_dead, sizeof(t_dead), "http://localhost:%d", dead_port);
        nl_web_add_proxy(s, "/dead", t_dead);
    }
    if (stall_port > 0) {
        snprintf(t_stall, sizeof(t_stall), "http://localhost:%d", stall_port);
        nl_web_add_proxy(s, "/stall", t_stall);
    }
    nl_web_connect_allow(s, "localhost", 0);
    nl_sleep_ms(50);

    char buf[4096];
    int n = http_exchange(port,
        "GET /p HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("域名反代 200", n > 0 && http_status(buf) == 200);
    expect("域名反代 body 来自上游",
           n > 0 && strstr(buf, "DNS-UPSTREAM-OK") != NULL);

    /* CONNECT 域名隧道：101/200 切换 + 同连接裸字节 echo */
    nl_sock_t fd = ka_connect(port);
    expect("CONNECT 域名建连", fd != NL_SOCK_INVALID);
    if (fd != NL_SOCK_INVALID) {
        char req[256];
        snprintf(req, sizeof(req),
                 "CONNECT localhost:%d HTTP/1.1\r\nHost: tun\r\n\r\n", echo_port);
        expect("CONNECT 域名发送", nl_sock_send(fd, req, (int)strlen(req), 0) > 0);
        char cbuf[4096];
        int cn = http_recv_full(fd, cbuf, sizeof(cbuf) - 1);
        if (cn > 0) cbuf[cn] = '\0'; else cbuf[0] = '\0';
        expect("CONNECT 域名 200",
               cn > 0 && http_status(cbuf) == 200 &&
               strstr(cbuf, "Connection Established") != NULL);
        expect("域名隧道发 ping", nl_sock_send(fd, "ping", 4, 0) == 4);
        memset(cbuf, 0, sizeof(cbuf));
        int m = nl_sock_recv(fd, cbuf, sizeof(cbuf) - 1, 0);
        expect("域名隧道 echo ping", m == 4 && memcmp(cbuf, "ping", 4) == 0);
        nl_sock_close(fd);
    }

    /* 解析成功但连接失败：快速 502 */
    if (dead_port > 0) {
        double t0 = nb_now_ms();
        n = http_exchange(port,
            "GET /dead HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
            buf, sizeof(buf));
        double elapsed = nb_now_ms() - t0;
        expect("域名解析后连接失败回 502",
               n > 0 && strstr(buf, "502 Bad Gateway") != NULL);
        expect("连接失败快速返回 (<1.5s)", elapsed < 1500.0);
    }

    /* 域名挂起：本地请求不被阻塞；超时后回 502 */
    if (stall_port > 0) {
        nl_sock_t st = socket(AF_INET, SOCK_STREAM, 0);
        int st_ok = 0;
        if (st != NL_SOCK_INVALID) {
            struct sockaddr_in pa;
            memset(&pa, 0, sizeof(pa));
            pa.sin_family = AF_INET;
            pa.sin_port = htons((unsigned short)port);
            pa.sin_addr.s_addr = htonl(0x7F000001);
            if (connect(st, (struct sockaddr*)&pa, sizeof(pa)) == 0) {
                const char* sreq =
                    "GET /stall HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
                st_ok = nl_sock_send(st, sreq, (int)strlen(sreq), 0) > 0;
            }
        }
        expect("发起域名挂起反代请求", st_ok);
        nl_sleep_ms(200);
        double t0 = nb_now_ms();
        n = http_exchange(port,
            "GET /c HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
            buf, sizeof(buf));
        double elapsed = nb_now_ms() - t0;
        expect("域名挂起期间本地请求成功",
               n > 0 && strstr(buf, "dns-fast-ok") != NULL);
        expect("本地请求未被阻塞 (<1.5s)", elapsed < 1500.0);
        if (st != NL_SOCK_INVALID) {
            expect("域名建连超时回 502", receive_502(st, 10000));
            nl_sock_close(st);
        }
    }

    engine_stop(s);
    for (int i = 0; i < nfill; i++) nl_sock_close(fill[i]);
    if (ls >= 0) nl_sock_close(ls);
    /* 解除 echo 线程可能阻塞的 accept 后 join */
    {
        nl_sock_t ub = socket(AF_INET, SOCK_STREAM, 0);
        if (ub != NL_SOCK_INVALID) {
            struct sockaddr_in ua;
            memset(&ua, 0, sizeof(ua));
            ua.sin_family = AF_INET;
            ua.sin_port = htons((unsigned short)echo_port);
            ua.sin_addr.s_addr = htonl(0x7F000001);
            (void)connect(ub, (struct sockaddr*)&ua, sizeof(ua));
            nl_sock_close(ub);
        }
    }
    pthread_join(eth, NULL);
    engine_stop(up);
}

/* 11c：解析线程被禁用（NETLEAF_WEB_DISABLE_DNS_THREAD=1）时，域名上游/CONNECT
 * 不再回退到事件线程内同步 getaddrinfo —— 应快速 502（<1.5s），且同引擎的
 * 本地路由仍即时可用（事件线程未被 DNS 卡住）。 */
static void case_dns_disabled_fail(void) {
    printf("\n[用例] s2. 禁用解析线程：域名请求快速 502\n");
    setenv("NETLEAF_WEB_DISABLE_DNS_THREAD", "1", 1);
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) {
        unsetenv("NETLEAF_WEB_DISABLE_DNS_THREAD");
        expect("start dns-disabled server", 0);
        return;
    }
    nl_web_add_route(s, "/fast", "dns-off-ok", "text/plain");
    nl_web_add_proxy(s, "/dom", "http://localhost:18990");
    nl_web_connect_allow(s, "localhost", 0);
    nl_sleep_ms(50);

    char buf[4096];
    double t0 = nb_now_ms();
    int n = http_exchange(port,
        "GET /dom HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    double el = nb_now_ms() - t0;
    expect("域名上游返回 502", n > 0 && http_status(buf) == 502);
    expect("域名上游快速失败 (<1.5s)", el < 1500.0);

    t0 = nb_now_ms();
    n = http_exchange(port,
        "GET /fast HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    el = nb_now_ms() - t0;
    expect("本地路由仍 200", n > 0 && http_status(buf) == 200 &&
           strstr(buf, "dns-off-ok") != NULL);
    expect("本地路由未被阻塞 (<1.5s)", el < 1500.0);

    nl_sock_t fd = ka_connect(port);
    expect("CONNECT 客户端建连", fd != NL_SOCK_INVALID);
    if (fd != NL_SOCK_INVALID) {
        const char* req = "CONNECT localhost:18990 HTTP/1.1\r\nHost: tun\r\n\r\n";
        expect("CONNECT 域名请求发送",
               nl_sock_send(fd, req, (int)strlen(req), 0) > 0);
        t0 = nb_now_ms();
        int cn = http_recv_full(fd, buf, sizeof(buf) - 1);
        el = nb_now_ms() - t0;
        if (cn > 0) buf[cn] = '\0'; else buf[0] = '\0';
        expect("CONNECT 域名返回 502", cn > 0 && http_status(buf) == 502);
        expect("CONNECT 域名快速失败 (<1.5s)", el < 1500.0);
        nl_sock_close(fd);
    }

    engine_stop(s);
    unsetenv("NETLEAF_WEB_DISABLE_DNS_THREAD");
}

/* ------------------------------------------------------------------ */
/* 7a：legacy worker 池反代建连限时（force_legacy_pool=1）。
 * 旧实现阻塞 connect：挂起上游会把 worker 卡到内核 TCP 超时（分钟级）。
 * 现走公共层 nl_px_connect_timeout（非阻塞 connect + 5s 预算）：
 *   a. 挂起上游 5s 超时回 502（<8s）；
 *   b. 拒绝连接快速 502（<1.5s）；
 *   c. 正常反代仍 200（语义不变）。 */
/* ------------------------------------------------------------------ */
static void case_legacy_proxy_connect_timeout(void) {
    printf("\n[用例] t. legacy worker 反代建连限时（7a）\n");
    /* 挂起上游：占满 accept 队列让 connect 停在 EINPROGRESS */
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    expect("legacy: 创建挂起上游监听", ls >= 0);
    if (ls < 0) return;
    int yes = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in la;
    memset(&la, 0, sizeof(la));
    la.sin_family = AF_INET;
    la.sin_port = 0;
    la.sin_addr.s_addr = htonl(0x7F000001);
    if (bind(ls, (struct sockaddr*)&la, sizeof(la)) != 0 || listen(ls, 1) != 0) {
        nl_sock_close(ls);
        expect("legacy: 挂起上游监听就绪", 0);
        return;
    }
    socklen_t llen = sizeof(la);
    getsockname(ls, (struct sockaddr*)&la, &llen);
    int stall_up_port = (int)ntohs(la.sin_port);
    int fill[8];
    int nfill = 0;
    for (int i = 0; i < 8; i++) {
        int f = socket(AF_INET, SOCK_STREAM, 0);
        if (f < 0) break;
        int fl = fcntl(f, F_GETFL, 0);
        if (fl >= 0) fcntl(f, F_SETFL, fl | O_NONBLOCK);
        (void)connect(f, (struct sockaddr*)&la, sizeof(la));
        fill[nfill++] = f;
        nl_sleep_ms(20);
    }
    /* 拒绝端口：bind 后关闭 */
    int refuse_port = 0;
    int dead_ls = socket(AF_INET, SOCK_STREAM, 0);
    if (dead_ls >= 0) {
        struct sockaddr_in da;
        memset(&da, 0, sizeof(da));
        da.sin_family = AF_INET;
        da.sin_port = 0;
        da.sin_addr.s_addr = htonl(0x7F000001);
        if (bind(dead_ls, (struct sockaddr*)&da, sizeof(da)) == 0) {
            socklen_t dl = sizeof(da);
            getsockname(dead_ls, (struct sockaddr*)&da, &dl);
            refuse_port = (int)ntohs(da.sin_port);
        }
        nl_sock_close(dead_ls);
    }
    /* 正常上游 */
    int up_port = g_port++;
    nl_web_server_t* up = engine_start(up_port, 1, 0);
    if (!up) {
        expect("legacy: start upstream", 0);
        for (int i = 0; i < nfill; i++) nl_sock_close(fill[i]);
        nl_sock_close(ls);
        return;
    }
    nl_web_add_route(up, "/ok", "LEGACY-UP-OK", "text/plain");
    nl_sleep_ms(50);

    int port = g_port++;
    nl_web_server_t* s = nl_web_create(port);
    if (!s) {
        expect("legacy: create proxy server", 0);
        engine_stop(up);
        for (int i = 0; i < nfill; i++) nl_sock_close(fill[i]);
        nl_sock_close(ls);
        return;
    }
    nl_web_force_legacy_pool(s, 1);
    nl_web_set_worker_count(s, 2);
    char target[64];
    snprintf(target, sizeof(target), "http://127.0.0.1:%d", stall_up_port);
    nl_web_add_proxy(s, "/stall", target);
    if (refuse_port > 0) {
        char rt[64];
        snprintf(rt, sizeof(rt), "http://127.0.0.1:%d", refuse_port);
        nl_web_add_proxy(s, "/refuse", rt);
    }
    snprintf(target, sizeof(target), "http://127.0.0.1:%d", up_port);
    nl_web_add_proxy(s, "/ok", target);
    /* 同端口 .1 的队列已满，.2 未监听；请求只能快速失败，不应再试 .1。 */
    snprintf(target, sizeof(target), "http://127.0.0.2:%d", stall_up_port);
    nl_web_add_proxy(s, "/isolated", target);
    if (nl_web_start(s) != 0) {
        expect("legacy: start proxy server", 0);
        nl_web_destroy(s);
        engine_stop(up);
        for (int i = 0; i < nfill; i++) nl_sock_close(fill[i]);
        nl_sock_close(ls);
        return;
    }
    nl_sleep_ms(150);

    /* c. 正常反代 200（先验证语义不变） */
    char buf[4096];
    int n = http_exchange(port,
        "GET /ok HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("legacy: 正常反代 200", n > 0 && strstr(buf, "LEGACY-UP-OK") != NULL);

    double isolated_start = nb_now_ms();
    n = http_exchange(port,
        "GET /isolated HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
        buf, sizeof(buf));
    expect("legacy: 同端口其他地址拒绝后不改投回环",
           n > 0 && http_status(buf) == 502 && nb_now_ms() - isolated_start < 1500.0);

    /* b. 拒绝连接快速 502 */
    if (refuse_port > 0) {
        double t0 = nb_now_ms();
        n = http_exchange(port,
            "GET /refuse HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n",
            buf, sizeof(buf));
        double elapsed = nb_now_ms() - t0;
        expect("legacy: 拒绝连接回 502", n > 0 && strstr(buf, "502 Bad Gateway") != NULL);
        expect("legacy: 拒绝快速返回 (<1.5s)", elapsed < 1500.0);
    }

    /* a. 挂起上游：5s 建连预算超时回 502（阻塞版会卡分钟级） */
    {
        double t0 = nb_now_ms();
        nl_sock_t st = socket(AF_INET, SOCK_STREAM, 0);
        int got502 = 0;
        if (st != NL_SOCK_INVALID) {
            struct sockaddr_in pa;
            memset(&pa, 0, sizeof(pa));
            pa.sin_family = AF_INET;
            pa.sin_port = htons((unsigned short)port);
            pa.sin_addr.s_addr = htonl(0x7F000001);
            if (connect(st, (struct sockaddr*)&pa, sizeof(pa)) == 0) {
                const char* sreq = "GET /stall HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
                if (nl_sock_send(st, sreq, (int)strlen(sreq), 0) > 0) {
                    got502 = receive_502(st, 9000);
                }
            }
            nl_sock_close(st);
        }
        double elapsed = nb_now_ms() - t0;
        expect("legacy: 挂起上游建连超时回 502", got502);
        expect("legacy: 超时在预算内 (<8s)", elapsed < 8000.0);
    }

    engine_stop(s);
    engine_stop(up);
    for (int i = 0; i < nfill; i++) nl_sock_close(fill[i]);
    nl_sock_close(ls);
}
#endif

/* ------------------------------------------------------------------ */
/* 第206轮 q. WS 同端口升级 —— 101 切帧、TEXT echo、HTTP/WS 并存、CLOSE */
/* ------------------------------------------------------------------ */
/* echo 回调：收到 TEXT 原样回发（nl_ws_opcode_t: TEXT=1） */
static void ws_q_on_msg(void* conn, const void* data, size_t len, int opcode,
                        void* user_data) {
    (void)user_data;
    if (opcode == 1)
        (void)nl_web_ws_send(conn, data, len, opcode);
}
static void ws_q_on_close(void* conn, void* user_data) {
    (void)conn; (void)user_data;
}

/* 客户端掩码 TEXT 帧（消息 <125 字节，单字节长度域）：
 * FIN|opcode=1、MASK|len、4 字节掩码、载荷逐字节异或 */
static int ws_q_build_text(char* out, int cap, const char* msg) {
    size_t mlen = strlen(msg);
    if (cap < (int)(6 + mlen)) return -1;
    out[0] = (char)0x81;
    out[1] = (char)(0x80 | (mlen & 0x7F));
    {
        unsigned char mask[4] = { 0x11, 0x22, 0x33, 0x44 };
        memcpy(out + 2, mask, 4);
        for (size_t i = 0; i < mlen; i++)
            out[6 + i] = (char)((unsigned char)msg[i] ^ mask[i % 4]);
    }
    return (int)(6 + mlen);
}

/* 客户端掩码 CLOSE 帧（空载荷） */
static int ws_q_build_close(char* out, int cap) {
    if (cap < 6) return -1;
    out[0] = (char)0x88;   /* FIN + CLOSE */
    out[1] = (char)0x80;   /* MASK + len 0 */
    memset(out + 2, 0, 4);
    return 6;
}

static void case_ws_upgrade(void) {
    printf("\n[用例] q. WS 同端口升级（HTTP/WS 混合）\n");
    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start server", 0); return; }
    nl_web_add_route(s, "/api", "api-ok", "text/plain");
    expect("注册 WS 端点",
           nl_web_add_ws(s, "/ws", ws_q_on_msg, ws_q_on_close, NULL) == NL_OK);
    nl_sleep_ms(50);

    /* conn1：WS 升级握手 */
    nl_sock_t fd = ka_connect(port);
    expect("WS 长连接建立", fd != NL_SOCK_INVALID);
    if (fd == NL_SOCK_INVALID) { engine_stop(s); return; }

    const char* up = "GET /ws HTTP/1.1\r\nHost: t\r\n"
                     "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                     "Sec-WebSocket-Version: 13\r\n\r\n";
    expect("升级请求发送", nl_sock_send(fd, up, (int)strlen(up), 0) > 0);
    char buf[8192];
    int n = http_recv_full(fd, buf, sizeof(buf) - 1);
    if (n > 0) buf[n] = '\0'; else buf[0] = '\0';
    expect("101 Switching Protocols", n > 0 && strncmp(buf, "HTTP/1.1 101", 12) == 0);
    expect("Sec-WebSocket-Accept 正确",
           n > 0 && strstr(buf,
               "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != NULL);

    /* conn2：同端口普通 HTTP 请求不受 WS 升级影响 */
    nl_sock_t fd2 = ka_connect(port);
    expect("HTTP 并存连接", fd2 != NL_SOCK_INVALID);
    if (fd2 != NL_SOCK_INVALID) {
        const char* get = "GET /api HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
        nl_sock_send(fd2, get, (int)strlen(get), 0);
        int n2 = http_recv_full(fd2, buf, sizeof(buf) - 1);
        if (n2 > 0) buf[n2] = '\0'; else buf[0] = '\0';
        expect("HTTP 路由仍 200", n2 > 0 && http_status(buf) == 200);
        expect("HTTP body 正常", n2 > 0 && strstr(buf, "api-ok") != NULL);
        nl_sock_close(fd2);
    }

    /* conn1：发掩码 TEXT 帧 → 期待原样 echo（服务端帧不掩码：2 字节头+载荷） */
    char frame[256];
    int flen = ws_q_build_text(frame, sizeof(frame), "hello-ws");
    expect("TEXT 帧发送", flen > 0 && nl_sock_send(fd, frame, flen, 0) > 0);
    n = recv(fd, buf, sizeof(buf) - 1, 0);
    if (n > 0) buf[n] = '\0'; else buf[0] = '\0';
    expect("收到 echo 帧", n >= 10 && (unsigned char)buf[0] == 0x81);
    expect("echo 载荷一致",
           n >= 10 && memcmp(buf + 2, "hello-ws", 8) == 0);

    /* conn1：CLOSE 帧 → 服务端回帧/直接关，连接最终断开 */
    int clen = ws_q_build_close(frame, sizeof(frame));
    expect("CLOSE 帧发送", clen > 0 && nl_sock_send(fd, frame, clen, 0) > 0);
    (void)recv(fd, buf, sizeof(buf) - 1, 0);   /* 可能收到服务端 CLOSE 回帧，或已 EOF */
    n = recv(fd, buf, sizeof(buf) - 1, 0);
    expect("服务端关闭连接", n <= 0);

    nl_sock_close(fd);
    engine_stop(s);
}

static void case_tcp_raw(void) {
    printf("\n[用例] r. 裸 TCP 代理 200 包装头异步输出\n");
    int uport = g_port++;
    echo_ctx_t ectx;
    memset(&ectx, 0, sizeof(ectx));
    ectx.port = uport;
#ifdef _WIN32
    HANDLE uth = (HANDLE)_beginthreadex(NULL, 0, raw_reply_proc, &ectx, 0, NULL);
#else
    pthread_t uth;
    pthread_create(&uth, NULL, raw_reply_proc, &ectx);
#endif
    for (int i = 0; i < 100 && !ectx.ready; i++) nl_sleep_ms(10);
    expect("裸 TCP 上游就绪", ectx.ready != 0);

    int port = g_port++;
    nl_web_server_t* s = engine_start(port, 0, 0);
    if (!s) { expect("start raw TCP server", 0); return; }
    char upstream[64];
    snprintf(upstream, sizeof(upstream), "tcp://127.0.0.1:%d", uport);
    expect("注册裸 TCP 路由", nl_web_add_proxy(s, "/raw", upstream) == 0);
    nl_sleep_ms(50);
    nl_sock_t fd = ka_connect(port);
    expect("裸 TCP 客户端连接", fd != NL_SOCK_INVALID);
    if (fd != NL_SOCK_INVALID) {
        const char* req = "GET /raw HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
        expect("裸 TCP 请求发送", nl_sock_send(fd, req, (int)strlen(req), 0) > 0);
        char buf[4096];
        int n = 0;
        buf[0] = '\0';
        while (n < (int)sizeof(buf) - 1) {
            int r = nl_sock_recv(fd, buf + n, (int)sizeof(buf) - 1 - n, 0);
            if (r <= 0) break;
            n += r;
            buf[n] = '\0';
        }
        expect("包装头 200 OK", n > 0 && strstr(buf, "HTTP/1.1 200 OK") != NULL);
        expect("包装头后原始响应字节", n > 0 && strstr(buf, "\r\n\r\nRAW-OK") != NULL);
        nl_sock_close(fd);
    }
    engine_stop(s);
}

int main(int argc, char** argv) {
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    printf("NetLeaf Web Engine Integration Test (P12)\n");
#ifdef NL_TEST_FIRST_WRITE
    case_proxy();
    case_connect();
    case_ws_upgrade();
    case_tcp_raw();
    case_local_error();
    case_parse_error();
    case_proxy_502();
    printf("  first-write mask: %d (proxy=1, reply=2, tail=4, ws101=8, tcpwrap=16, localerr=32, parseerr=64, proxy502=128)\n",__atomic_load_n(&injected,__ATOMIC_RELAXED));
    expect("代理首包、CONNECT 200、隧道余量、WS 101、裸 TCP 包装头、本地/解析错误与反代 502 均遇到短写并恢复",
           __atomic_load_n(&injected,__ATOMIC_RELAXED) == 255);
    expect("补发全程保持非阻塞", !__atomic_load_n(&blocking,__ATOMIC_RELAXED));
    return g_fail != 0;
#endif
#if defined(__linux__) || defined(__APPLE__)
    if (argc == 2 && !strcmp(argv[1], "--proxy-connect")) {
        case_upstream_connect_nonblocking();
        case_dns_async_proxy();
        return g_fail != 0;
    }
#else
    (void)argc; (void)argv;
#endif

    case_content();
    case_file();
    case_redirect();
    case_proxy();
    case_ws_proxy();
    case_proxy_dir();
    case_head();
    case_404();
    case_local_error();
    case_uri();
    case_sequential();
    case_slowloris();
    case_abort();
    case_dir_endpoint();
    case_keepalive_reuse();      /* 第204轮缺陷1/5 */
    case_file_then_reuse();      /* 第204轮缺陷2 */
    case_post_drain_reuse();     /* 第204轮 body 消费 */
    case_trace();                /* 第205轮 TRACE 回显 */
    case_connect();              /* 第205轮 CONNECT 真隧道 + 目标白名单 */
    case_ws_upgrade();           /* 第206轮 WS 同端口升级（HTTP/WS 混合） */
    case_tcp_raw();              /* 10e 裸 TCP 包装头异步输出 */
#if defined(__linux__) || defined(__APPLE__)
    case_upstream_connect_nonblocking();   /* 第132轮：上游非阻塞建连 */
    case_dns_async_proxy();                /* 第133轮：域名异步解析 */
#if defined(__linux__)
    case_dns_disabled_fail();              /* 11c：解析线程不可用不回退同步 DNS */
#endif
#endif
#if defined(__linux__)
    case_legacy_proxy_connect_timeout();   /* 7a：legacy worker 反代建连限时 */
#endif

    printf("\n==== 汇总: %d 项, 通过 %d, 失败 %d ====\n",
           g_total, g_total - g_fail, g_fail);
    return g_fail == 0 ? 0 : 1;
}
