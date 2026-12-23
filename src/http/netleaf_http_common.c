/*
 * NetLeaf HTTP/2 公共逻辑（平台无关）。
 *
 * 本文件实现 nl_http_parse_request / hpack_* / h2_* /
 * 请求响应访问器等纯逻辑函数，原先在 linux/macos/windows 三份
 * netleaf_http_*.c 中重复出现，现统一抽到这里，仅保留一份。
 *
 * 平台相关的 I/O（TCP 写 h2 帧）通过 nl_http_io_t 函数表
 * 注入，使本文件不直接依赖 <sys/socket.h> / <pthread.h> / <winsock2.h>。
 */
/* 本文件即原长名接口的实现体：关闭自身 deprecated 告警（约定见 netleaf_http.h L32-34） */
#define NL_HTTP_INTERNAL_BUILD

#include "netleaf_http_internal.h"
#include "../common/nl_ws_frame.h"   /* WS 帧/会话：H1 Upgrade 与 H2 Extended CONNECT 共用 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>   /* SIZE_MAX（Content-Length 溢出防护上限） */
#include <strings.h>  /* strcasecmp（keep-alive / WS 升级判定） */
#if defined(_WIN32) && !defined(strcasecmp)
#define strcasecmp _stricmp
#endif

/* ============================================================
 * 公共静态数据
 * ============================================================ */

/* H2 连接预流（"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"，共 24 字节）。
 * 供各平台线程比较预流，故为非 static 并由 internal 头 extern 声明。 */
const char* h2_preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

static const char* hpack_static_table[][2] = {
    {":authority", ""},
    {":method", "GET"},
    {":method", "POST"},
    {":path", "/"},
    {":path", "/index.html"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "200"},
    {":status", "204"},
    {":status", "206"},
    {":status", "304"},
    {":status", "400"},
    {":status", "404"},
    {":status", "500"},
    {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate"},
    {"accept-language", ""},
    {"accept-ranges", ""},
    {"accept", ""},
    {"access-control-allow-origin", ""},
    {"age", ""},
    {"allow", ""},
    {"authorization", ""},
    {"cache-control", ""},
    {"content-disposition", ""},
    {"content-encoding", ""},
    {"content-language", ""},
    {"content-length", ""},
    {"content-location", ""},
    {"content-range", ""},
    {"content-type", ""},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"expect", ""},
    {"expires", ""},
    {"from", ""},
    {"host", ""},
    {"if-match", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"if-range", ""},
    {"if-unmodified-since", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"max-forwards", ""},
    {"proxy-authenticate", ""},
    {"proxy-authorization", ""},
    {"range", ""},
    {"referer", ""},
    {"refresh", ""},
    {"retry-after", ""},
    {"server", ""},
    {"set-cookie", ""},
    {"strict-transport-security", ""},
    {"transfer-encoding", ""},
    {"user-agent", ""},
    {"vary", ""},
    {"via", ""},
    {"www-authenticate", ""}
};

/* ============================================================
 * HTTP/1 解析
 * ============================================================ */

/* static：仅本文件使用。原先经 NL_HTTP_INT_API 导出为全局符号，同库内调用
 * 也要走 PLT 间接跳转（第213轮反汇编确认），无谓增加每次请求的开销。 */
static long nl_http_find_terminator(const char* buf, size_t total) {
    if (total < 4) return -1;
    /* 用 memchr 跳到候选 '\r'（SIMD 加速），而非逐字节比 4 个字符：
     * 原实现在整个缓冲上每字节做 4 次比较，头部终止符通常在几百字节处，
     * 一次请求就要上千次比较；memchr 每周期可扫十余字节（第214轮）。
     * end 取 total-3，保证命中位置 p 满足 p+3 <= buf+total-1。 */
    const char* end = buf + total - 3;
    const char* p = buf;
    while (p < end) {
        p = (const char*)memchr(p, '\r', (size_t)(end - p));
        if (!p) return -1;
        if (p[1] == '\n' && p[2] == '\r' && p[3] == '\n')
            return (long)(p - buf);
        p++;
    }
    return -1;
}

#include "../common/nl_upload.h"

nlh_http_method_t nl_http_parse_method(const char* method) {
    if (strcmp(method, "GET") == 0) return NL_HTTP_GET;
    if (strcmp(method, "POST") == 0) return NL_HTTP_POST;
    if (strcmp(method, "PUT") == 0) return NL_HTTP_PUT;
    if (strcmp(method, "DELETE") == 0) return NL_HTTP_DELETE;
    if (strcmp(method, "HEAD") == 0) return NL_HTTP_HEAD;
    if (strcmp(method, "OPTIONS") == 0) return NL_HTTP_OPTIONS;
    if (strcmp(method, "PATCH") == 0) return NL_HTTP_PATCH;
    if (strcmp(method, "TRACE") == 0) return NL_HTTP_TRACE;     /* 第205轮 */
    if (strcmp(method, "CONNECT") == 0) return NL_HTTP_CONNECT; /* 第205轮 */
    return NL_HTTP_UNKNOWN;
}

int nl_http_parse_request(nl_http_request_t* req, const char* data, size_t len) {
    memset(req, 0, sizeof(*req));
    req->version = NL_HTTP_VERSION_1_1;

    /* 只复制头部。原实现 malloc(len+1) 把整个请求复制一遍，而 len 是含 body
     * 的完整长度（上限 64MiB），随后 body 又要复制进 req->body——带 body 的
     * 请求等于白做一次 body 级的 malloc+memcpy+free，只为解析几百字节的头。
     * 头部终止符由 nl_http_find_terminator 定位（本文件 static，SIMD memchr）。
     * 找不到终止符时退回 len，行为与原实现逐字节一致。 */
    long term = nl_http_find_terminator(data, len);
    size_t hlen = (term >= 0) ? (size_t)term + 4 : len;

    char* buffer = malloc(hlen + 1);
    if (!buffer) return -1;
    memcpy(buffer, data, hlen);
    buffer[hlen] = '\0';

    char* line = buffer;
    char* end = strstr(line, "\r\n");
    if (!end) {
        free(buffer);
        return -1;
    }
    *end = '\0';

    char method[16], path[NL_HTTP_MAX_PATH], version[16];
    /* 手工切分请求行。sscanf 的 "%15s %4095s %15s" 走 locale 感知的通用
     * 格式化解析，实测 200ns/次；手工定位分隔符约 20ns（第4b轮）。
     * 超长直接拒绝而非静默截断——与本项目「头字段超限不再截断」的取向一致。
     * version 只取到下一个空白，与 sscanf 的 %15s 语义一致。 */
    {
        const char* s1 = line;
        const char* sp1 = strchr(s1, ' ');
        const char* s2 = sp1 ? sp1 + 1 : NULL;
        while (s2 && *s2 == ' ') s2++;          /* 允许连续空格，同 sscanf */
        const char* sp2 = s2 ? strchr(s2, ' ') : NULL;
        const char* s3 = sp2 ? sp2 + 1 : NULL;
        while (s3 && (*s3 == ' ' || *s3 == '\t')) s3++;
        const char* ve = s3;
        while (ve && *ve && *ve != ' ' && *ve != '\t') ve++;

        size_t mlen = sp1 ? (size_t)(sp1 - s1) : 0;
        size_t plen = sp2 ? (size_t)(sp2 - s2) : 0;
        size_t vlen = ve && s3 ? (size_t)(ve - s3) : 0;

        if (!sp1 || !sp2 || !s3 || mlen == 0 || plen == 0 || vlen == 0) {
            free(buffer);
            return -1;          /* 请求行格式非法（缺字段/空字段）→ 上层 400 */
        }
        if (plen >= sizeof(path)) {
            free(buffer);
            return -3;          /* URI 超长 → 上层 414 Request-URI Too Long */
        }
        if (mlen >= sizeof(method) || vlen >= sizeof(version)) {
            free(buffer);
            return -1;          /* 方法/版本字段超长 → 上层 400 */
        }
        memcpy(method, s1, mlen); method[mlen] = '\0';
        memcpy(path, s2, plen);   path[plen]   = '\0';
        memcpy(version, s3, vlen); version[vlen] = '\0';
    }

    req->method = nl_http_parse_method(method);
    memcpy(req->path, path, strlen(path) < NL_HTTP_MAX_PATH ? strlen(path) + 1 : NL_HTTP_MAX_PATH - 1);
    req->path[NL_HTTP_MAX_PATH - 1] = '\0';

    if (strstr(version, "2.0") != NULL) {
        req->version = NL_HTTP_VERSION_2;
    } else if (strstr(version, "1.1") != NULL) {
        req->version = NL_HTTP_VERSION_1_1;
    } else {
        req->version = NL_HTTP_VERSION_1_0;
    }

    line = end + 2;
    while (line < buffer + hlen && *line) {
        end = strstr(line, "\r\n");
        if (!end) break;
        *end = '\0';

        if (strlen(line) == 0) {
            line = end + 2;
            break;
        }

        char* colon = strchr(line, ':');
        if (colon) {
            /* Dispatch only accepts normalized requests. The reader removes
             * TE after validating the whole body; raw TE must not reach a handler. */
            if (colon - line == 17 && nl_upload_eq(line, 17, "transfer-encoding")) {
                free(buffer);
                nl_http_headers_free(req->headers, req->header_count);
                return -1;
            }
            /* v3.1.0：头字段超限（名字 ≥128B、值 >4096B、条目 >64）
             * 不再静默截断/丢弃，返回 -2 让上层回 431（RFC 6585）。
             * 值上限 4096 为规范要求；头值改为动态分配（第200轮）。 */
            if (req->header_count >= MAX_HEADERS) {
                free(buffer);
                nl_http_headers_free(req->headers, req->header_count);
                return -2;
            }
            *colon = '\0';
            char* value = colon + 1;
            while (*value == ' ') value++;
            if (strlen(line) >= MAX_HEADER_NAME || strlen(value) > MAX_HEADER_VALUE) {
                free(buffer);
                nl_http_headers_free(req->headers, req->header_count);
                return -2;
            }
            snprintf(req->headers[req->header_count].name, MAX_HEADER_NAME, "%s", line);
            /* 按需分配头值（不再内嵌 4KB 缓冲，结构体从 270KB 回落到约 9KB） */
            {
                size_t vlen = strlen(value);
                char* vbuf = (char*)malloc(vlen + 1);
                if (!vbuf) {
                    free(buffer);
                    nl_http_headers_free(req->headers, req->header_count);
                    return -1;
                }
                memcpy(vbuf, value, vlen + 1);
                req->headers[req->header_count].value = vbuf;
            }
            req->header_count++;
        }

        line = end + 2;
    }

    /* body 直接从原始 data 取（头部之后那 hlen 字节不经 buffer），
     * 与原先从 buffer 取结果一致：buffer[0..hlen) 就是 data[0..hlen) 的副本。 */
    if (hlen < len) {
        size_t body_len = len - hlen;
        req->body = malloc(body_len + 1);
        if (!req->body) {
            free(buffer);
            nl_http_headers_free(req->headers, req->header_count);
            return -1;
        } else {
            memcpy(req->body, data + hlen, body_len);
            req->body[body_len] = '\0';
            req->body_size = body_len;
        }
    }

    free(buffer);
    return 0;
}

void nl_http_generate_response_http1(nl_http_response_t* resp, char** out, size_t* out_len) {
    /* 文件响应只序列化头部：正文由调用方流式发出（TLS 必须加密，无法内核零拷贝）。
     * 精确计算所需容量：原先固定 malloc(16KB+body) 让每个响应都申请 16KB，
     * 小响应（错误页/JSON）下是纯浪费；这里按头部实际长度一次分配。 */
    size_t body_len = (!resp->file_path && resp->body) ? resp->body_size : 0;
    size_t cap = 64;                       /* 状态行 + 结尾空行 */
    int content_len_added = 0;
    for (int i = 0; i < resp->header_count; i++) {
        if (strcmp(resp->headers[i].name, "Content-Length") == 0)
            content_len_added = 1;
        cap += strlen(resp->headers[i].name) + strlen(resp->headers[i].value) + 4;
    }
    if (!content_len_added && (resp->file_path || resp->body))
        cap += 48;                         /* "Content-Length: %zu\r\n" */
    cap += body_len + 1;                   /* 正文 + 结尾 NUL */

    char* buffer = (char*)malloc(cap);
    if (!buffer) {
        *out = NULL;
        *out_len = 0;
        return;
    }

    size_t len = 0;
    int n = snprintf(buffer, cap, "HTTP/1.1 %d OK\r\n", resp->status);
    if (n < 0 || (size_t)n >= cap) { free(buffer); *out = NULL; *out_len = 0; return; }
    len = (size_t)n;

    for (int i = 0; i < resp->header_count; i++) {
        n = snprintf(buffer + len, cap - len, "%s: %s\r\n",
                     resp->headers[i].name, resp->headers[i].value);
        if (n < 0) { free(buffer); *out = NULL; *out_len = 0; return; }
        if ((size_t)n >= cap - len) { len = cap; break; }   /* 理论容量已用尽 */
        len += (size_t)n;
    }

    if (len < cap && !content_len_added && (resp->file_path || resp->body)) {
        size_t clen = resp->file_path ? resp->file_size : resp->body_size;
        n = snprintf(buffer + len, cap - len, "Content-Length: %zu\r\n", clen);
        if (n < 0) { free(buffer); *out = NULL; *out_len = 0; return; }
        if ((size_t)n >= cap - len) len = cap;
        else len += (size_t)n;
    }

    if (len < cap) {
        n = snprintf(buffer + len, cap - len, "\r\n");
        if (n < 0) { free(buffer); *out = NULL; *out_len = 0; return; }
        if ((size_t)n >= cap - len) len = cap;
        else len += (size_t)n;
    }

    if (body_len > 0 && len + body_len <= cap) {
        memcpy(buffer + len, resp->body, body_len);
        len += body_len;
    }

    *out = buffer;
    *out_len = len;
}

/* nlh_client_request 的 out_buf 返回原始响应（状态行+头+\r\n\r\n+body），
 * 本函数返回 body 起点偏移，供调用方切割；未找到头结束符返回 0。 */
size_t nlh_resp_body_offset(const char* raw, size_t len) {
    if (!raw || len < 4) return 0;
    long t = nl_http_find_terminator(raw, len);
    if (t < 0) return 0;
    return (size_t)t + 4;
}

/* ============================================================
 * 传输无关的请求读取 / 文件流式发送
 *
 * TLS 会话只能走用户态加密收发，无法复用内核 sendfile/TransmitFile，
 * 故这里提供一份"读满整个请求（含 Content-Length body）"与"分块读文件"
 * 的公共实现，三平台 TLS 会话共用，避免三份重复且易漏的逻辑。
 * ============================================================ */

/* 大小写不敏感前缀比较（不依赖 strncasecmp，MSVC/POSIX 皆可）。
 * 长度由 NL_CI_PREFIX 以字面量长度传入：原先 lit 走 const char* 形参，编译器
 * 折叠不了 strlen，每次调用都过一遍 PLT，且本函数无法内联——实测这是头扫描
 * 每头行 68ns 的主因（第213轮）。大小写转换编译后已是 cmov，无分支。 */
static inline int nl_http_ci_prefix(const char* s, size_t len,
                                    const char* lit, size_t lit_len) {
    if (len < lit_len) return 0;
    for (size_t i = 0; i < lit_len; i++) {
        char a = s[i], b = lit[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}
#define NL_CI_PREFIX(s, len, lit) nl_http_ci_prefix((s), (len), (lit), sizeof(lit) - 1)

/* 扫描请求头：返回 -1 头部未齐，0 头部已齐但 body 未收满，1 视为完整。
 * need_total 输出"完整请求所需的缓冲字节数（含结尾 NUL）"，未知时为 0。 */
static int nl_http_scan_request(const char* buf, size_t total, size_t* need_total,
                                nl_upload_t* upload) {
    *need_total = 0;
    long term = nl_http_find_terminator(buf, total);
    if (term < 0) return -1;

    size_t header_len = (size_t)term + 4;
    size_t content_len = 0;
    int has_len = 0;
    int framing = nl_upload_headers(upload, buf, header_len);
    if (framing < 0) return -2;
    if (framing > 0) return 0; /* reader tracks chunk boundaries separately */

    /* eoh 指向最后一个头行的 \r\n 之后（term+2），而非 term：
     * term 处是"最后一行的 \r"，其 \n 在 term+1。原先 eoh=buf+term 会让
     * 最后一行（常见就是 Content-Length）的 \n 落在 memchr 范围之外而被
     * 跳过——has_len 恒为 0、请求被提前判为完整（v3.1.0 修复）。 */
    const char* eoh = buf + (size_t)term + 2;
    const char* p = buf;
    const char* eol = memchr(p, '\n', (size_t)(eoh - p));
    if (!eol) return -1;
    p = eol + 1;                      /* 跳过请求行 */

    while (p < eoh) {
        eol = memchr(p, '\n', (size_t)(eoh - p));
        if (!eol) break;
        size_t line_len = (size_t)(eol - p);
        if (line_len && p[line_len - 1] == '\r') line_len--;
        if (line_len == 0) break;     /* 空行：头部结束 */

        /* 首字节分派：只有 C/c 开头的行才进 Content-Length 比较。原本每个头行
         * 都要先试 CL（14 字符）、不中再试 TE（17 字符），9 头请求约 15 次调用；
         * 改后只剩真正命中的几次（第213轮实测每头行 68ns）。 */
        unsigned char fc = (unsigned char)*p;
        if ((fc == 'C' || fc == 'c') &&
            NL_CI_PREFIX(p, line_len, "Content-Length")) {
            const char* colon = memchr(p, ':', line_len);
            if (colon) {
                /* 头名必须精确等于 Content-Length。原实现只做前缀匹配，
                 * `Content-LengthX: 5` 也会被当成正规 Content-Length 解析，
                 * CL 值随之误判（A7/A9 语义被绕过）。 */
                const char* ne = colon;
                while (ne > p && (ne[-1] == ' ' || ne[-1] == '\t')) ne--;
                if ((size_t)(ne - p) != sizeof("Content-Length") - 1) {
                    /* 非同名头：不当作 CL，继续走后续头处理 */
                } else {
                /* A7/A9：值必须为纯数字（至少一位）；dup-CL 值必须一致，
                 * 否则返回 -2（非法）→ 上层 400。原 strtoul 对 "abc"/"-5"
                 * 静默得 0（照常 200）、重复头后者覆盖前者（body 消费
                 * 错位导致读取循环等不齐而挂起）。 */
                const char* v = colon + 1;
                const char* ve = p + line_len;
                while (v < ve && (*v == ' ' || *v == '\t')) v++;
                if (v >= ve) return -2;                 /* 空值 */
                size_t val = 0;
                int any = 0, bad = 0;
                while (v < ve && *v >= '0' && *v <= '9') {
                    /* 上限按 SIZE_MAX 自适应（(size_t)1<<52 在 32 位平台
                     * 移位越界为 UB 且失去乘 10 溢出防护）：保证下一步
                     * val*10+digit 不越过 SIZE_MAX */
                    if (val > (SIZE_MAX - 9) / 10) { bad = 1; break; }
                    val = val * 10 + (size_t)(*v - '0');
                    any = 1;
                    v++;
                }
                while (v < ve && (*v == ' ' || *v == '\t')) v++;
                if (bad || !any || v != ve) return -2;  /* 尾部残留非空白 → 非法 */
                if (has_len && content_len != val) return -2;   /* A7：重复且不一致 */
                content_len = val;
                has_len = 1;
                }
            }
        }
        p = eol + 1;
    }

    if (!has_len) return 1;

    if (content_len >= SIZE_MAX - header_len) return -2;
    size_t need = header_len + content_len;
    *need_total = need + 1;                      /* 预留 NUL */
    return total >= need ? 1 : 0;
}

/* 请求头中是否带 "Expect: 100-continue"（大小写不敏感）。
 * 用于在收 body 前先回 100 Continue，消除客户端上传前的白等。 */
static int nl_http_expect_100(const char* buf, size_t total) {
    long term = nl_http_find_terminator(buf, total);
    if (term < 0) return 0;
    /* 同 scan：eoh 需覆盖最后一个头行的 \n（term+1），否则最后一行漏扫 */
    const char* eoh = buf + (size_t)term + 2;
    const char* p = buf;
    const char* eol = memchr(p, '\n', (size_t)(eoh - p));
    if (!eol) return 0;
    p = eol + 1;                      /* 跳过请求行 */
    while (p < eoh) {
        eol = memchr(p, '\n', (size_t)(eoh - p));
        if (!eol) break;
        size_t line_len = (size_t)(eol - p);
        if (line_len && p[line_len - 1] == '\r') line_len--;
        if (line_len == 0) break;
        unsigned char ec = (unsigned char)*p;
        if ((ec == 'E' || ec == 'e') &&
            NL_CI_PREFIX(p, line_len, "Expect")) {
            const char* colon = memchr(p, ':', line_len);
            if (colon) {
                const char* v = colon + 1;
                const char* ve = p + line_len;
                for (const char* q = v; q + 12 <= ve; q++) {
                    /* "100-continue" 只可能起始于 '1'（该字符无大小写） */
                    if (*q == '1' &&
                        NL_CI_PREFIX(q, (size_t)(ve - q), "100-continue"))
                        return 1;
                }
            }
        }
        p = eol + 1;
    }
    return 0;
}

char* nl_http_read_request_full(nl_http_recv_fn recv_fn, void* ctx,
                                nl_http_write_fn continue_cb, void* continue_ctx,
                                size_t initial_cap, size_t max_cap,
                                size_t* out_len, int* out_bc) {
    if (out_len) *out_len = 0;
    if (out_bc) *out_bc = 0;          /* 未扫描即返回：按"未收满"处理 */
    if (!recv_fn) return NULL;

    if (initial_cap < 1024) initial_cap = 1024;
    if (max_cap < initial_cap) max_cap = initial_cap;

    size_t cap = initial_cap;
    char* buf = (char*)malloc(cap);
    if (!buf) return NULL;
    size_t total = 0;
    size_t need = 0;
    int have_need = 0;
    int cont_sent = 0;
    nl_upload_t upload = {0};
    buf[0] = '\0';

    for (;;) {
        size_t want;
        if (have_need) {
            /* 头部已齐：只读 Content-Length 剩余字节，避免把后续
             * keep-alive 的下一请求数据一起吞进来。
             * need 含结尾 NUL（scan 返回 header+CL+1），实际请求字节是 need-1。
             * 原实现 want = need - total 会多要 1 字节：既把下一请求的首字节
             * 吞掉，又让 total 达到 need 时 `buf[total]='\0'` 写到 cap 之外
             * （realloc 恰按 need 分配），堆越界写 1 字节。 */
            if (total >= need - 1) break;
            want = need - 1 - total;
        } else {
            /* 头部过长撑满缓冲：扩容后继续读（上限 max_cap） */
            if (total >= cap - 1) {
                if (cap >= max_cap) break;
                size_t ncap = cap > max_cap / 2 ? max_cap : cap * 2;
                char* nb = (char*)realloc(buf, ncap);
                if (!nb) break;
                buf = nb;
                cap = ncap;
            }
            want = cap - 1 - total;
        }
        if (want == 0) break;

        long n = recv_fn(ctx, buf + total, want);
        if (n <= 0) {
            if (upload.header && out_bc) *out_bc = -1; /* truncated chunk */
            break;
        }
        total += (size_t)n;
        buf[total] = '\0';

        size_t next_need = 0;
        int st = upload.header ? 0 : nl_http_scan_request(buf, total, &next_need, &upload);
        if (st == 0 && upload.header) {
            int rc = nl_upload_scan(&upload, buf, total, max_cap - 1);
            if (rc == -2 || (!rc && total == max_cap - 1)) break; /* 413 */
            if (rc == 1 && nl_upload_commit(&upload, buf, &total)) rc = -1;
            st = rc < 0 ? -2 : rc;
        }
        /* 据此给出完整性判定供调用方直接使用：原先返回后调用方还要拿同一
         * 缓冲再扫一遍头才能判定 400/413（第214轮消除该重复扫描）。 */
        if (out_bc) *out_bc = (st == -2) ? -1 : (st == 1);
        if (st == 1) break;          /* 完整请求 */
        if (st == -2) break;         /* A7/A8/A9：非法请求立即返回已读部分，
                                      * 上层判 -1 回 400（原：坏值按 0 等错
                                      * 长度挂起、chunked 判完整留残体） */
        if (st < 0) continue;        /* 头部未齐，继续读 */

        /* 头部已齐、body 未收满 */
        have_need = !upload.header;
        need = next_need;
        if (need > max_cap) break;   /* 超出上限：返回已读部分，由上层回 413 */

        /* 客户端带 Expect: 100-continue 时先回 100 Continue，否则 curl 等
         * 客户端会白等约 1s 才开始上传（v3.1.0）。超限请求不回 100，直接
         * 走上层 413，避免无谓地收完超大 body。 */
        if (!cont_sent) {
            cont_sent = 1;
            if (continue_cb && nl_http_expect_100(buf, total)) {
                static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                (void)continue_cb(continue_ctx, cont, sizeof(cont) - 1);
            }
        }

        if (need > cap) {
            char* nb = (char*)realloc(buf, need);
            if (!nb) break;
            buf = nb;
            cap = need;
        }
    }

    if (total == 0) {
        free(buf);
        return NULL;
    }
    if (out_len) *out_len = total;
    return buf;
}

int nl_http_stream_file_chunks(const char* path, size_t max_size,
                               nl_http_write_fn write_cb, void* ctx) {
    if (!path || !write_cb) return -1;

    FILE* f = fopen(path, "rb");
    if (!f) return -1;

    enum { NL_STREAM_CHUNK = 65536 };
    char* buf = (char*)malloc(NL_STREAM_CHUNK);
    if (!buf) {
        fclose(f);
        return -1;
    }

    int rc = 0;
    size_t sent = 0;
    while (sent < max_size) {
        size_t want = max_size - sent;
        if (want > NL_STREAM_CHUNK) want = NL_STREAM_CHUNK;
        size_t got = fread(buf, 1, want, f);
        if (got == 0) break;
        if (write_cb(ctx, buf, got) != 0) { rc = -1; break; }
        sent += got;
    }

    free(buf);
    fclose(f);
    return rc;
}

/* 公共 WS 帧发送入口：明文 HTTP/HTTPS 的 WS 回调统一使用（conn 为 core WS 会话句柄） */
int nl_http_ws_send(void* conn, const void* data, size_t len, int opcode) {
    return nl_ws_session_send(conn, data, len, opcode);
}

/* ============================================================
 * 平台无关连接会话（core HTTP 协议状态机单一实现）
 *
 * 明文 socket 与 TLS 会话都经 nl_http_stream_t 接入：core 负责 HTTP/1.1、
 * HTTP/2 与 WS 升级后的协议处理；netleaf_https 只用 tls2/3 提供 TLS 传输，
 * 负责把 core 的 HTTP/WS 变成 HTTPS/WSS。
 * ============================================================ */

/* 不区分大小写子串查找（Connection 多值如 "keep-alive, Upgrade"） */
static int nl_http_contains_ci(const char* s, const char* needle) {
    if (!s || !needle) return 0;
    size_t nl2 = strlen(needle);
    for (; *s; s++) {
        size_t i = 0;
        for (; i < nl2; i++) {
            char a = s[i], b = needle[i];
            if (!a) return 0;
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
        }
        if (i == nl2) return 1;
    }
    return 0;
}

int nl_http_is_ws_upgrade(const nl_http_request_t* req) {
    if (!req) return 0;
    const char* up = nl_http_request_get_header(req, "Upgrade");
    const char* ck = nl_http_request_get_header(req, "Connection");
    const char* wk = nl_http_request_get_header(req, "Sec-WebSocket-Key");
    if (!up || !ck || !wk || !wk[0]) return 0;
    if (strcasecmp(up, "websocket") != 0) return 0;
    return nl_http_contains_ci(ck, "upgrade");
}

int nl_http_run_h1_session(nl_http_stream_t* st, nl_http_handler handler,
                           void* user_data,
                           nl_http_ws_on_message_fn ws_on_message,
                           nl_http_ws_on_close_fn ws_on_close,
                           void* ws_user_data) {
    if (!st || !st->recv || !st->send) return -1;

    int keep_alive = 1;
    while (keep_alive) {
        size_t total = 0;
        int bc = -1;
        char* buffer = nl_http_read_request_full(st->recv, st->ctx,
                                                 st->send, st->ctx,
                                                 BUFFER_SIZE, NL_HTTP_MAX_REQUEST,
                                                 &total, &bc);
        if (!buffer || total == 0) { free(buffer); break; }

        /* 非法请求（dup-CL 冲突 / chunked / 坏 CL 值）→ 400 关闭 */
        if (bc < 0) {
            static const char r400[] = "HTTP/1.1 400 Bad Request\r\n"
                                       "Connection: close\r\nContent-Length: 0\r\n\r\n";
            (void)st->send(st->ctx, r400, sizeof(r400) - 1);
            free(buffer);
            break;
        }
        /* 请求体超上限（64MiB）→ 413 关闭 */
        if (bc == 0) {
            static const char r413[] = "HTTP/1.1 413 Request Entity Too Large\r\n"
                                       "Connection: close\r\nContent-Length: 0\r\n\r\n";
            (void)st->send(st->ctx, r413, sizeof(r413) - 1);
            free(buffer);
            break;
        }

        nl_http_request_t* req = (nl_http_request_t*)malloc(sizeof(*req));
        nl_http_response_t* resp = (nl_http_response_t*)malloc(sizeof(*resp));
        if (!req || !resp) { free(req); free(resp); free(buffer); break; }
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
            /* 同端口 WS 升级（HTTP/1.1 Upgrade）：core 自己构造 101 并运行
             * core WS 会话（h1 的 HTTP 与 WS 同端口） */
            if (ws_on_message && nl_http_is_ws_upgrade(req)) {
                char resp101[NL_WS_101_RESP_MAX];
                size_t r101 = 0;
                if (nl_ws_build_101_response(buffer, resp101,
                                             sizeof(resp101), &r101) == 0) {
                    int ok = (r101 > 0 &&
                              st->send(st->ctx, resp101, r101) == 0);
                    if (req->body) free(req->body);
                    nl_http_headers_free(req->headers, req->header_count);
                    nl_http_headers_free(resp->headers, resp->header_count);
                    free(req);
                    free(resp);
                    free(buffer);
                    if (ok) {
                        nl_ws_stream_t ws;
                        ws.ctx = st->ctx;
                        ws.recv = st->recv;
                        ws.send = st->send;
                        (void)nl_ws_session_run(
                            &ws, (nl_ws_session_on_message)ws_on_message,
                            (nl_ws_session_on_close)ws_on_close, ws_user_data);
                    }
                    break;
                }
            }
            if (handler) {
                handler(req, resp, user_data);
            } else {
                nl_http_response_set_body(resp,
                    "<html><body><h1>Hello, NetLeaf HTTP/1.1!</h1></body></html>", 53);
            }
        } else if (parse_rc == -2) {
            keep_alive = 0;
            resp->status = 431;
            nl_http_response_set_header(resp, "Connection", "close");
            nl_http_response_set_body(resp, "", 0);
        } else if (parse_rc == -3) {
            keep_alive = 0;
            resp->status = 414;
            nl_http_response_set_header(resp, "Connection", "close");
            nl_http_response_set_body(resp, "", 0);
        } else {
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
            (void)st->send(st->ctx, response_data, response_len);
        free(response_data);

        if (resp->file_path) {
            nl_http_stream_file_chunks(resp->file_path, resp->file_size,
                                       st->send, st->ctx);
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
    return 0;
}

/* H2 写帧经 stream 发送（协议帧构造/状态机在 core，传输由 stream 提供） */
static int nl_http_stream_h2_write(struct nl_http_io* io, nl_http_handle_t handle,
                                   const uint8_t* data, size_t len) {
    (void)handle;
    nl_http_stream_t* st = (nl_http_stream_t*)io->user;
    if (!st || !st->send) return -1;
    return st->send(st->ctx, (const char*)data, len) == 0 ? (int)len : -1;
}

int nl_http_run_h2_session(nl_http_stream_t* st, nl_http_handler handler,
                           void* user_data,
                           nl_http_ws_on_message_fn ws_on_message,
                           nl_http_ws_on_close_fn ws_on_close,
                           void* ws_user_data) {
    if (!st || !st->recv || !st->send) return -1;

    struct nl_http2_connection conn;
    h2_connection_init(&conn, (nl_http_handle_t)0);
    NL_HTTP_MUTEX_INIT(&conn.mutex);
    conn.ws_on_message = ws_on_message;
    conn.ws_on_close = ws_on_close;
    conn.ws_user_data = ws_user_data;
    conn.local_settings.enable_connect_protocol = ws_on_message ? 1 : 0;

    struct nl_http_io io;
    memset(&io, 0, sizeof(io));
    io.write_h2_frame = nl_http_stream_h2_write;
    io.user = st;

    /* 累积缓冲：传输边界与 H2 帧边界无关，帧头与载荷可能被拆分到多次读 */
    size_t cap = BUFFER_SIZE;
    uint8_t* acc = (uint8_t*)malloc(cap);
    if (!acc) {
        NL_HTTP_MUTEX_DESTROY(&conn.mutex);
        h2_connection_cleanup(&conn);
        return -1;
    }
    size_t have = 0;
    int preface_done = 0;

    for (;;) {
        if (have == cap) {
            size_t ncap = cap * 2;
            uint8_t* nacc = (uint8_t*)realloc(acc, ncap);
            if (!nacc) break;
            acc = nacc;
            cap = ncap;
        }
        long n = st->recv(st->ctx, (char*)acc + have, cap - have);
        if (n <= 0) break;
        have += (size_t)n;

        size_t offset = 0;
        if (!preface_done) {
            if (have < H2_PREFACE_LEN) continue;
            if (memcmp(acc, h2_preface, H2_PREFACE_LEN) != 0) break;
            preface_done = 1;
            conn.preface_sent = 1;
            h2_send_settings(&io, (nl_http_handle_t)0, &conn);
            offset = H2_PREFACE_LEN;
        }

        while (offset + 9 <= have) {
            struct nl_h2_frame_header header;
            h2_frame_header_read(acc + offset, &header);
            if (header.length > H2_MAX_FRAME_SIZE) { have = 0; goto done; }
            if (offset + 9 + header.length > have) break;
            h2_process_frame(&io, (nl_http_handle_t)0, &conn,
                             acc + offset, 9 + header.length,
                             handler, user_data);
            offset += 9 + header.length;
        }
        if (offset > 0) {
            memmove(acc, acc + offset, have - offset);
            have -= offset;
        }
    }
done:
    free(acc);
    NL_HTTP_MUTEX_DESTROY(&conn.mutex);
    h2_connection_cleanup(&conn);
    return 0;
}

/* ============================================================
 * HPACK
 * ============================================================ */

/* ------------------------------------------------------------
 * Huffman 编解码（RFC 7541 Appendix B）
 *
 * 码表与 quic 扩展的 quictls_huffman.c 同源（同一 RFC 附录），
 * 但扩展与主库不共享符号，故主库独立实现一份（HPACK 解码端
 * 必须支持 Huffman，否则无法解析主流客户端的头块）。
 * ------------------------------------------------------------ */

/* RFC 7541 Appendix B 霍夫曼码表（code, bits）；最后一项为 EOS */
static const struct { uint32_t code; uint8_t bits; } hpack_huff_code[257] = {
    { 0x1ff8, 13 }, { 0x7fffd8, 23 }, { 0xfffffe2, 28 }, { 0xfffffe3, 28 },
    { 0xfffffe4, 28 }, { 0xfffffe5, 28 }, { 0xfffffe6, 28 }, { 0xfffffe7, 28 },
    { 0xfffffe8, 28 }, { 0xffffea, 24 }, { 0x3ffffffc, 30 }, { 0xfffffe9, 28 },
    { 0xfffffea, 28 }, { 0x3ffffffd, 30 }, { 0xfffffeb, 28 }, { 0xfffffec, 28 },
    { 0xfffffed, 28 }, { 0xfffffee, 28 }, { 0xfffffef, 28 }, { 0xffffff0, 28 },
    { 0xffffff1, 28 }, { 0xffffff2, 28 }, { 0x3ffffffe, 30 }, { 0xffffff3, 28 },
    { 0xffffff4, 28 }, { 0xffffff5, 28 }, { 0xffffff6, 28 }, { 0xffffff7, 28 },
    { 0xffffff8, 28 }, { 0xffffff9, 28 }, { 0xffffffa, 28 }, { 0xffffffb, 28 },
    { 0x14, 6 }, { 0x3f8, 10 }, { 0x3f9, 10 }, { 0xffa, 12 },
    { 0x1ff9, 13 }, { 0x15, 6 }, { 0xf8, 8 }, { 0x7fa, 11 },
    { 0x3fa, 10 }, { 0x3fb, 10 }, { 0xf9, 8 }, { 0x7fb, 11 },
    { 0xfa, 8 }, { 0x16, 6 }, { 0x17, 6 }, { 0x18, 6 },
    { 0x0, 5 }, { 0x1, 5 }, { 0x2, 5 }, { 0x19, 6 },
    { 0x1a, 6 }, { 0x1b, 6 }, { 0x1c, 6 }, { 0x1d, 6 },
    { 0x1e, 6 }, { 0x1f, 6 }, { 0x5c, 7 }, { 0xfb, 8 },
    { 0x7ffc, 15 }, { 0x20, 6 }, { 0xffb, 12 }, { 0x3fc, 10 },
    { 0x1ffa, 13 }, { 0x21, 6 }, { 0x5d, 7 }, { 0x5e, 7 },
    { 0x5f, 7 }, { 0x60, 7 }, { 0x61, 7 }, { 0x62, 7 },
    { 0x63, 7 }, { 0x64, 7 }, { 0x65, 7 }, { 0x66, 7 },
    { 0x67, 7 }, { 0x68, 7 }, { 0x69, 7 }, { 0x6a, 7 },
    { 0x6b, 7 }, { 0x6c, 7 }, { 0x6d, 7 }, { 0x6e, 7 },
    { 0x6f, 7 }, { 0x70, 7 }, { 0x71, 7 }, { 0x72, 7 },
    { 0xfc, 8 }, { 0x73, 7 }, { 0xfd, 8 }, { 0x1ffb, 13 },
    { 0x7fff0, 19 }, { 0x1ffc, 13 }, { 0x3ffc, 14 }, { 0x22, 6 },
    { 0x7ffd, 15 }, { 0x3, 5 }, { 0x23, 6 }, { 0x4, 5 },
    { 0x24, 6 }, { 0x5, 5 }, { 0x25, 6 }, { 0x26, 6 },
    { 0x27, 6 }, { 0x6, 5 }, { 0x74, 7 }, { 0x75, 7 },
    { 0x28, 6 }, { 0x29, 6 }, { 0x2a, 6 }, { 0x7, 5 },
    { 0x2b, 6 }, { 0x76, 7 }, { 0x2c, 6 }, { 0x8, 5 },
    { 0x9, 5 }, { 0x2d, 6 }, { 0x77, 7 }, { 0x78, 7 },
    { 0x79, 7 }, { 0x7a, 7 }, { 0x7b, 7 }, { 0x7ffe, 15 },
    { 0x7fc, 11 }, { 0x3ffd, 14 }, { 0x1ffd, 13 }, { 0xffffffc, 28 },
    { 0xfffe6, 20 }, { 0x3fffd2, 22 }, { 0xfffe7, 20 }, { 0xfffe8, 20 },
    { 0x3fffd3, 22 }, { 0x3fffd4, 22 }, { 0x3fffd5, 22 }, { 0x7fffd9, 23 },
    { 0x3fffd6, 22 }, { 0x7fffda, 23 }, { 0x7fffdb, 23 }, { 0x7fffdc, 23 },
    { 0x7fffdd, 23 }, { 0x7fffde, 23 }, { 0xffffeb, 24 }, { 0x7fffdf, 23 },
    { 0xffffec, 24 }, { 0xffffed, 24 }, { 0x3fffd7, 22 }, { 0x7fffe0, 23 },
    { 0xffffee, 24 }, { 0x7fffe1, 23 }, { 0x7fffe2, 23 }, { 0x7fffe3, 23 },
    { 0x7fffe4, 23 }, { 0x1fffdc, 21 }, { 0x3fffd8, 22 }, { 0x7fffe5, 23 },
    { 0x3fffd9, 22 }, { 0x7fffe6, 23 }, { 0x7fffe7, 23 }, { 0xffffef, 24 },
    { 0x3fffda, 22 }, { 0x1fffdd, 21 }, { 0xfffe9, 20 }, { 0x3fffdb, 22 },
    { 0x3fffdc, 22 }, { 0x7fffe8, 23 }, { 0x7fffe9, 23 }, { 0x1fffde, 21 },
    { 0x7fffea, 23 }, { 0x3fffdd, 22 }, { 0x3fffde, 22 }, { 0xfffff0, 24 },
    { 0x1fffdf, 21 }, { 0x3fffdf, 22 }, { 0x7fffeb, 23 }, { 0x7fffec, 23 },
    { 0x1fffe0, 21 }, { 0x1fffe1, 21 }, { 0x3fffe0, 22 }, { 0x1fffe2, 21 },
    { 0x7fffed, 23 }, { 0x3fffe1, 22 }, { 0x7fffee, 23 }, { 0x7fffef, 23 },
    { 0xfffea, 20 }, { 0x3fffe2, 22 }, { 0x3fffe3, 22 }, { 0x3fffe4, 22 },
    { 0x7ffff0, 23 }, { 0x3fffe5, 22 }, { 0x3fffe6, 22 }, { 0x7ffff1, 23 },
    { 0x3ffffe0, 26 }, { 0x3ffffe1, 26 }, { 0xfffeb, 20 }, { 0x7fff1, 19 },
    { 0x3fffe7, 22 }, { 0x7ffff2, 23 }, { 0x3fffe8, 22 }, { 0x1ffffec, 25 },
    { 0x3ffffe2, 26 }, { 0x3ffffe3, 26 }, { 0x3ffffe4, 26 }, { 0x7ffffde, 27 },
    { 0x7ffffdf, 27 }, { 0x3ffffe5, 26 }, { 0xfffff1, 24 }, { 0x1ffffed, 25 },
    { 0x7fff2, 19 }, { 0x1fffe3, 21 }, { 0x3ffffe6, 26 }, { 0x7ffffe0, 27 },
    { 0x7ffffe1, 27 }, { 0x3ffffe7, 26 }, { 0x7ffffe2, 27 }, { 0xfffff2, 24 },
    { 0x1fffe4, 21 }, { 0x1fffe5, 21 }, { 0x3ffffe8, 26 }, { 0x3ffffe9, 26 },
    { 0xffffffd, 28 }, { 0x7ffffe3, 27 }, { 0x7ffffe4, 27 }, { 0x7ffffe5, 27 },
    { 0xfffec, 20 }, { 0xfffff3, 24 }, { 0xfffed, 20 }, { 0x1fffe6, 21 },
    { 0x3fffe9, 22 }, { 0x1fffe7, 21 }, { 0x1fffe8, 21 }, { 0x7ffff3, 23 },
    { 0x3fffea, 22 }, { 0x3fffeb, 22 }, { 0x1ffffee, 25 }, { 0x1ffffef, 25 },
    { 0xfffff4, 24 }, { 0xfffff5, 24 }, { 0x3ffffea, 26 }, { 0x7ffff4, 23 },
    { 0x3ffffeb, 26 }, { 0x7ffffe6, 27 }, { 0x3ffffec, 26 }, { 0x3ffffed, 26 },
    { 0x7ffffe7, 27 }, { 0x7ffffe8, 27 }, { 0x7ffffe9, 27 }, { 0x7ffffea, 27 },
    { 0x7ffffeb, 27 }, { 0xffffffe, 28 }, { 0x7ffffec, 27 }, { 0x7ffffed, 27 },
    { 0x7ffffee, 27 }, { 0x7ffffef, 27 }, { 0x7fffff0, 27 }, { 0x3ffffee, 26 },
    { 0x3fffffff, 30 }
};

/* 解码树（懒构建）：内部节点 symbol=-1。
 * 第110轮（外部审计低危）：原实现"重复构建幂等、无正确性影响"的注释
 * 不成立 —— hpack_huff_tree_nodes++ 是读-改-写，两线程并发首次调用
 * 会交错分配节点、互相覆盖 child 指针，hpack_huff_built 也无发布序。
 * 改原子状态机（0=未建 1=构建中 2=已建成）：CAS 抢到者独占构建，
 * 其余线程自旋等待建成（构建为微秒级纯内存操作）。 */
struct hpack_huff_node { int child[2]; int symbol; };
static struct hpack_huff_node hpack_huff_tree[514]; /* 257 叶 + 内部节点 ≤ 256 */
static int hpack_huff_tree_nodes = 0;
static int hpack_huff_state = 0;   /* 0=未建 1=构建中 2=已建成 */

static void hpack_huffman_build(void) {
    int expect = 0;
    if (!__atomic_compare_exchange_n(&hpack_huff_state, &expect, 1, 0,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        /* 他线程构建中：等其完成 */
        while (__atomic_load_n(&hpack_huff_state, __ATOMIC_ACQUIRE) != 2) { /* 微秒级 */ }
        return;
    }

    hpack_huff_tree[0].child[0] = -1;
    hpack_huff_tree[0].child[1] = -1;
    hpack_huff_tree[0].symbol = -1;
    hpack_huff_tree_nodes = 1;

    for (int s = 0; s < 257; s++) {
        uint32_t code = hpack_huff_code[s].code;
        int bits = hpack_huff_code[s].bits;
        int node = 0;
        for (int b = bits - 1; b >= 0; b--) {
            int bit = (int)((code >> b) & 1u);
            if (b == 0) {
                int leaf = hpack_huff_tree_nodes++;
                hpack_huff_tree[leaf].child[0] = -1;
                hpack_huff_tree[leaf].child[1] = -1;
                hpack_huff_tree[leaf].symbol = s;
                hpack_huff_tree[node].child[bit] = leaf;
            } else {
                int next = hpack_huff_tree[node].child[bit];
                if (next < 0) {
                    next = hpack_huff_tree_nodes++;
                    hpack_huff_tree[next].child[0] = -1;
                    hpack_huff_tree[next].child[1] = -1;
                    hpack_huff_tree[next].symbol = -1;
                    hpack_huff_tree[node].child[bit] = next;
                }
                node = next;
            }
        }
    }
    __atomic_store_n(&hpack_huff_state, 2, __ATOMIC_RELEASE);
}

/* Huffman 编码（MSB-first 位流，末尾以 EOS 前缀位填充）。成功返回 0。 */
static int hpack_huffman_encode(const uint8_t* in, size_t in_len, uint8_t* out, size_t cap, size_t* out_len) {
    uint64_t acc = 0;
    int nbits = 0;
    size_t op = 0;

    for (size_t i = 0; i < in_len; i++) {
        uint32_t code = hpack_huff_code[in[i]].code;
        int bits = hpack_huff_code[in[i]].bits;
        acc = (acc << bits) | (uint64_t)code;
        nbits += bits;
        while (nbits >= 8) {
            nbits -= 8;
            if (op >= cap) return -1;
            out[op++] = (uint8_t)(acc >> nbits);
        }
        acc &= (nbits > 0) ? (((uint64_t)1 << nbits) - 1) : 0;
    }

    if (nbits > 0) {
        int pad = 8 - nbits;
        acc = (acc << pad) | (((uint64_t)1 << pad) - 1);
        if (op >= cap) return -1;
        out[op++] = (uint8_t)acc;
    }

    *out_len = op;
    return 0;
}

/* Huffman 解码（解码树逐位匹配）。末尾允许 <=7 位全 1 填充（EOS 前缀）；
 * 出现 EOS 码字或非法路径返回 -1。成功返回 0。 */
static int hpack_huffman_decode(const uint8_t* in, size_t in_len, uint8_t* out, size_t cap, size_t* out_len) {
    hpack_huffman_build();

    int node = 0;
    int depth = 0;       /* 自上个完整符号以来的位深 */
    int all_ones = 1;    /* 该位段是否全为 1（EOS 前缀填充校验） */
    size_t op = 0;

    for (size_t i = 0; i < in_len; i++) {
        for (int k = 7; k >= 0; k--) {
            int bit = (in[i] >> k) & 1;
            int next = hpack_huff_tree[node].child[bit];
            if (next < 0) return -1;
            node = next;
            depth++;
            if (!bit) all_ones = 0;

            if (hpack_huff_tree[node].symbol >= 0) {
                int sym = hpack_huff_tree[node].symbol;
                if (sym == 256) return -1;   /* EOS 不允许出现在码流中 */
                if (op >= cap) return -1;
                out[op++] = (uint8_t)sym;
                node = 0;
                depth = 0;
                all_ones = 1;
            }
        }
    }

    /* 残留位：要么恰好停在符号边界（node==0），要么是 <=7 位全 1 填充 */
    if (node != 0 && (depth > 7 || !all_ones)) return -1;

    *out_len = op;
    return 0;
}

/* ------------------------------------------------------------
 * HPACK 动态表（RFC 7541 §2.3.2 / §4）
 * ------------------------------------------------------------ */

/* 条目计费（RFC 7541 §4.1）：32 字节开销 + 名 + 值 */
static size_t hpack_entry_size(const char* name, const char* value) {
    return 32 + strlen(name) + strlen(value);
}

/* 淘汰最旧条目直至满足上限（表尾为最旧） */
static void hpack_table_evict(struct hpack_context* ctx) {
    while (ctx->dynamic_table_count > 0 && ctx->dynamic_table_size > ctx->max_dynamic_table_size) {
        struct hpack_dynamic_entry* last = &ctx->dynamic_table[ctx->dynamic_table_count - 1];
        ctx->dynamic_table_size -= (int)hpack_entry_size(last->name, last->value);
        ctx->dynamic_table_count--;
    }
}

/* 新条目插入表头（最近使用在前：HPACK 索引 62 → dynamic_table[0]）。
 * 单条目超上限：按 RFC 清空整表并丢弃该条目。分配失败安全降级（不插入）。 */
static int hpack_table_insert(struct hpack_context* ctx, const char* name, const char* value) {
    size_t esz = hpack_entry_size(name, value);

    if (esz > (size_t)ctx->max_dynamic_table_size) {
        ctx->dynamic_table_count = 0;
        ctx->dynamic_table_size = 0;
        return 0;
    }

    if (ctx->dynamic_table_count + 1 > ctx->dynamic_table_cap) {
        int newcap = ctx->dynamic_table_cap ? ctx->dynamic_table_cap * 2 : 16;
        int hard = ctx->max_dynamic_table_size / 32 + 1; /* 最小条目 32 字节，不可能超过 */
        if (newcap > hard) newcap = hard;
        if (newcap < ctx->dynamic_table_count + 1) newcap = ctx->dynamic_table_count + 1;
        struct hpack_dynamic_entry* p = realloc(ctx->dynamic_table, (size_t)newcap * sizeof(*p));
        if (!p) return -1;
        ctx->dynamic_table = p;
        ctx->dynamic_table_cap = newcap;
    }

    memmove(&ctx->dynamic_table[1], &ctx->dynamic_table[0],
            (size_t)ctx->dynamic_table_count * sizeof(ctx->dynamic_table[0]));
    snprintf(ctx->dynamic_table[0].name, MAX_HEADER_NAME, "%s", name);
    snprintf(ctx->dynamic_table[0].value, MAX_HEADER_VALUE, "%s", value);
    ctx->dynamic_table_count++;
    ctx->dynamic_table_size += (int)esz;
    hpack_table_evict(ctx);
    return 0;
}

/* 动态表索引查找（index >= 62；value 可为 NULL 表示只取名字） */
static int hpack_find_dynamic(struct hpack_context* ctx, uint64_t index, char* name, char* value) {
    size_t pos = (size_t)(index - 62);
    if (pos >= (size_t)ctx->dynamic_table_count) return -1;
    snprintf(name, MAX_HEADER_NAME, "%s", ctx->dynamic_table[pos].name);
    if (value) snprintf(value, MAX_HEADER_VALUE, "%s", ctx->dynamic_table[pos].value);
    return 0;
}

/* 动态表容量变更（对端 SETTINGS 的 HEADER_TABLE_SIZE）。收缩时立即淘汰。 */
static void hpack_set_max_size(struct hpack_context* ctx, uint32_t max_size) {
    if (!ctx) return;
    /* 第110轮：uint32→int 强转 clamp —— max_size > INT32_MAX 时原实现
     * 变负数（表容量负值后 evict 行为异常）。 */
    ctx->max_dynamic_table_size = (max_size > 0x7FFFFFFFu)
                                ? 0x7FFFFFFF : (int)max_size;
    hpack_table_evict(ctx);
}

/* 读取一个字符串字面量（RFC 7541 §5.2）：7 位前缀长度（最高位为 H 标志），
 * H=1 时内容为 Huffman 编码。输出按 cap 截断。成功返回 0。 */
static int hpack_read_string(const uint8_t* data, size_t len, char* out, size_t cap, size_t* consumed) {
    uint64_t n;
    size_t c;
    if (len == 0 || cap == 0) return -1;
    if (hpack_read_varint(data, len, 7, &n, &c) != 0) return -1;
    /* 原为 `c + n > len`：n 是攻击者可控的 uint64，构造 n≈2^64-1 时 c+n 回绕成
     * 小值通过校验，随后 hpack_huffman_decode/memcpy 按 n 越界读数 KB。
     * 改为先判 c 在界内、再用减法比较，避免加法回绕。 */
    if (c > len || n > (uint64_t)(len - c)) return -1;

    if (data[0] & 0x80) {
        /* Huffman 编码内容：先解到临时缓冲再截断拷贝 */
        uint8_t tmp[MAX_HEADER_VALUE];
        size_t dn = 0;
        if (hpack_huffman_decode(data + c, (size_t)n, tmp, sizeof(tmp) - 1, &dn) != 0) return -1;
        tmp[dn] = '\0';
        snprintf(out, cap, "%s", (char*)tmp);
    } else {
        size_t ncpy = (size_t)n < cap - 1 ? (size_t)n : cap - 1;
        memcpy(out, data + c, ncpy);
        out[ncpy] = '\0';
    }

    *consumed = c + (size_t)n;
    return 0;
}

int hpack_read_varint(const uint8_t* data, size_t len, uint8_t prefix_bits, uint64_t* value, size_t* consumed) {
    if (len == 0) return -1;

    uint8_t prefix_mask = (1 << prefix_bits) - 1;
    *value = data[0] & prefix_mask;

    if (*value < prefix_mask) {
        *consumed = 1;
        return 0;
    }

    *consumed = 1;
    uint8_t shift = 0;

    while (*consumed < len) {
        uint8_t byte = data[*consumed];
        /* RFC 7541 §5.1：多字节部分是累加 I += (B & 127) × 2^N，不是按位或 */
        *value += (uint64_t)(byte & 0x7F) << shift;
        shift += 7;
        (*consumed)++;

        if (!(byte & 0x80)) {
            return 0;
        }

        if (shift >= 64) {
            return -1;
        }
    }

    return -1;
}

int hpack_write_varint(uint8_t* data, size_t len, uint8_t prefix_bits, uint64_t value, uint8_t prefix) {
    if (len == 0) return 0;

    uint8_t prefix_mask = (1 << prefix_bits) - 1;

    if (value < prefix_mask) {
        data[0] = (prefix & ~prefix_mask) | (uint8_t)value;
        return 1;
    }

    size_t offset = 0;
    data[offset++] = (prefix & ~prefix_mask) | prefix_mask;

    value -= prefix_mask;

    while (value >= 0x80) {
        if (offset >= len) return 0;
        data[offset++] = (uint8_t)(value & 0x7F) | 0x80;
        value >>= 7;
    }

    if (offset >= len) return 0;
    data[offset++] = (uint8_t)value;

    return offset;
}

void hpack_init(struct hpack_context* ctx) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->max_dynamic_table_size = 4096;
}

void hpack_free(struct hpack_context* ctx) {
    if (!ctx) return;
    free(ctx->dynamic_table);
    ctx->dynamic_table = NULL;
    ctx->dynamic_table_size = 0;
    ctx->dynamic_table_count = 0;
    ctx->dynamic_table_cap = 0;
}

int hpack_find_static(const char* name, const char* value) {
    for (size_t i = 0; i < sizeof(hpack_static_table) / sizeof(hpack_static_table[0]); i++) {
        if (strcmp(hpack_static_table[i][0], name) == 0) {
            if (strcmp(hpack_static_table[i][1], value) == 0) {
                return i + 1;
            }
        }
    }
    for (size_t i = 0; i < sizeof(hpack_static_table) / sizeof(hpack_static_table[0]); i++) {
        if (strcmp(hpack_static_table[i][0], name) == 0) {
            return -(i + 1);
        }
    }
    return 0;
}

int hpack_decode_header(struct hpack_context* ctx, const uint8_t* data, size_t len, char* name, char* value, size_t* consumed) {
    if (len == 0) return -1;

    *consumed = 0;

    if ((data[0] & 0xE0) == 0x20) {
        /* HPACK 动态表容量更新（RFC 7541 §6.3）：001xxxxx，5 位前缀无符号整数。
         * 按新容量收缩动态表后继续解析同一头块中的下一个字段；若该块只包含
         * 容量更新，则返回空 name（name[0]=='\0'），调用方据此跳过而不产生头字段。 */
        uint64_t newsize = 0;
        size_t c = 0;

        if (hpack_read_varint(data, len, 5, &newsize, &c) != 0) return -1;
        hpack_set_max_size(ctx, (uint32_t)newsize);

        if (c < len) {
            size_t c2 = 0;
            if (hpack_decode_header(ctx, data + c, len - c, name, value, &c2) != 0) return -1;
            *consumed = c + c2;
            return 0;
        }

        if (name) name[0] = '\0';
        if (value) value[0] = '\0';
        *consumed = c;
        return 0;
    }

    if (data[0] & 0x80) {
        /* 索引型 header 字段（RFC 7541 §6.1）：静态表 1..61，动态表 62.. */
        uint64_t index;
        size_t c;
        if (hpack_read_varint(data, len, 7, &index, &c) != 0) return -1;
        *consumed = c;

        if (index == 0) return -1; /* 索引 0 非法 */
        if (index <= 61) {
            snprintf(name, MAX_HEADER_NAME, "%s", hpack_static_table[index - 1][0]);
            snprintf(value, MAX_HEADER_VALUE, "%s", hpack_static_table[index - 1][1]);
            return 0;
        }
        if (hpack_find_dynamic(ctx, index, name, value) != 0) return -1;
        return 0;
    }

    if ((data[0] & 0xC0) == 0x40 || (data[0] & 0xF0) == 0x00 || (data[0] & 0xF0) == 0x10) {
        /* 字面量三种形态（RFC 7541 §6.2）：
         *   0x40 增量索引（6 位前缀）/ 0x00 无索引（4 位前缀）/ 0x10 永不索引（4 位前缀）。
         * name_index==0 表示新名字（随后是 name 字符串本身）。 */
        int incremental = (data[0] & 0xC0) == 0x40;
        uint8_t prefix_bits = incremental ? 6 : 4;
        uint8_t mask = (uint8_t)((1u << prefix_bits) - 1);
        uint64_t name_index = 0;
        size_t c = 0;

        if (data[0] & mask) {
            if (hpack_read_varint(data, len, prefix_bits, &name_index, &c) != 0) return -1;
            *consumed = c;
        } else {
            *consumed = 1;
        }

        if (name_index == 0) {
            if (hpack_read_string(data + *consumed, len - *consumed, name, MAX_HEADER_NAME, &c) != 0) return -1;
            *consumed += c;
        } else if (name_index <= 61) {
            snprintf(name, MAX_HEADER_NAME, "%s", hpack_static_table[name_index - 1][0]);
        } else {
            if (hpack_find_dynamic(ctx, name_index, name, NULL) != 0) return -1;
        }

        if (hpack_read_string(data + *consumed, len - *consumed, value, MAX_HEADER_VALUE, &c) != 0) return -1;
        *consumed += c;

        if (incremental) hpack_table_insert(ctx, name, value);
        return 0;
    }

    return -1;
}

/* 写入一个字符串字面量（RFC 7541 §5.2）：Huffman 编码更短时置 H 位用之。
 * 返回写入字节数；缓冲不足或编码失败返回 0（空串的原始编码至少 1 字节，无歧义）。 */
static size_t hpack_literal_string(const uint8_t* src, size_t slen, uint8_t* dst, size_t cap) {
    uint8_t huff[MAX_HEADER_VALUE * 2];
    size_t hlen = 0;

    if (slen > 0 && hpack_huffman_encode(src, slen, huff, sizeof(huff), &hlen) == 0 && hlen < slen) {
        size_t w = hpack_write_varint(dst, cap, 7, hlen, 0x80);
        if (w == 0 || w + hlen > cap) return 0;
        memcpy(dst + w, huff, hlen);
        return w + hlen;
    }

    size_t w = hpack_write_varint(dst, cap, 7, slen, 0x00);
    if (w == 0 || w + slen > cap) return 0;
    memcpy(dst + w, src, slen);
    return w + slen;
}

int hpack_encode_header(struct hpack_context* ctx, uint8_t* data, size_t len, const char* name, const char* value) {
    size_t offset = 0;

    /* RFC 7540 §8.2：HPACK 头字段名必须全小写。H1 侧头名保留原始大小写
     * （如 Content-Type），编码前统一小写——同时保证静态表匹配命中与
     * 动态表编解码两端一致（编码端插入的必须是解码端看到的字面量），
     * 否则客户端按小写名入表、后续索引型帧全部错位。 */
    char name_lc[MAX_HEADER_NAME];
    size_t nl = strlen(name);
    if (nl == 0 || nl >= sizeof(name_lc)) return 0;  /* 超长名拒绝（H1 层已限 127） */
    for (size_t i = 0; i < nl; i++) {
        unsigned char c = (unsigned char)name[i];
        name_lc[i] = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
    }
    name_lc[nl] = '\0';
    name = name_lc;

    /* 1) 完全匹配（name+value）：先静态表，再动态表 → 索引型（0x80） */
    int idx = hpack_find_static(name, value);
    if (idx > 0) {
        return hpack_write_varint(data, len, 7, (uint64_t)idx, 0x80);
    }
    for (int i = 0; i < ctx->dynamic_table_count; i++) {
        if (strcmp(ctx->dynamic_table[i].name, name) == 0 &&
            strcmp(ctx->dynamic_table[i].value, value) == 0) {
            return hpack_write_varint(data, len, 7, (uint64_t)(62 + i), 0x80);
        }
    }

    /* 2) 名字匹配：静态表（负索引）或动态表（62+i） */
    uint64_t name_index = 0;
    if (idx < 0) {
        name_index = (uint64_t)(-idx);
    } else {
        for (int i = 0; i < ctx->dynamic_table_count; i++) {
            if (strcmp(ctx->dynamic_table[i].name, name) == 0) {
                name_index = (uint64_t)(62 + i);
                break;
            }
        }
    }

    /* 3) 字面量：容量允许则增量索引（0x40，同步动态表），
     *    否则无索引（0x00）。编码端插入必须与解码端严格同步，故只在
     *    确定写 0x40 时才插入。 */
    size_t esz = hpack_entry_size(name, value);
    int use_indexing = (ctx->max_dynamic_table_size > 0) &&
                       (esz <= (size_t)ctx->max_dynamic_table_size);

    uint8_t prefix_bits = use_indexing ? 6 : 4;
    uint8_t prefix_flag = use_indexing ? 0x40 : 0x00;
    uint64_t limit = ((uint64_t)1 << prefix_bits);

    if (name_index > 0 && name_index < limit) {
        offset += hpack_write_varint(data + offset, len - offset, prefix_bits, name_index, prefix_flag);
    } else {
        /* 无名字索引，或索引超出前缀容量：退化为新名字全字面量 */
        if (offset >= len) return 0;
        data[offset++] = prefix_flag;
        name_index = 0;
    }

    if (name_index == 0) {
        size_t w = hpack_literal_string((const uint8_t*)name, strlen(name), data + offset, len - offset);
        if (w == 0) return 0;
        offset += w;
    }

    {
        size_t w = hpack_literal_string((const uint8_t*)value, strlen(value), data + offset, len - offset);
        if (w == 0) return 0;
        offset += w;
    }

    if (use_indexing) hpack_table_insert(ctx, name, value);

    return (int)offset;
}

/* ============================================================
 * HTTP/2 帧头与发送（通过 io 表写帧）
 * ============================================================ */

void h2_frame_header_write(uint8_t* data, const struct nl_h2_frame_header* header) {
    data[0] = (uint8_t)((header->length >> 16) & 0xFF);
    data[1] = (uint8_t)((header->length >> 8) & 0xFF);
    data[2] = (uint8_t)(header->length & 0xFF);
    data[3] = header->type;
    data[4] = header->flags;
    data[5] = (uint8_t)((header->stream_id >> 24) & 0x7F);
    data[6] = (uint8_t)((header->stream_id >> 16) & 0xFF);
    data[7] = (uint8_t)((header->stream_id >> 8) & 0xFF);
    data[8] = (uint8_t)(header->stream_id & 0xFF);
}

void h2_frame_header_read(const uint8_t* data, struct nl_h2_frame_header* header) {
    header->length = ((uint32_t)data[0] << 16) | ((uint32_t)data[1] << 8) | (uint32_t)data[2];
    header->type = data[3];
    header->flags = data[4];
    header->stream_id = ((uint32_t)(data[5] & 0x7F) << 24) | ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 8) | (uint32_t)data[8];
}

int h2_send_settings_ack(struct nl_http_io* io, nl_http_handle_t fd, struct nl_http2_connection* conn) {
    (void)conn;
    uint8_t frame[9];
    struct nl_h2_frame_header header = {0};
    header.type = NL_H2_FRAME_SETTINGS;
    header.flags = 0x01;
    header.stream_id = 0;
    h2_frame_header_write(frame, &header);
    return io->write_h2_frame(io, fd, frame, 9);
}

int h2_send_settings(struct nl_http_io* io, nl_http_handle_t fd, struct nl_http2_connection* conn) {
    uint8_t payload[7 * 6];
    size_t offset = 0;

    payload[offset++] = 0x00;
    payload[offset++] = NL_H2_SETTINGS_HEADER_TABLE_SIZE;
    payload[offset++] = (conn->local_settings.header_table_size >> 24) & 0xFF;
    payload[offset++] = (conn->local_settings.header_table_size >> 16) & 0xFF;
    payload[offset++] = (conn->local_settings.header_table_size >> 8) & 0xFF;
    payload[offset++] = conn->local_settings.header_table_size & 0xFF;

    payload[offset++] = 0x00;
    payload[offset++] = NL_H2_SETTINGS_ENABLE_PUSH;
    payload[offset++] = 0x00;
    payload[offset++] = 0x00;
    payload[offset++] = 0x00;
    payload[offset++] = conn->local_settings.enable_push & 0xFF;

    payload[offset++] = 0x00;
    payload[offset++] = NL_H2_SETTINGS_MAX_CONCURRENT_STREAMS;
    payload[offset++] = (conn->local_settings.max_concurrent_streams >> 24) & 0xFF;
    payload[offset++] = (conn->local_settings.max_concurrent_streams >> 16) & 0xFF;
    payload[offset++] = (conn->local_settings.max_concurrent_streams >> 8) & 0xFF;
    payload[offset++] = conn->local_settings.max_concurrent_streams & 0xFF;

    payload[offset++] = 0x00;
    payload[offset++] = NL_H2_SETTINGS_INITIAL_WINDOW_SIZE;
    payload[offset++] = (conn->local_settings.initial_window_size >> 24) & 0xFF;
    payload[offset++] = (conn->local_settings.initial_window_size >> 16) & 0xFF;
    payload[offset++] = (conn->local_settings.initial_window_size >> 8) & 0xFF;
    payload[offset++] = conn->local_settings.initial_window_size & 0xFF;

    payload[offset++] = 0x00;
    payload[offset++] = NL_H2_SETTINGS_MAX_FRAME_SIZE;
    payload[offset++] = (conn->local_settings.max_frame_size >> 24) & 0xFF;
    payload[offset++] = (conn->local_settings.max_frame_size >> 16) & 0xFF;
    payload[offset++] = (conn->local_settings.max_frame_size >> 8) & 0xFF;
    payload[offset++] = conn->local_settings.max_frame_size & 0xFF;

    payload[offset++] = 0x00;
    payload[offset++] = NL_H2_SETTINGS_MAX_HEADER_LIST_SIZE;
    payload[offset++] = (conn->local_settings.max_header_list_size >> 24) & 0xFF;
    payload[offset++] = (conn->local_settings.max_header_list_size >> 16) & 0xFF;
    payload[offset++] = (conn->local_settings.max_header_list_size >> 8) & 0xFF;
    payload[offset++] = conn->local_settings.max_header_list_size & 0xFF;

    /* RFC 8441：仅本端启用 H2 WebSocket 时宣告 ENABLE_CONNECT_PROTOCOL=1 */
    if (conn->local_settings.enable_connect_protocol) {
        payload[offset++] = 0x00;
        payload[offset++] = NL_H2_SETTINGS_ENABLE_CONNECT_PROTOCOL;
        payload[offset++] = 0x00;
        payload[offset++] = 0x00;
        payload[offset++] = 0x00;
        payload[offset++] = 0x01;
    }

    uint8_t frame[9 + sizeof(payload)];
    struct nl_h2_frame_header header = {0};
    header.length = (uint32_t)offset;
    header.type = NL_H2_FRAME_SETTINGS;
    header.flags = 0;
    header.stream_id = 0;
    h2_frame_header_write(frame, &header);
    memcpy(frame + 9, payload, offset);

    return io->write_h2_frame(io, fd, frame, 9 + offset);
}

int h2_send_window_update(struct nl_http_io* io, nl_http_handle_t fd, struct nl_http2_connection* conn, uint32_t stream_id, uint32_t increment) {
    (void)conn;
    uint8_t frame[13];
    struct nl_h2_frame_header header = {0};
    header.length = 4;
    header.type = NL_H2_FRAME_WINDOW_UPDATE;
    header.flags = 0;
    header.stream_id = stream_id;
    h2_frame_header_write(frame, &header);
    frame[9] = (uint8_t)((increment >> 24) & 0x7F);
    frame[10] = (uint8_t)((increment >> 16) & 0xFF);
    frame[11] = (uint8_t)((increment >> 8) & 0xFF);
    frame[12] = (uint8_t)(increment & 0xFF);
    return io->write_h2_frame(io, fd, frame, 13);
}

int h2_send_rst_stream(struct nl_http_io* io, nl_http_handle_t fd, struct nl_http2_connection* conn, uint32_t stream_id, uint32_t error_code) {
    (void)conn;
    uint8_t frame[13];
    struct nl_h2_frame_header header = {0};
    header.length = 4;
    header.type = NL_H2_FRAME_RST_STREAM;
    header.flags = 0;
    header.stream_id = stream_id;
    h2_frame_header_write(frame, &header);
    frame[9] = (uint8_t)((error_code >> 24) & 0xFF);
    frame[10] = (uint8_t)((error_code >> 16) & 0xFF);
    frame[11] = (uint8_t)((error_code >> 8) & 0xFF);
    frame[12] = (uint8_t)(error_code & 0xFF);
    return io->write_h2_frame(io, fd, frame, 13);
}

int h2_send_goaway(struct nl_http_io* io, nl_http_handle_t fd, struct nl_http2_connection* conn, uint32_t last_stream_id, uint32_t error_code) {
    (void)conn;
    uint8_t frame[17];
    struct nl_h2_frame_header header = {0};
    header.length = 8;
    header.type = NL_H2_FRAME_GOAWAY;
    header.flags = 0;
    header.stream_id = 0;  /* GOAWAY 作用于连接，流 ID 恒为 0 */
    h2_frame_header_write(frame, &header);
    frame[9] = (uint8_t)((last_stream_id >> 24) & 0x7F);
    frame[10] = (uint8_t)((last_stream_id >> 16) & 0xFF);
    frame[11] = (uint8_t)((last_stream_id >> 8) & 0xFF);
    frame[12] = (uint8_t)(last_stream_id & 0xFF);
    frame[13] = (uint8_t)((error_code >> 24) & 0xFF);
    frame[14] = (uint8_t)((error_code >> 16) & 0xFF);
    frame[15] = (uint8_t)((error_code >> 8) & 0xFF);
    frame[16] = (uint8_t)(error_code & 0xFF);
    return io->write_h2_frame(io, fd, frame, 17);
}

/* H2 WebSocket 会话清理：结束 WS 会话（on_close 幂等回调）并释放上下文 */
static void h2_ws_stream_cleanup(struct nl_http2_stream* stream) {
    if (!stream) return;
    if (stream->ws) {
        nl_ws_session_finish((nl_ws_session_t*)stream->ws);
        free(stream->ws);
        stream->ws = NULL;
    }
    if (stream->ws_ctx) {
        free(stream->ws_ctx);
        stream->ws_ctx = NULL;
    }
    free(stream->ws_out);
    stream->ws_out = NULL;
    stream->ws_out_len = stream->ws_out_off = stream->ws_out_cap = 0;
}

/* 摘链并释放流：END_STREAM 双向完成或收到 RST 后立即调用，防止
 * 长连接累计请求把流结构（含内嵌请求头数组 ≈9KB）堆到 OOM。
 * 迟到帧防护：DATA/WINDOW_UPDATE/RST 改为"只查不建"，已释放流的
 * 迟到帧直接忽略（RFC 7540 §5.1 允许对 CLOSED 流的帧静默丢弃）。 */
static void h2_release_stream(struct nl_http2_connection* conn, struct nl_http2_stream* stream) {
    if (!conn || !stream) return;
    struct nl_http2_stream** pp = &conn->streams;
    while (*pp && *pp != stream) pp = &(*pp)->next;
    if (*pp == stream) *pp = stream->next;
    h2_ws_stream_cleanup(stream);
    if (stream->request.body) free(stream->request.body);
    if (stream->response.body) free(stream->response.body);
    nl_http_headers_free(stream->request.headers, stream->request.header_count);
    nl_http_headers_free(stream->response.headers, stream->response.header_count);
    free(stream);
}

/* 第110轮（外部审计中危）：把一个头字段编码追加到动态头块缓冲。
 * hpack 编码器放不下时返回 0（不产生部分写），故容量不足翻倍重试；
 * 字段本身被拒（名超长/为空）任何容量都返回 0，与编码器拒绝条件
 * 预检后直接跳过。容量上限 256KB 与接收侧 pending 头块上限对齐
 * （超限时跳过该字段，已有头块照常发送）。返回 0 有进展或跳过，
 * -1 仅 malloc 失败。 */
static int h2_enc_append(struct hpack_context* ctx, uint8_t** blk,
                         size_t* cap, size_t* len,
                         const char* name, const char* value) {
    size_t nl = strlen(name);
    if (nl == 0 || nl >= MAX_HEADER_NAME) return 0;   /* 与编码器拒绝条件一致 */
    for (;;) {
        size_t room = *cap - *len;
        int w = hpack_encode_header(ctx, *blk + *len, room, name, value);
        if (w > 0) {
            if ((size_t)w > room) return -1;          /* 防御：编码器自报越界 */
            *len += (size_t)w;
            return 0;
        }
        if (*cap >= (size_t)256 * 1024) return 0;     /* 与接收侧上限对齐，跳过字段 */
        size_t ncap = *cap * 2;
        uint8_t* nb = (uint8_t*)realloc(*blk, ncap);
        if (!nb) return -1;
        *blk = nb;
        *cap = ncap;
    }
}

int h2_send_headers(struct nl_http_io* io, nl_http_handle_t fd, struct nl_http2_connection* conn, struct nl_http2_stream* stream, nl_http_response_t* resp) {
    /* 攒批发帧：HEADERS 与后续 DATA 帧先写入同一批缓冲，攒满或结束时
     * 一次写出——把"每请求多次小写"合并成一次 TLS 写，降低记录头/
     * 系统调用开销（QPS 优化）。底层 write_h2_frame 已保证循环发完
     * （mbedTLS 单次约 16KB 上限）。 */
    const size_t cap = 3 * (9 + H2_MAX_FRAME_SIZE);
    uint8_t* buf = (uint8_t*)malloc(cap);
    if (!buf) return -1;
    size_t len = 0;
    int rc = -1;
    FILE* fp = NULL;
    /* 第110轮：头块独立动态缓冲（done 统一释放） */
    uint8_t* hblk = (uint8_t*)malloc(4096);
    size_t hcap = 4096, hlen = 0;
    if (!hblk) return -1;

    /* 文件响应（nlh_resp_file）：先打开文件决定是否有正文；
     * 打不开则降级为无正文响应（HEADERS 直接 END_STREAM，避免挂住）。 */
    if (resp->file_path && resp->file_size > 0) {
        fp = fopen(resp->file_path, "rb");
    }

    int has_body = (resp->body && resp->body_size > 0) || (fp != NULL);

    /* 头块编码进独立动态缓冲（:status + 全部响应头），随后按 16384
     * 拆帧发送。原实现直接编码进帧缓冲、容量传 H2_MAX_FRAME_SIZE -
     * offset：offset 达到 16384 后 size_t 下溢成巨大值传给 hpack
     * （内部 len-offset 同步越界）→ 堆越界写；事后的截断检查在写入
     * 之后，救不了，且截断成残缺 HPACK 会让对端解压失步。 */
    char status[8];
    snprintf(status, sizeof(status), "%d", resp->status);
    h2_enc_append(&conn->hpack_enc, &hblk, &hcap, &hlen, ":status", status);

    for (int i = 0; i < resp->header_count; i++) {
        /* RFC 7540 §8.1.2：h2 字段名必须全小写。公共 API 按 HTTP/1 习惯
         * 允许 "Content-Type" 等混合大小写，编码前在此转换（截断保护）。 */
        char lname[128];
        size_t n = 0;
        for (; resp->headers[i].name[n] != '\0' && n + 1 < sizeof(lname); n++) {
            char c = resp->headers[i].name[n];
            lname[n] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
        }
        lname[n] = '\0';
        h2_enc_append(&conn->hpack_enc, &hblk, &hcap, &hlen,
                      lname, resp->headers[i].value);
    }

    /* 头块分帧写入攒批缓冲：首帧 HEADERS（无正文时带 END_STREAM），
     * 后续 CONTINUATION，最后一帧带 END_HEADERS（RFC 7540 §6.10）。 */
    struct nl_h2_frame_header frame_header = {0};
    {
        size_t sent = 0;
        int first = 1;
        for (;;) {
            size_t chunk = hlen - sent;
            if (chunk > H2_MAX_FRAME_SIZE) chunk = H2_MAX_FRAME_SIZE;
            int last = (sent + chunk >= hlen);
            if (len + 9 + chunk > cap) {   /* 攒批放不下：先整批写出 */
                if (io->write_h2_frame(io, fd, buf, len) < 0) goto done;
                len = 0;
            }
            frame_header.length = (uint32_t)chunk;
            frame_header.type = first ? NL_H2_FRAME_HEADERS : NL_H2_FRAME_CONTINUATION;
            frame_header.flags = 0;
            if (first && !has_body) frame_header.flags |= 0x01;   /* END_STREAM 随 HEADERS */
            if (last) frame_header.flags |= 0x04;                 /* END_HEADERS */
            frame_header.stream_id = stream->id;
            h2_frame_header_write(buf + len, &frame_header);
            memcpy(buf + len + 9, hblk + sent, chunk);
            len += 9 + chunk;
            sent += chunk;
            first = 0;
            if (last) break;
        }
    }

    int release = 0;
    if (!has_body) {
        stream->state = NL_H2_ST_CLOSED;
        release = 1;
    } else {
        if (stream->state == NL_H2_ST_IDLE || stream->state == NL_H2_ST_OPEN) {
            stream->state = NL_H2_ST_HALF_CLOSED_LOCAL;
        }

        /* DATA 分块上限遵从远端 SETTINGS_MAX_FRAME_SIZE（RFC 7540 §6.5.2） */
        size_t max_chunk = H2_MAX_FRAME_SIZE;
        if (conn->remote_settings.max_frame_size > 0 &&
            conn->remote_settings.max_frame_size < max_chunk) {
            max_chunk = conn->remote_settings.max_frame_size;
        }

        size_t remaining = fp ? resp->file_size : resp->body_size;
        const char* body_ptr = resp->body;
        int eof = 0;   /* 文件读尽 / 读失败 */

        while (remaining > 0 && !eof) {
            size_t chunk_size = remaining < max_chunk ? remaining : max_chunk;

            /* 本帧放不下当前批：先整批写出再续批 */
            if (len + 9 + chunk_size > cap) {
                if (io->write_h2_frame(io, fd, buf, len) < 0) goto done;
                len = 0;
            }

            uint8_t flags = (remaining == chunk_size) ? 0x01 : 0x00;

            if (fp) {
                size_t got = fread(buf + len + 9, 1, chunk_size, fp);
                if (got < chunk_size) {
                    /* 文件提前读尽/读失败：以实际字节（可为 0）收尾，
                     * 不发未初始化内容 */
                    chunk_size = got;
                    eof = 1;
                }
                if (eof) flags = 0x01;
            } else {
                memcpy(buf + len + 9, body_ptr, chunk_size);
            }

            frame_header.length = (uint32_t)chunk_size;
            frame_header.type = NL_H2_FRAME_DATA;
            frame_header.flags = flags;
            frame_header.stream_id = stream->id;
            h2_frame_header_write(buf + len, &frame_header);
            len += 9 + chunk_size;

            if (!fp) {
                body_ptr += chunk_size;
            }
            remaining -= chunk_size;

            if (flags & 0x01) {
                /* 已发 END_STREAM：双向都结束才立即释放 */
                if (stream->state == NL_H2_ST_HALF_CLOSED_REMOTE) {
                    stream->state = NL_H2_ST_CLOSED;
                    release = 1;
                } else {
                    stream->state = NL_H2_ST_HALF_CLOSED_LOCAL;
                }
                break;
            }
        }

        /* 注：无论内存体还是文件体，最后一帧都必然带 END_STREAM 并
         * break（remaining==chunk_size 或 eof 两条路径都置 0x01）。 */
    }

    /* 整批收尾写出 */
    if (len > 0 && io->write_h2_frame(io, fd, buf, len) < 0) goto done;
    rc = 0;

done:
    if (fp) fclose(fp);
    free(hblk);
    free(buf);
    /* 流释放放在最后：调用方（h2_process_frame）此后不再触碰 stream */
    if (rc == 0 && release) h2_release_stream(conn, stream);
    return rc;
}

struct nl_http2_stream* h2_find_or_create_stream(struct nl_http2_connection* conn, uint32_t stream_id) {
    struct nl_http2_stream* stream = conn->streams;
    while (stream) {
        if (stream->id == stream_id) return stream;
        stream = stream->next;
    }

    stream = calloc(1, sizeof(*stream));
    if (!stream) return NULL;
    stream->id = stream_id;
    stream->state = 0;
    stream->window_size = H2_DEFAULT_WINDOW_SIZE;
    stream->next = conn->streams;
    conn->streams = stream;

    return stream;
}

int h2_apply_header_block(struct nl_http2_connection* conn, struct nl_http2_stream* stream, const uint8_t* block, size_t len) {
    if (!stream) return -1;

    size_t offset = 0;
    while (offset < len) {
        char name[MAX_HEADER_NAME];
        char value[MAX_HEADER_VALUE];
        size_t consumed = 0;

        if (hpack_decode_header(&conn->hpack, block + offset, len - offset, name, value, &consumed) == 0) {
            if (consumed == 0) break;
            if (strcmp(name, ":method") == 0) {
                stream->request.method = nl_http_parse_method(value);
            } else if (strcmp(name, ":path") == 0) {
                snprintf(stream->request.path, NL_HTTP_MAX_PATH, "%s", value);
            } else if (strcmp(name, ":protocol") == 0) {
                snprintf(stream->protocol, sizeof(stream->protocol), "%s", value);
            } else if (name[0] != '\0' && name[0] != ':') {
                if (stream->request.header_count < MAX_HEADERS) {
                    snprintf(stream->request.headers[stream->request.header_count].name, MAX_HEADER_NAME, "%s", name);
                    /* 头值按需动态分配（第200轮，与 H1 解析一致） */
                    {
                        size_t vlen = strlen(value);
                        char* vbuf = (char*)malloc(vlen + 1);
                        if (vbuf) {
                            memcpy(vbuf, value, vlen + 1);
                            stream->request.headers[stream->request.header_count].value = vbuf;
                            stream->request.header_count++;
                        }
                    }
                }
            }
        } else {
            /* 第110轮（外部审计低危）：解压失败原为静默 break 后
             * return 0（成功）——坏头块被吞掉，流带着半截请求继续。
             * 返回 -1 让调用方按连接错误处理（COMPRESSION_ERROR 语义）。 */
            return -1;
        }
        offset += consumed;
    }
    return 0;
}

/* 请求是否有正文预期——决定 HEADERS 阶段该不该挂起派发。
 *
 * HTTP/2 的正文由 DATA 帧直到 END_STREAM 界定，但"END_STREAM 未随 HEADERS
 * 到达"并不等于"一定有正文"：无正文的请求（GET/HEAD 等）同样可能把
 * END_STREAM 放在后续帧。第4b轮曾把这种情况一律挂起，结果无正文的 GET
 * 响应被推迟，流停在 OPEN 而非 HALF_CLOSED_LOCAL，后续 DATA/RST 到达时
 * 流无法释放（test_http_frames 三项失败的共同根因）。
 *
 * 判据：
 *  - 声明了 content-length → 以它为准（>0 才算有正文）；
 *  - 未声明 → 只有 POST/PUT/PATCH 才可能有正文（由 DATA 界定）。
 * 挂起路径本身要保留：否则 POST body 恒为 0（第4b轮修的真问题）。 */
static int h2_request_expects_body(const struct nl_http2_stream* stream) {
    for (int i = 0; i < stream->request.header_count; i++) {
        /* HTTP/2 要求头名小写（RFC 9113 §8.2.1），直接 strcmp */
        if (strcmp(stream->request.headers[i].name, "content-length") == 0) {
            const char* v = stream->request.headers[i].value;
            if (!v) return 0;
            return strtol(v, NULL, 10) > 0;
        }
    }
    /* 未声明 content-length：正文长度由 DATA 直到 END_STREAM 界定 */
    switch (stream->request.method) {
        case NL_HTTP_POST:
        case NL_HTTP_PUT:
        case NL_HTTP_PATCH:
            return 1;
        default:
            return 0;
    }
}

/* 派发请求给 handler 并回响应头。头块解析完成但请求体（DATA）未收满时，
 * 调用方置 stream->handler_pending 并返回，待 END_STREAM 再调本函数——
 * 否则 POST body 恒为 0（第4b轮）。 */
static void h2_dispatch_request(struct nl_http_io* io, nl_http_handle_t fd,
                                struct nl_http2_connection* conn,
                                struct nl_http2_stream* stream,
                                nl_http_handler handler, void* user_data) {
    if (!handler || !stream) return;
    stream->handler_pending = 0;
    /* resp 约 9KB（头值已动态分配），保留堆分配（v3.1.0） */
    nl_http_response_t* resp = (nl_http_response_t*)calloc(1, sizeof(*resp));
    if (!resp) return;
    resp->status = 200;
    handler(&stream->request, resp, user_data);
    h2_send_headers(io, fd, conn, stream, resp);
    if (resp->body) free(resp->body);
    if (resp->file_path) free(resp->file_path);
    nl_http_headers_free(resp->headers, resp->header_count);
    free(resp);
}

/* ============================================================
 * H2 WebSocket（RFC 8441 Extended CONNECT）
 *
 * 服务端在 SETTINGS 宣告 ENABLE_CONNECT_PROTOCOL=1；客户端发
 * HEADERS：:method=CONNECT、:protocol=websocket、:path、:scheme、:authority。
 * 服务端回 HEADERS :status=200（不置 END_STREAM），该流随后成为双向
 * DATA 隧道：DATA 载荷内是 RFC 6455 帧（客户端→服务端仍须掩码），
 * WS 会话状态由 core nl_ws_session_* 维护，发送包装成该流 DATA 帧。
 * ============================================================ */
typedef struct h2_ws_ctx {
    struct nl_http2_connection* conn;
    struct nl_http_io* io;
    nl_http_handle_t fd;
    uint32_t stream_id;
    struct nl_http2_stream* stream;
} h2_ws_ctx_t;

/* 逐流发送队列刷新：按本流与连接发送窗口把待发 WS 帧字节切成 DATA 帧发出。
 * 窗口不足时保留队列并标记 ws_window_blocked，待 WINDOW_UPDATE 续发。
 * 队列仅由连接线程访问（无锁，单所有者）。 */
static int h2_ws_flush_stream(struct nl_http2_connection* conn,
                              struct nl_http_io* io, nl_http_handle_t fd,
                              struct nl_http2_stream* stream) {
    if (!conn || !io || !io->write_h2_frame || !stream) return -1;
    if (stream->ws_out_off >= stream->ws_out_len) {
        stream->ws_out_off = stream->ws_out_len = 0;
        stream->ws_window_blocked = 0;
        return 0;
    }
    size_t max_chunk = H2_MAX_FRAME_SIZE;
    if (conn->remote_settings.max_frame_size > 0 &&
        conn->remote_settings.max_frame_size < max_chunk)
        max_chunk = conn->remote_settings.max_frame_size;

    while (stream->ws_out_off < stream->ws_out_len) {
        int credit = stream->window_size;
        if (conn->connection_window_size < credit)
            credit = conn->connection_window_size;
        if (credit <= 0) {
            stream->ws_window_blocked = 1;   /* 等 WINDOW_UPDATE 续发 */
            return 0;
        }
        size_t avail = stream->ws_out_len - stream->ws_out_off;
        size_t chunk = avail;
        if (chunk > (size_t)credit) chunk = (size_t)credit;
        if (chunk > max_chunk) chunk = max_chunk;

        uint8_t* buf = (uint8_t*)malloc(9 + chunk);
        if (!buf) return -1;
        struct nl_h2_frame_header h;
        memset(&h, 0, sizeof(h));
        h.length = (uint32_t)chunk;
        h.type = NL_H2_FRAME_DATA;
        h.flags = 0;                 /* 隧道保持打开，不置 END_STREAM */
        h.stream_id = stream->id;
        h2_frame_header_write(buf, &h);
        memcpy(buf + 9, stream->ws_out + stream->ws_out_off, chunk);
        int w = io->write_h2_frame(io, fd, buf, 9 + chunk);
        free(buf);
        if (w < 0) return -1;
        stream->window_size -= (int)chunk;
        if (conn->connection_window_size >= (int)chunk)
            conn->connection_window_size -= (int)chunk;
        else
            conn->connection_window_size = 0;
        stream->ws_out_off += chunk;
    }
    stream->ws_out_off = stream->ws_out_len = 0;
    stream->ws_window_blocked = 0;
    return 0;
}

/* WS 帧发送回调：按流排队（窗口不足异步续发），不阻塞连接线程 */
static int h2_ws_send_frame(void* ctx, const void* frame, size_t len) {
    h2_ws_ctx_t* c = (h2_ws_ctx_t*)ctx;
    if (!c || !c->io || !c->stream) return -1;
    if (len == 0) return 0;
    struct nl_http2_stream* stream = c->stream;

    /* 回收已发前缀（FIFO 保持 WS 帧字节顺序） */
    if (stream->ws_out_off > 0 && stream->ws_out_off < stream->ws_out_len) {
        memmove(stream->ws_out, stream->ws_out + stream->ws_out_off,
                stream->ws_out_len - stream->ws_out_off);
        stream->ws_out_len -= stream->ws_out_off;
        stream->ws_out_off = 0;
    } else if (stream->ws_out_off == stream->ws_out_len) {
        stream->ws_out_len = stream->ws_out_off = 0;
    }
    if (stream->ws_out_len + len > stream->ws_out_cap) {
        size_t ncap = stream->ws_out_cap ? stream->ws_out_cap : 4096;
        while (ncap < stream->ws_out_len + len) {
            if (ncap > (size_t)4 * 1024 * 1024) return -1;  /* 单流背压上限 4MB */
            ncap *= 2;
        }
        uint8_t* nb = (uint8_t*)realloc(stream->ws_out, ncap);
        if (!nb) return -1;
        stream->ws_out = nb;
        stream->ws_out_cap = ncap;
    }
    memcpy(stream->ws_out + stream->ws_out_len, frame, len);
    stream->ws_out_len += len;
    return h2_ws_flush_stream(c->conn, c->io, c->fd, stream);
}

/* 发 200 HEADERS 接受 Extended CONNECT（无 END_STREAM，流保持双向） */
static int h2_ws_send_accept(struct nl_http2_connection* conn,
                             struct nl_http_io* io, nl_http_handle_t fd,
                             struct nl_http2_stream* stream) {
    uint8_t* hblk = (uint8_t*)malloc(128);
    size_t hcap = 128, hlen = 0;
    if (!hblk) return -1;
    if (h2_enc_append(&conn->hpack_enc, &hblk, &hcap, &hlen,
                      ":status", "200") != 0) {
        free(hblk);
        return -1;
    }
    uint8_t* frame = (uint8_t*)malloc(9 + hlen);
    if (!frame) { free(hblk); return -1; }
    struct nl_h2_frame_header h;
    memset(&h, 0, sizeof(h));
    h.length = (uint32_t)hlen;
    h.type = NL_H2_FRAME_HEADERS;
    h.flags = 0x04;   /* END_HEADERS；不置 END_STREAM */
    h.stream_id = stream->id;
    h2_frame_header_write(frame, &h);
    memcpy(frame + 9, hblk, hlen);
    int w = io->write_h2_frame(io, fd, frame, 9 + hlen);
    free(frame);
    free(hblk);
    return w < 0 ? -1 : 0;
}

/* 若当前 HEADERS 是合法 Extended CONNECT(websocket) 则建立 WS 隧道并返回 1 */
static int h2_ws_try_extended_connect(struct nl_http_io* io, nl_http_handle_t fd,
                                      struct nl_http2_connection* conn,
                                      struct nl_http2_stream* stream) {
    if (!conn || !stream) return 0;
    if (!conn->ws_on_message || !conn->local_settings.enable_connect_protocol)
        return 0;
    if (stream->request.method != NL_HTTP_CONNECT) return 0;
    if (strcmp(stream->protocol, "websocket") != 0) return 0;
    if (stream->state == NL_H2_ST_HALF_CLOSED_REMOTE) return 0; /* 无 DATA 可用 */

    h2_ws_ctx_t* wc = (h2_ws_ctx_t*)calloc(1, sizeof(*wc));
    nl_ws_session_t* ws = (nl_ws_session_t*)calloc(1, sizeof(*ws));
    if (!wc || !ws) { free(wc); free(ws); return 0; }
    wc->conn = conn;
    wc->io = io;
    wc->fd = fd;
    wc->stream_id = stream->id;
    wc->stream = stream;
    if (nl_ws_session_init(ws, h2_ws_send_frame, wc,
                           (nl_ws_session_on_message)conn->ws_on_message,
                           (nl_ws_session_on_close)conn->ws_on_close,
                           conn->ws_user_data) != 0) {
        free(wc); free(ws); return 0;
    }
    if (h2_ws_send_accept(conn, io, fd, stream) != 0) {
        nl_ws_session_finish(ws);
        free(ws); free(wc);
        return 0;
    }
    stream->ws = ws;
    stream->ws_ctx = wc;
    stream->handler_pending = 0;
    if (stream->state == NL_H2_ST_IDLE)
        stream->state = NL_H2_ST_OPEN;
    return 1;
}

int h2_process_frame(struct nl_http_io* io, nl_http_handle_t fd, struct nl_http2_connection* conn, const uint8_t* data, size_t len, nl_http_handler handler, void* user_data) {
    if (len < 9) return -1;

    struct nl_h2_frame_header header;
    h2_frame_header_read(data, &header);

    if (header.length > len - 9) return -1;

    const uint8_t* payload = data + 9;

    switch (header.type) {
        case NL_H2_FRAME_SETTINGS:
            if (header.flags & 0x01) {
                conn->settings_ack_received = 1;
            } else {
                for (size_t i = 0; i + 6 <= header.length; i += 6) {
                    uint16_t id = ((uint16_t)payload[i] << 8) | payload[i + 1];
                    uint32_t value = ((uint32_t)payload[i + 2] << 24) | ((uint32_t)payload[i + 3] << 16) |
                                     ((uint32_t)payload[i + 4] << 8) | payload[i + 5];

                    switch (id) {
                        case NL_H2_SETTINGS_HEADER_TABLE_SIZE:
                            conn->remote_settings.header_table_size = value;
                            break;
                        case NL_H2_SETTINGS_ENABLE_PUSH:
                            conn->remote_settings.enable_push = value;
                            break;
                        case NL_H2_SETTINGS_MAX_CONCURRENT_STREAMS:
                            conn->remote_settings.max_concurrent_streams = value;
                            break;
                        case NL_H2_SETTINGS_INITIAL_WINDOW_SIZE:
                            conn->remote_settings.initial_window_size = value;
                            break;
                        case NL_H2_SETTINGS_MAX_FRAME_SIZE:
                            conn->remote_settings.max_frame_size = value;
                            break;
                        case NL_H2_SETTINGS_MAX_HEADER_LIST_SIZE:
                            conn->remote_settings.max_header_list_size = value;
                            break;
                        case NL_H2_SETTINGS_ENABLE_CONNECT_PROTOCOL:
                            conn->remote_settings.enable_connect_protocol = value;
                            break;
                    }
                }
                /* 远端调小动态表上限时须同步收缩编码表，保持与对端解码端一致 */
                hpack_set_max_size(&conn->hpack_enc, conn->remote_settings.header_table_size);
                h2_send_settings_ack(io, fd, conn);
            }
            break;

        case NL_H2_FRAME_HEADERS: {
            struct nl_http2_stream* stream = h2_find_or_create_stream(conn, header.stream_id);
            if (!stream) return -1;

            stream->request.version = NL_HTTP_VERSION_2;

            /* 流状态机（服务端视角）：IDLE→OPEN；END_STREAM 表示客户端
             * 不再发 DATA，置 HALF_CLOSED_REMOTE。 */
            if (stream->state == NL_H2_ST_IDLE)
                stream->state = NL_H2_ST_OPEN;
            if (header.flags & 0x01)  /* END_STREAM */
                stream->state = NL_H2_ST_HALF_CLOSED_REMOTE;

            /* END_HEADERS(0x04) 置位：头块完整于本帧；未置位：后续由 CONTINUATION 续帧。 */
            int end_headers = (header.flags & 0x04) != 0;

            if (!end_headers) {
                /* 累积已到达的头部块，等待 CONTINUATION 补全后一次性解析。
                 * 原实现无上限：恶意对端可无限发 CONTINUATION 撑爆堆（OOM DoS）。
                 * 与 H1 头字段上限同量级（64 条 × 4KB ≈ 256KB），超限按协议违规断开。 */
                size_t need = (conn->pending_headers_len ? conn->pending_headers_len : 0) + header.length;
                if (need > (size_t)256 * 1024) {
                    free(conn->pending_headers_block);
                    conn->pending_headers_block = NULL;
                    conn->pending_headers_len = 0;
                    conn->pending_headers_stream = 0;
                    return -1;
                }
                uint8_t* buf = realloc(conn->pending_headers_block, need + 1);
                if (!buf) return -1;
                memcpy(buf + conn->pending_headers_len, payload, header.length);
                conn->pending_headers_block = buf;
                conn->pending_headers_len = need;
                conn->pending_headers_stream = header.stream_id;
                break;
            }

            if (h2_apply_header_block(conn, stream, payload, header.length) < 0) {
                return -1;
            }

            /* RFC 8441 Extended CONNECT（:method=CONNECT + :protocol=websocket）：
             * 回 200 HEADERS 并保持流双向，之后由 DATA 帧承载 WS 帧 */
            if (h2_ws_try_extended_connect(io, fd, conn, stream)) break;

            /* 派发时机：END_STREAM 已到 → 立即派发；否则只有"确有正文"才挂起。
             * 第4b轮原实现只看 END_STREAM 标志，无正文的 GET 也被挂起，响应
             * 推迟到 DATA 帧才发出，流状态与释放时机全错（见 h2_request_expects_body）。 */
            if ((header.flags & 0x01) || !h2_request_expects_body(stream)) {
                h2_dispatch_request(io, fd, conn, stream, handler, user_data);
            } else {
                stream->handler_pending = 1;
            }
            break;
        }

        case NL_H2_FRAME_CONTINUATION: {
            /* 无流/无累积中的头块：协议违规，忽略 */
            if (header.stream_id == 0 || !conn->pending_headers_block) break;
            if (conn->pending_headers_stream != header.stream_id) break;

            int end_headers = (header.flags & 0x04) != 0;

            if (!end_headers) {
                /* 仍未结束，继续累积（本帧是中间 CONTINUATION）。同上设上限。 */
                size_t need = conn->pending_headers_len + header.length;
                if (need > (size_t)256 * 1024) {
                    free(conn->pending_headers_block);
                    conn->pending_headers_block = NULL;
                    conn->pending_headers_len = 0;
                    conn->pending_headers_stream = 0;
                    return -1;
                }
                uint8_t* buf = realloc(conn->pending_headers_block, need + 1);
                if (!buf) return -1;
                memcpy(buf + conn->pending_headers_len, payload, header.length);
                conn->pending_headers_block = buf;
                conn->pending_headers_len = need;
                break;
            }

            /* END_HEADERS：解析已累积的完整头块 */
            struct nl_http2_stream* stream = h2_find_or_create_stream(conn, header.stream_id);
            if (!stream) return -1;
            stream->request.version = NL_HTTP_VERSION_2;

            if (h2_apply_header_block(conn, stream, conn->pending_headers_block, conn->pending_headers_len) < 0) {
                free(conn->pending_headers_block);
                conn->pending_headers_block = NULL;
                conn->pending_headers_len = 0;
                conn->pending_headers_stream = 0;
                return -1;
            }

            free(conn->pending_headers_block);
            conn->pending_headers_block = NULL;
            conn->pending_headers_len = 0;
            conn->pending_headers_stream = 0;

            if (h2_ws_try_extended_connect(io, fd, conn, stream)) break;

            /* END_STREAM 标志在原 HEADERS 帧上（已写入流状态），CONTINUATION
             * 本身不带该标志：状态为 HALF_CLOSED_REMOTE 即已收完对端。
             * 与 HEADERS 路径同一判据——无正文预期就立即派发，不看标志。 */
            if (stream->state == NL_H2_ST_HALF_CLOSED_REMOTE ||
                !h2_request_expects_body(stream)) {
                h2_dispatch_request(io, fd, conn, stream, handler, user_data);
            } else {
                stream->handler_pending = 1;   /* 有请求体：等 DATA 收满再派发 */
            }
            break;
        }

        case NL_H2_FRAME_PUSH_PROMISE: {
            /* 服务端→客户端预留流 + promise 头块（:path/:method）。
             * 这里按 H2 语义创建预留流并解析 promise 头块；若远端
             * 禁止 PUSH（本地 enable_push=0）则忽略。 */
            if (!conn->local_settings.enable_push) break;

            /* PRIORITY 标志时 payload 前 4 字节为依赖流/优先级，
             * promised_stream_id 从其后读（第110轮审计：原恒从
             * payload[0] 读，带 PRIORITY 时解析错位拿到依赖流 ID；
             * 长度检查也须按 offset+4 校验）。 */
            size_t offset = (header.flags & 0x02) ? 4 : 0;
            if (header.length < offset + 4) break;
            uint32_t promised_stream = ((uint32_t)payload[offset] << 24) | ((uint32_t)payload[offset + 1] << 16) |
                                       ((uint32_t)payload[offset + 2] << 8) | payload[offset + 3];
            offset += 4;

            struct nl_http2_stream* stream = h2_find_or_create_stream(conn, promised_stream);
            if (!stream) return -1;
            stream->request.version = NL_HTTP_VERSION_2;

            /* promise 头块（仅 :method/:path）解析进 request；不触发 handler */
            if (offset < header.length) {
                h2_apply_header_block(conn, stream, payload + offset, header.length - offset);
            }
            break;
        }

        case NL_H2_FRAME_DATA: {
            /* 只查不建：流已释放（响应完成/RST）时的迟到 DATA 直接忽略，
             * 否则 h2_find_or_create 会为已关闭流重新分配并再次泄漏 */
            struct nl_http2_stream* stream = conn->streams;
            while (stream && stream->id != header.stream_id) stream = stream->next;
            if (!stream) break;

            if (stream->ws) {
                /* H2 WebSocket 隧道：DATA 载荷是 RFC6455 帧（可跨 DATA/多帧） */
                int ended = 0;
                if (header.length > 0) {
                    int frc = nl_ws_session_feed((nl_ws_session_t*)stream->ws,
                                                 (const char*)payload, header.length);
                    if (frc != 0) ended = 1;
                    h2_send_window_update(io, fd, conn, header.stream_id, header.length);
                    h2_send_window_update(io, fd, conn, 0, header.length);
                }
                if (header.flags & 0x01) ended = 1;   /* END_STREAM：客户端结束发送 */
                if (ended) h2_release_stream(conn, stream);
                break;
            }

            if (header.length > 0) {
                /* 请求体总上限与 H1 一致（64MiB）：超限停止累积，避免恶意对端
                 * 无界 realloc 拖垮进程（原实现无上限）。 */
                if (stream->request.body_size >= (size_t)64 * 1024 * 1024) {
                    /* 已超限：不再增长，仅回窗口更新维持协议活性 */
                } else {
                    size_t add = header.length;
                    if (stream->request.body_size + add > (size_t)64 * 1024 * 1024)
                        add = (size_t)64 * 1024 * 1024 - stream->request.body_size;
                    char* new_body = realloc(stream->request.body, stream->request.body_size + add);
                    if (new_body) {
                        memcpy(new_body + stream->request.body_size, payload, add);
                        stream->request.body = new_body;
                        stream->request.body_size += add;
                    }
                }
            }

            h2_send_window_update(io, fd, conn, header.stream_id, header.length);
            h2_send_window_update(io, fd, conn, 0, header.length);

            if (header.flags & 0x01) {  /* END_STREAM：请求体收完 */
                /* 头块已解析但 handler 尚未派发 → 此刻 body 才是完整的。
                 * 派发会走 h2_send_headers，响应无正文时它已就地释放该流，
                 * 故必须按 id 重新定位，不能继续用旧指针（UAF）。 */
                if (stream->handler_pending) {
                    h2_dispatch_request(io, fd, conn, stream, handler, user_data);
                    struct nl_http2_stream* alive = conn->streams;
                    while (alive && alive->id != header.stream_id) alive = alive->next;
                    if (!alive) break;          /* 响应无正文：流已释放，收工 */
                    stream = alive;
                }
                if (stream->state == NL_H2_ST_HALF_CLOSED_LOCAL) {
                    /* 双向都结束：立即摘链释放（防长连接累计 OOM） */
                    stream->state = NL_H2_ST_CLOSED;
                    h2_release_stream(conn, stream);
                } else {
                    stream->state = NL_H2_ST_HALF_CLOSED_REMOTE;
                }
            }
            break;
        }

        case NL_H2_FRAME_WINDOW_UPDATE:
            if (header.length >= 4) {
                /* RFC 7540 §6.9.1：增量最大 2^31-1（最高位为保留位，
                 * 按 0 屏蔽），窗口封顶 2^31-1。原实现直接 += int：
                 * 恶意大增量可致有符号溢出 UB 与窗口负数（第110轮审计）。
                 * 64 位求和后 clamp，永不溢出。 */
                uint32_t inc = (((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                               ((uint32_t)payload[2] << 8) | payload[3]) & 0x7FFFFFFFu;
                if (header.stream_id == 0) {
                    int64_t nw = (int64_t)conn->connection_window_size + (int64_t)inc;
                    conn->connection_window_size = (nw > INT32_MAX) ? INT32_MAX : (int)nw;
                    /* 连接窗口扩大：所有仍有待发 WS 数据的流逐流续发 */
                    for (struct nl_http2_stream* s = conn->streams; s; s = s->next) {
                        if (s->ws && s->ws_out_off < s->ws_out_len)
                            (void)h2_ws_flush_stream(conn, io, fd, s);
                    }
                } else {
                    /* 只查不建：迟到的窗口更新不为已释放流重新分配内存 */
                    struct nl_http2_stream* stream = conn->streams;
                    while (stream && stream->id != header.stream_id) stream = stream->next;
                    if (stream) {
                        int64_t nw = (int64_t)stream->window_size + (int64_t)inc;
                        stream->window_size = (nw > INT32_MAX) ? INT32_MAX : (int)nw;
                        if (stream->ws && stream->ws_out_off < stream->ws_out_len)
                            (void)h2_ws_flush_stream(conn, io, fd, stream);
                    }
                }
            }
            break;

        case NL_H2_FRAME_PING:
            if (!(header.flags & 0x01)) {
                /* PING 载荷必须恰为 8 字节。原实现只在 payload+8 在场时才 memcpy，
                 * 却无条件发 17 字节——header.length<8 时 frame[9..16] 是未初始化
                 * 栈，会把 8 字节栈内存泄露给对端。不足 8 字节属畸形帧，忽略不回。 */
                if (payload + 8 <= data + len) {
                    struct nl_h2_frame_header ack_header = header;
                    ack_header.flags = 0x01;
                    uint8_t frame[17];
                    h2_frame_header_write(frame, &ack_header);
                    memcpy(frame + 9, payload, 8);
                    io->write_h2_frame(io, fd, frame, 17);  /* PING ACK 写失败可忽略 */
                }
            }
            break;

        case NL_H2_FRAME_PRIORITY:
            /* RFC 7540 §6.3：服务端可安全忽略优先级信息，仅需消费帧 */
            break;

        case NL_H2_FRAME_RST_STREAM: {
            /* 仅搜索已有流，不创建（对未知流的 RST 无需理会）；
             * 收到 RST 立即摘链释放，防止对端反复重置导致流堆积 */
            struct nl_http2_stream* stream = conn->streams;
            while (stream && stream->id != header.stream_id) stream = stream->next;
            if (stream) h2_release_stream(conn, stream);
            break;
        }

        case NL_H2_FRAME_GOAWAY:
            /* 收到 GOAWAY：对端不再接受新流，置 draining（仍处理已开的流） */
            conn->draining = 1;
            if (header.length >= 8) {
                conn->goaway_last_stream = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                                           ((uint32_t)payload[2] << 8) | payload[3];
            }
            break;
    }

    return 0;
}

/* ============================================================
 * 连接初始化（common 部分：默认值 + hpack）
 *
 * 锁的初始化（pthread_mutex_init / InitializeCriticalSection）属于平台
 * 行为，由各平台 .c 在调用本函数后通过 NL_HTTP_MUTEX_LOCK 宏补齐；
 * 此处保持平台无关，避免直接依赖 <pthread.h>/<winsock2.h>。
 * ============================================================ */

void h2_connection_init(struct nl_http2_connection* conn, nl_http_handle_t fd) {
    if (!conn) return;
    memset(conn, 0, sizeof(*conn));
    conn->fd = fd;

    conn->local_settings.header_table_size = 4096;
    conn->local_settings.enable_push = 0;
    conn->local_settings.max_concurrent_streams = 100;
    conn->local_settings.initial_window_size = H2_DEFAULT_WINDOW_SIZE;
    conn->local_settings.max_frame_size = H2_MAX_FRAME_SIZE;
    conn->local_settings.max_header_list_size = 16384;

    conn->connection_window_size = H2_DEFAULT_WINDOW_SIZE;
    conn->preface_sent = 0;
    conn->settings_ack_received = 0;
    conn->draining = 0;
    conn->goaway_last_stream = 0;
    conn->streams = NULL;

    /* 远端初始参数为 RFC 7540 §6.5.2 默认值（未收到 SETTINGS 前生效）：
     * 无并发流限制用 0xFFFFFFFF 表示；max_header_list_size=0 表示无限制。 */
    conn->remote_settings.header_table_size = 4096;
    conn->remote_settings.enable_push = 1;
    conn->remote_settings.max_concurrent_streams = 0xFFFFFFFFu;
    conn->remote_settings.initial_window_size = H2_DEFAULT_WINDOW_SIZE;
    conn->remote_settings.max_frame_size = H2_MAX_FRAME_SIZE;
    conn->remote_settings.max_header_list_size = 0;

    hpack_init(&conn->hpack);
    hpack_init(&conn->hpack_enc);
    /* 编码表初始上限跟随远端默认动态表容量（4096），收到 SETTINGS 后再调整 */
    conn->hpack_enc.max_dynamic_table_size = 4096;
}

void h2_connection_cleanup(struct nl_http2_connection* conn) {
    if (!conn) return;

    hpack_free(&conn->hpack);
    hpack_free(&conn->hpack_enc);

    if (conn->pending_headers_block) {
        free(conn->pending_headers_block);
        conn->pending_headers_block = NULL;
        conn->pending_headers_len = 0;
        conn->pending_headers_stream = 0;
    }

    struct nl_http2_stream* stream = conn->streams;
    while (stream) {
        struct nl_http2_stream* next = stream->next;
        h2_ws_stream_cleanup(stream);
        if (stream->request.body) free(stream->request.body);
        if (stream->response.body) free(stream->response.body);
        nl_http_headers_free(stream->request.headers, stream->request.header_count);
        nl_http_headers_free(stream->response.headers, stream->response.header_count);
        free(stream);
        stream = next;
    }
    conn->streams = NULL;
}

/* ============================================================
 * 请求 / 响应 访问器
 * ============================================================ */

nlh_http_method_t nl_http_request_get_method(const nl_http_request_t* req) {
    if (!req) return NL_HTTP_UNKNOWN;
    return req->method;
}

nl_http_version_t nl_http_request_get_version(const nl_http_request_t* req) {
    if (!req) return NL_HTTP_VERSION_1_1;
    return req->version;
}

const char* nl_http_request_get_path(const nl_http_request_t* req) {
    if (!req) return NULL;
    return req->path;
}

NL_HTTP_INT_API void nl_http_headers_free(struct nl_http_header* headers, int count) {
    if (!headers) return;
    for (int i = 0; i < count; i++) {
        free(headers[i].value);
        headers[i].value = NULL;
    }
}

const char* nl_http_request_get_header(const nl_http_request_t* req, const char* name) {
    if (!req || !name) return NULL;
    for (int i = 0; i < req->header_count; i++) {
        if (strcmp(req->headers[i].name, name) == 0) {
            return req->headers[i].value;
        }
    }
    return NULL;
}

const char* nl_http_request_get_body(const nl_http_request_t* req) {
    if (!req) return NULL;
    return req->body;
}

size_t nl_http_request_get_body_size(const nl_http_request_t* req) {
    if (!req) return 0;
    return req->body_size;
}

void nl_http_response_set_status(nl_http_response_t* resp, int status) {
    if (resp) resp->status = status;
}

void nl_http_response_set_header(nl_http_response_t* resp, const char* name, const char* value) {
    if (!resp || !name || !value || resp->header_count >= MAX_HEADERS) return;

    /* 头值按需动态分配（第200轮），超 4096 规范上限或 OOM 则丢弃该头 */
    if (strlen(value) > MAX_HEADER_VALUE) return;
    char* vbuf = (char*)malloc(strlen(value) + 1);
    if (!vbuf) return;

    snprintf(resp->headers[resp->header_count].name, MAX_HEADER_NAME, "%s", name);
    memcpy(vbuf, value, strlen(value) + 1);
    resp->headers[resp->header_count].value = vbuf;
    resp->header_count++;
}

void nl_http_response_set_body(nl_http_response_t* resp, const char* body, size_t len) {
    if (!resp) return;

    /* body 与文件响应互斥 */
    if (resp->file_path) {
        free(resp->file_path);
        resp->file_path = NULL;
        resp->file_size = 0;
    }
    if (resp->body) free(resp->body);
    resp->body = malloc(len + 1);
    if (resp->body) {
        memcpy(resp->body, body, len);
        resp->body[len] = '\0';
        resp->body_size = len;
    }
}

void nl_http_response_set_file(nl_http_response_t* resp, const char* path, size_t size) {
    if (!resp) return;

    /* 文件响应与内存 body 互斥 */
    if (resp->body) {
        free(resp->body);
        resp->body = NULL;
        resp->body_size = 0;
    }
    if (resp->file_path) {
        free(resp->file_path);
        resp->file_path = NULL;
    }
    if (!path) {
        resp->file_size = 0;
        return;
    }

    /* v3.1.0：文件不存在/不可读时不再回 200+头 然后 0 字节挂死，
     * 改为 404 + 空正文，客户端立即得到确定的错误响应。 */
    FILE* f = fopen(path, "rb");
    if (!f) {
        resp->file_size = 0;
        resp->status = 404;
        nl_http_response_set_body(resp, "", 0);
        return;
    }
    fclose(f);

    resp->file_path = (char*)malloc(strlen(path) + 1);
    if (resp->file_path) {
        strcpy(resp->file_path, path);
        resp->file_size = size;
    } else {
        resp->file_size = 0;
    }
}

/* ============================================================
 * 帧编解码回环（端对端联调）
 *
 * 纯内存，供单元测试 / 联调校验编解码正确性。
 * ============================================================ */

int h2_frame_roundtrip(uint8_t* data, size_t data_cap,
                       const struct nl_h2_frame_header* header,
                       const uint8_t* payload, size_t payload_len) {
    if (!data || !header || payload_len > H2_MAX_FRAME_SIZE) return 0;
    if (data_cap < 9 + payload_len) return 0;

    h2_frame_header_write(data, header);
    if (payload_len > 0) memcpy(data + 9, payload, payload_len);

    struct nl_h2_frame_header back;
    h2_frame_header_read(data, &back);
    if (back.length != header->length || back.type != header->type ||
        back.flags != header->flags || back.stream_id != header->stream_id) {
        return 0;
    }
    if (header->length != payload_len) return 0;
    if (payload_len > 0 && back.length > 0 &&
        memcmp(data + 9, payload, back.length) != 0) return 0;
    return 1;
}

/* ============================================================
 * 增量 H1 连接状态机（事件驱动传输使用）
 *
 * 与阻塞式 nl_http_run_h1_session 使用同一套扫描/解析/响应生成逻辑，
 * 区别仅在于：输入由调用方 feed 进来，输出由调用方从缓冲区取走后写回
 * socket；任何一步都不在内部调用阻塞的 recv/send。
 * ============================================================ */

struct nl_http_h1_conn {
    nl_http_handler handler;
    void* user_data;
    nl_http_ws_on_message_fn ws_on_message;
    nl_http_ws_on_close_fn ws_on_close;
    void* ws_user_data;

    char* in;
    size_t in_len;
    size_t in_cap;
    nl_upload_t upload;
    int have_need;
    size_t need;
    int cont_sent;

    char* out;
    size_t out_len;
    size_t out_off;
    size_t out_cap;

    int keep_alive;
    int close_req;
    int ws_active;
    nl_ws_session_t* ws;
    FILE* file;
    size_t file_remain;
};

/* 追加输入。返回 0=完整追加，1=超出最大请求缓冲（只追加到上限），<0=分配失败。 */
static int h1_in_append(nl_http_h1_conn_t* c, const char* data, size_t len) {
    if (len == 0) return 0;
    int rc = 0;
    if (c->in_len + len >= NL_HTTP_MAX_REQUEST) {
        len = (NL_HTTP_MAX_REQUEST - 1) - c->in_len;
        rc = 1;
    }
    size_t need = c->in_len + len + 1;
    if (need > c->in_cap) {
        size_t ncap = c->in_cap ? c->in_cap : 16384;
        while (ncap < need) {
            if (ncap > SIZE_MAX / 2) return -1;
            ncap *= 2;
        }
        char* nb = (char*)realloc(c->in, ncap);
        if (!nb) return -1;
        c->in = nb;
        c->in_cap = ncap;
    }
    if (len) memcpy(c->in + c->in_len, data, len);
    c->in_len += len;
    c->in[c->in_len] = '\0';
    return rc;
}

static int h1_out_reserve(nl_http_h1_conn_t* c, size_t add) {
    size_t pend = c->out_len - c->out_off;
    if (add > NL_HTTP_H1_OUT_LIMIT || pend > NL_HTTP_H1_OUT_LIMIT - add)
        return -1;
    if (c->out_off > 0 && c->out_len + add > c->out_cap) {
        memmove(c->out, c->out + c->out_off, pend);
        c->out_len = pend;
        c->out_off = 0;
    }
    if (c->out_len + add > c->out_cap) {
        size_t ncap = c->out_cap ? c->out_cap : 4096;
        while (ncap < c->out_len + add) {
            if (ncap >= NL_HTTP_H1_OUT_LIMIT / 2) { ncap = NL_HTTP_H1_OUT_LIMIT; break; }
            ncap *= 2;
        }
        if (ncap < c->out_len + add) return -1;
        char* nb = (char*)realloc(c->out, ncap);
        if (!nb) return -1;
        c->out = nb;
        c->out_cap = ncap;
    }
    return 0;
}

static int h1_out_append(nl_http_h1_conn_t* c, const char* data, size_t len) {
    if (len == 0) return 0;
    if (h1_out_reserve(c, len) != 0) return -1;
    memcpy(c->out + c->out_len, data, len);
    c->out_len += len;
    return 0;
}

/* 文件响应按需续读：仅在待发水位低于 64KB 时补充一块，避免整文件进内存。 */
static void h1_file_refill(nl_http_h1_conn_t* c) {
    while (c->file && c->file_remain > 0) {
        size_t pend = c->out_len - c->out_off;
        if (pend >= 64 * 1024) break;
        size_t chunk = 64 * 1024;
        if (chunk > c->file_remain) chunk = c->file_remain;
        if (h1_out_reserve(c, chunk) != 0) { c->close_req = 1; break; }
        size_t got = fread(c->out + c->out_len, 1, chunk, c->file);
        if (got == 0) { c->close_req = 1; break; }
        c->out_len += got;
        c->file_remain -= got;
        if (c->file_remain == 0) { fclose(c->file); c->file = NULL; }
    }
}

static void h1_consume_input(nl_http_h1_conn_t* c, size_t n) {
    if (n >= c->in_len) {
        c->in_len = 0;
        if (c->in) c->in[0] = '\0';
    } else {
        memmove(c->in, c->in + n, c->in_len - n);
        c->in_len -= n;
        c->in[c->in_len] = '\0';
    }
    c->upload = (nl_upload_t){0};
    c->have_need = 0;
    c->need = 0;
    c->cont_sent = 0;
}

static void h1_emit_error(nl_http_h1_conn_t* c, int code) {
    const char* r;
    if (code == 413)
        r = "HTTP/1.1 413 Request Entity Too Large\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
    else
        r = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
    (void)h1_out_append(c, r, strlen(r));
    c->close_req = 1;
    c->keep_alive = 0;
    c->in_len = 0;
    if (c->in) c->in[0] = '\0';
}

static int h1_ws_send_bridge(void* ctx, const void* frame, size_t len) {
    nl_http_h1_conn_t* c = (nl_http_h1_conn_t*)ctx;
    if (!c || c->close_req) return -1;
    return h1_out_append(c, (const char*)frame, len) == 0 ? 0 : -1;
}

static int h1_dispatch(nl_http_h1_conn_t* c, size_t rlen) {
    char saved = c->in[rlen];
    c->in[rlen] = '\0';
    nl_http_request_t* req = (nl_http_request_t*)malloc(sizeof(*req));
    nl_http_response_t* resp = (nl_http_response_t*)malloc(sizeof(*resp));
    if (!req || !resp) {
        free(req);
        free(resp);
        c->in[rlen] = saved;
        c->close_req = 1;
        return 0;
    }
    memset(resp, 0, sizeof(*resp));
    resp->status = 200;
    int parsed = 0;
    int parse_rc = nl_http_parse_request(req, c->in, rlen);

    if (parse_rc == 0) {
        parsed = 1;
        const char* conn_hdr = nl_http_request_get_header(req, "Connection");
        if (conn_hdr && strcasecmp(conn_hdr, "close") == 0) c->keep_alive = 0;
        if (req->version == NL_HTTP_VERSION_1_0) {
            const char* ka = nl_http_request_get_header(req, "Keep-Alive");
            if (!ka) c->keep_alive = 0;
        }
        if (c->ws_on_message && nl_http_is_ws_upgrade(req)) {
            char resp101[NL_WS_101_RESP_MAX];
            size_t r101 = 0;
            if (nl_ws_build_101_response(c->in, resp101, sizeof(resp101),
                                         &r101) == 0) {
                int ok = r101 > 0 && h1_out_append(c, resp101, r101) == 0;
                if (req->body) free(req->body);
                nl_http_headers_free(req->headers, req->header_count);
                nl_http_headers_free(resp->headers, resp->header_count);
                free(req);
                free(resp);
                c->in[rlen] = saved;
                h1_consume_input(c, rlen);
                if (ok) {
                    nl_ws_session_t* ws =
                        (nl_ws_session_t*)calloc(1, sizeof(*ws));
                    if (ws && nl_ws_session_init(ws, h1_ws_send_bridge, c,
                                                 c->ws_on_message,
                                                 c->ws_on_close,
                                                 c->ws_user_data) == 0) {
                        c->ws = ws;
                        c->ws_active = 1;
                    } else {
                        free(ws);
                        c->close_req = 1;
                    }
                } else {
                    c->close_req = 1;
                }
                return 0;
            }
        }
        if (c->handler)
            c->handler(req, resp, c->user_data);
        else
            nl_http_response_set_body(resp,
                "<html><body><h1>Hello, NetLeaf HTTP/1.1!</h1></body></html>", 53);
    } else if (parse_rc == -2) {
        c->keep_alive = 0;
        resp->status = 431;
        nl_http_response_set_header(resp, "Connection", "close");
        nl_http_response_set_body(resp, "", 0);
    } else if (parse_rc == -3) {
        c->keep_alive = 0;
        resp->status = 414;
        nl_http_response_set_header(resp, "Connection", "close");
        nl_http_response_set_body(resp, "", 0);
    } else {
        c->keep_alive = 0;
        resp->status = 400;
        nl_http_response_set_header(resp, "Connection", "close");
        nl_http_response_set_body(resp, "", 0);
    }

    if (c->keep_alive && parsed)
        nl_http_response_set_header(resp, "Connection", "keep-alive");
    char* response_data = NULL;
    size_t response_len = 0;
    nl_http_generate_response_http1(resp, &response_data, &response_len);
    if (response_data && response_len > 0) {
        if (h1_out_append(c, response_data, response_len) != 0)
            c->close_req = 1;
    }
    free(response_data);
    if (resp->file_path) {
        FILE* f = fopen(resp->file_path, "rb");
        if (f) {
            c->file = f;
            c->file_remain = resp->file_size;
        } else {
            c->close_req = 1;
        }
        free(resp->file_path);
        resp->file_path = NULL;
    }
    if (resp->body) free(resp->body);
    nl_http_headers_free(resp->headers, resp->header_count);
    if (req->body) free(req->body);
    nl_http_headers_free(req->headers, req->header_count);
    free(req);
    free(resp);
    c->in[rlen] = saved;
    h1_consume_input(c, rlen);
    if (!c->keep_alive) c->close_req = 1;
    if (c->file) h1_file_refill(c);
    return 0;
}

static int h1_pump(nl_http_h1_conn_t* c) {
    while (!c->ws_active && !c->close_req) {
        size_t next_need = 0;
        int st;
        if (c->upload.header != 0) {
            st = 0;
        } else if (c->have_need) {
            if (c->in_len >= c->need - 1) st = 1;
            else return 0;
        } else {
            st = nl_http_scan_request(c->in, c->in_len, &next_need, &c->upload);
            if (st == -1) {
                if (c->in_len >= NL_HTTP_MAX_REQUEST - 1) h1_emit_error(c, 413);
                return 0;
            }
            if (st == -2) { h1_emit_error(c, 400); return 0; }
        }
        if (st == 0 && c->upload.header != 0) {
            int rc = nl_upload_scan(&c->upload, c->in, c->in_len,
                                    NL_HTTP_MAX_REQUEST - 1);
            if (rc == -2 || (!rc && c->in_len == NL_HTTP_MAX_REQUEST - 1)) {
                h1_emit_error(c, 413);
                return 0;
            }
            if (rc == -1) { h1_emit_error(c, 400); return 0; }
            if (rc == 1 && nl_upload_commit(&c->upload, c->in, &c->in_len)) {
                h1_emit_error(c, 400);
                return 0;
            }
            st = rc < 0 ? -2 : rc;
        }
        if (st == 1) {
            size_t rlen;
            if (c->upload.header != 0) rlen = c->in_len;
            else if (c->have_need) rlen = c->need - 1;
            else if (next_need > 0) rlen = next_need - 1;
            else {
                long term = nl_http_find_terminator(c->in, c->in_len);
                rlen = term >= 0 ? (size_t)term + 4 : c->in_len;
            }
            if (rlen > c->in_len) rlen = c->in_len;
            if (h1_dispatch(c, rlen) != 0) return -1;
            continue;
        }
        /* st == 0：头部已齐但主体未收满 */
        if (c->upload.header == 0) {
            if (next_need > NL_HTTP_MAX_REQUEST) {
                h1_emit_error(c, 413);
                return 0;
            }
            c->have_need = 1;
            c->need = next_need;
        }
        if (!c->cont_sent) {
            c->cont_sent = 1;
            if (nl_http_expect_100(c->in, c->in_len)) {
                static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                (void)h1_out_append(c, cont, sizeof(cont) - 1);
            }
        }
        return 0;
    }
    return 0;
}

int nl_http_h1_conn_init(nl_http_h1_conn_t** out,
                         nl_http_handler handler, void* user_data,
                         nl_http_ws_on_message_fn ws_on_message,
                         nl_http_ws_on_close_fn ws_on_close,
                         void* ws_user_data) {
    if (!out) return -1;
    *out = NULL;
    nl_http_h1_conn_t* c = (nl_http_h1_conn_t*)calloc(1, sizeof(*c));
    if (!c) return -1;
    c->handler = handler;
    c->user_data = user_data;
    c->ws_on_message = ws_on_message;
    c->ws_on_close = ws_on_close;
    c->ws_user_data = ws_user_data;
    c->keep_alive = 1;
    *out = c;
    return 0;
}

void nl_http_h1_conn_free(nl_http_h1_conn_t* c) {
    if (!c) return;
    if (c->ws) {
        nl_ws_session_finish(c->ws);
        free(c->ws);
    }
    if (c->file) fclose(c->file);
    free(c->in);
    free(c->out);
    free(c);
}

int nl_http_h1_conn_feed(nl_http_h1_conn_t* c, const char* data, size_t len) {
    if (!c) return -1;
    if (c->close_req) return 1;
    if (c->ws_active) {
        if (len == 0) return 0;
        int rc = nl_ws_session_feed(c->ws, data, len);
        if (rc < 0) return -1;
        if (rc == 1) { c->close_req = 1; return 1; }
        return 0;
    }
    int overflow = 0;
    if (len) {
        int arc = h1_in_append(c, data, len);
        if (arc < 0) return -1;
        overflow = arc;
    }
    if (h1_pump(c) != 0) return -1;
    if (c->ws_active) {
        if (c->in_len > 0) {
            int rc = nl_ws_session_feed(c->ws, c->in, c->in_len);
            c->in_len = 0;
            c->in[0] = '\0';
            if (rc < 0) return -1;
            if (rc == 1) c->close_req = 1;
        }
        return c->close_req ? 1 : 0;
    }
    if (overflow && !c->close_req) h1_emit_error(c, 413);
    return c->close_req ? 1 : 0;
}

const char* nl_http_h1_conn_output(const nl_http_h1_conn_t* c, size_t* len) {
    if (!c) { if (len) *len = 0; return NULL; }
    size_t pend = c->out_len - c->out_off;
    if (len) *len = pend;
    return pend > 0 ? c->out + c->out_off : NULL;
}

void nl_http_h1_conn_consume(nl_http_h1_conn_t* c, size_t n) {
    if (!c) return;
    size_t pend = c->out_len - c->out_off;
    if (n > pend) n = pend;
    c->out_off += n;
    if (c->out_off == c->out_len) {
        c->out_off = 0;
        c->out_len = 0;
    }
    if (c->file) h1_file_refill(c);
}

int nl_http_h1_conn_pending_output(const nl_http_h1_conn_t* c) {
    return c && c->out_len > c->out_off;
}

int nl_http_h1_conn_should_close(const nl_http_h1_conn_t* c) {
    return !c || c->close_req;
}

int nl_http_h1_conn_is_ws(const nl_http_h1_conn_t* c) {
    return c && c->ws_active;
}

void* nl_http_h1_conn_ws_handle(const nl_http_h1_conn_t* c) {
    return c ? (void*)c->ws : NULL;
}

/* ============================================================
 * 增量 H2 连接状态机（事件驱动传输使用）
 *
 * 阻塞版 nl_http_run_h2_session 在 recv 上等数据、在 write_h2_frame 上
 * 写完整帧。本状态机复用同一套 h2_connection_init / h2_process_frame，
 * 把协议输出写入输出缓冲、协议输入由调用方 feed；H2 WebSocket 经同一
 * nl_ws_session 增量拆帧，逐流发送队列仍由 h2_ws_flush_stream 驱动。
 * ============================================================ */

struct nl_http_h2_conn {
    struct nl_http2_connection conn;
    struct nl_http_io io;
    nl_http_handler handler;
    void* user_data;

    uint8_t* in;
    size_t in_len;
    size_t in_cap;
    int preface_done;

    char* out;
    size_t out_len;
    size_t out_off;
    size_t out_cap;

    int close_req;
};

static int h2c_out_reserve(nl_http_h2_conn_t* c, size_t add) {
    size_t pend = c->out_len - c->out_off;
    if (add > NL_HTTP_H2_OUT_LIMIT || pend > NL_HTTP_H2_OUT_LIMIT - add)
        return -1;
    if (c->out_off > 0 && c->out_len + add > c->out_cap) {
        memmove(c->out, c->out + c->out_off, pend);
        c->out_len = pend;
        c->out_off = 0;
    }
    if (c->out_len + add > c->out_cap) {
        size_t ncap = c->out_cap ? c->out_cap : 4096;
        while (ncap < c->out_len + add) {
            if (ncap >= NL_HTTP_H2_OUT_LIMIT / 2) {
                ncap = NL_HTTP_H2_OUT_LIMIT;
                break;
            }
            ncap *= 2;
        }
        if (ncap < c->out_len + add) return -1;
        char* nb = (char*)realloc(c->out, ncap);
        if (!nb) return -1;
        c->out = nb;
        c->out_cap = ncap;
    }
    return 0;
}

static int h2c_out_append(nl_http_h2_conn_t* c, const void* data, size_t len) {
    if (len == 0) return 0;
    if (h2c_out_reserve(c, len) != 0) return -1;
    memcpy(c->out + c->out_len, data, len);
    c->out_len += len;
    return 0;
}

static int h2c_io_write(struct nl_http_io* io, nl_http_handle_t handle,
                        const uint8_t* data, size_t len) {
    (void)handle;
    nl_http_h2_conn_t* c = (nl_http_h2_conn_t*)io->user;
    if (!c || c->close_req) return -1;
    if (h2c_out_append(c, data, len) != 0) {
        c->close_req = 1;
        return -1;
    }
    return (int)len;
}

int nl_http_h2_conn_init(nl_http_h2_conn_t** out,
                         nl_http_handler handler, void* user_data,
                         nl_http_ws_on_message_fn ws_on_message,
                         nl_http_ws_on_close_fn ws_on_close,
                         void* ws_user_data) {
    if (!out) return -1;
    *out = NULL;
    nl_http_h2_conn_t* c = (nl_http_h2_conn_t*)calloc(1, sizeof(*c));
    if (!c) return -1;
    h2_connection_init(&c->conn, (nl_http_handle_t)0);
    NL_HTTP_MUTEX_INIT(&c->conn.mutex);
    c->conn.ws_on_message = ws_on_message;
    c->conn.ws_on_close = ws_on_close;
    c->conn.ws_user_data = ws_user_data;
    c->conn.local_settings.enable_connect_protocol = ws_on_message ? 1 : 0;
    c->io.write_h2_frame = h2c_io_write;
    c->io.user = c;
    c->handler = handler;
    c->user_data = user_data;
    *out = c;
    return 0;
}

void nl_http_h2_conn_free(nl_http_h2_conn_t* c) {
    if (!c) return;
    NL_HTTP_MUTEX_DESTROY(&c->conn.mutex);
    h2_connection_cleanup(&c->conn);
    free(c->in);
    free(c->out);
    free(c);
}

static int h2c_in_append(nl_http_h2_conn_t* c, const char* data, size_t len) {
    if (len == 0) return 0;
    if (c->in_len + len > 64u * 1024u) {
        /* 合法 H2 帧最大 16384+9 字节；长期收不齐一个帧按协议违规关闭。 */
        c->close_req = 1;
        return -1;
    }
    size_t need = c->in_len + len;
    if (need > c->in_cap) {
        size_t ncap = c->in_cap ? c->in_cap : 4096;
        while (ncap < need) ncap *= 2;
        uint8_t* nb = (uint8_t*)realloc(c->in, ncap);
        if (!nb) { c->close_req = 1; return -1; }
        c->in = nb;
        c->in_cap = ncap;
    }
    memcpy(c->in + c->in_len, data, len);
    c->in_len += len;
    return 0;
}

int nl_http_h2_conn_feed(nl_http_h2_conn_t* c, const char* data, size_t len) {
    if (!c) return -1;
    if (c->close_req) return 1;
    if (len && h2c_in_append(c, data, len) != 0) return -1;

    size_t off = 0;
    if (!c->preface_done) {
        if (c->in_len < H2_PREFACE_LEN) return 0;
        if (memcmp(c->in, h2_preface, H2_PREFACE_LEN) != 0) {
            c->close_req = 1;
            return 1;
        }
        c->preface_done = 1;
        c->conn.preface_sent = 1;
        (void)h2_send_settings(&c->io, (nl_http_handle_t)0, &c->conn);
        off = H2_PREFACE_LEN;
    }

    while (off + 9 <= c->in_len) {
        struct nl_h2_frame_header header;
        h2_frame_header_read(c->in + off, &header);
        if (header.length > H2_MAX_FRAME_SIZE) {
            c->close_req = 1;
            break;
        }
        if (off + 9 + header.length > c->in_len) break;
        int rc = h2_process_frame(&c->io, (nl_http_handle_t)0, &c->conn,
                                  c->in + off, 9 + header.length,
                                  c->handler, c->user_data);
        if (rc != 0) {
            c->close_req = 1;
            break;
        }
        off += 9 + header.length;
    }
    if (off > 0) {
        if (off >= c->in_len) {
            c->in_len = 0;
        } else {
            memmove(c->in, c->in + off, c->in_len - off);
            c->in_len -= off;
        }
    }
    return c->close_req ? 1 : 0;
}

const char* nl_http_h2_conn_output(const nl_http_h2_conn_t* c, size_t* len) {
    if (!c) { if (len) *len = 0; return NULL; }
    size_t pend = c->out_len - c->out_off;
    if (len) *len = pend;
    return pend > 0 ? c->out + c->out_off : NULL;
}

void nl_http_h2_conn_consume(nl_http_h2_conn_t* c, size_t n) {
    if (!c) return;
    size_t pend = c->out_len - c->out_off;
    if (n > pend) n = pend;
    c->out_off += n;
    if (c->out_off == c->out_len) {
        c->out_off = 0;
        c->out_len = 0;
    }
}

int nl_http_h2_conn_pending_output(const nl_http_h2_conn_t* c) {
    return c && c->out_len > c->out_off;
}

int nl_http_h2_conn_should_close(const nl_http_h2_conn_t* c) {
    return !c || c->close_req;
}
