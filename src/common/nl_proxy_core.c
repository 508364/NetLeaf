/*
 * nl_proxy_core.c - 反向代理会话层实现（平台无关）
 * 语义来源：Windows 版 pr_build_upstream_http / pr_up_parse_headers /
 * pr_up_parse_chunked / pr_parse_upstream_bytes（已修好的版本），三平台共用。
 */
#ifndef _GNU_SOURCE   /* c99 严格模式下暴露 getaddrinfo/AI_NUMERICSERV */
#define _GNU_SOURCE
#endif

#include "nl_proxy_core.h"
#include "nl_px_io.h"
#include "nl_upload.h"
#include "nl_uri.h"
/* 第206轮去重：nl_px_parse_method 需要 nl_http_method_t（NL_METHOD_*）。
 * netleaf.h 只含标准头与 netleaf_module.h，不会回包含本头，无循环。 */
#include "netleaf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <time.h>
#endif

/* netleaf_module.h 中的扩展查函数（避免公共头互相包含） */
extern void* nl_extension_get_func_by_id(const char* ext_id, const char* func_name);
extern int nl_extension_is_loaded(const char* library_id);
extern int nl_extension_auto_load(void);

/* ---------------- 小工具 ---------------- */

int nl_px_ci_starts(const char* s, size_t n, const char* prefix) {
    size_t i = 0;
    if (!s || !prefix) return 0;
    for (; prefix[i]; i++) {
        if (i >= n) return 0;
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != prefix[i]) return 0;
    }
    return 1;
}

/* 在 [s, s+n) 中查找 needle（替代非标准 memmem） */
static const char* px_memfind(const char* s, size_t n, const char* needle, size_t nl) {
    if (nl == 0) return s;
    if (!s || n < nl) return NULL;
    for (size_t i = 0; i + nl <= n; i++)
        if (s[i] == needle[0] && memcmp(s + i, needle, nl) == 0) return s + i;
    return NULL;
}

/* 忽略大小写判断 [s, s+n) 是否包含 needle（needle 为小写字面量） */
static int px_ci_has(const char* s, size_t n, const char* needle) {
    size_t nl = strlen(needle);
    if (nl == 0) return 1;
    if (!s || n < nl) return 0;
    for (size_t i = 0; i + nl <= n; i++) {
        size_t j = 0;
        for (; j < nl; j++) {
            char c = s[i + j];
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            if (c != needle[j]) break;
        }
        if (j == nl) return 1;
    }
    return 0;
}

/* ---------------- 上下文 ---------------- */

void nl_px_ctx_init(nl_px_ctx* c, char* linebuf, size_t linecap) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->up_parse = NL_PX_UP_HDR;
    c->chunk_state = NL_PX_CHUNK_SIZE;
    c->linebuf = linebuf;
    c->linecap = linecap ? linecap : 8192;
}

void nl_px_ctx_reset(nl_px_ctx* c) {
    if (!c) return;
    c->up_parse = NL_PX_UP_HDR;
    c->chunk_state = NL_PX_CHUNK_SIZE;
    c->req_is_head = 0;
    c->up_cl = 0;
    c->chunk_rem = 0;
    c->up_hlen = 0;
    c->resp_status = 0;
}

/* ---------------- 请求行解析 ---------------- */

int nl_px_parse_request_line(const char* line, size_t len,
                             char* method, size_t mcap,
                             char* path, size_t pcap,
                             char* proto, size_t vcap) {
    if (!line || !method || !path || !proto || mcap == 0 || pcap == 0 || vcap == 0)
        return -1;
    method[0] = path[0] = proto[0] = '\0';
    /* 容忍调用方把 CRLF 一起传进来（旧实现把 '\r' 当成了 proto 的一部分，
     * 转发时会在请求行尾产生双 CR）。 */
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) len--;

    size_t i = 0;
    while (i < len && line[i] != ' ') i++;
    if (i == 0 || i >= len) return -1;            /* 无 method 或只有一段 */
    size_t mlen = i;
    size_t p0 = i + 1;
    i = p0;
    while (i < len && line[i] != ' ') i++;
    if (i >= len || i == p0) return -1;           /* 无 path 或只有两段 */
    size_t plen = i - p0;
    size_t v0 = i + 1;
    if (v0 >= len) return -1;                     /* 无版本 */
    size_t vlen = len - v0;

    if (mlen >= mcap || plen >= pcap || vlen >= vcap) return -1;
    memcpy(method, line, mlen);       method[mlen] = '\0';
    memcpy(path, line + p0, plen);    path[plen] = '\0';
    memcpy(proto, line + v0, vlen);   proto[vlen] = '\0';
    return 0;
}

/* ---------------- legacy 请求解析与连接复用判定（三平台收敛） ---------------- */

/* 子串扫描（Windows 无 memmem，三平台统一走此实现，语义与 memmem 一致） */
static const char* nlpx_memmem(const char* h, size_t hn,
                               const char* n, size_t nn) {
    if (nn == 0) return h;
    if (!h || hn < nn) return NULL;
    for (size_t i = 0; i + nn <= hn; i++)
        if (memcmp(h + i, n, nn) == 0) return h + i;
    return NULL;
}

int nl_px_prepare_upload(char* data, int* length) {
    size_t len = (size_t)*length;
    const char *end = nl_px_find_hdr_end(data, len);
    if (!end) return 0; /* existing header accumulation / TCP handling */
    nl_upload_t u = {0};
    int framing = nl_upload_headers(&u, data, (size_t)(end - data) + 4);
    if (framing <= 0) return framing;
    int rc = nl_upload_scan(&u, data, len, 8192);
    if (!rc && len < 8192) return 1;
    if (rc != 1 || nl_upload_commit(&u, data, &len)) return -1;
    *length = (int)len;
    return 0;
}

int nl_px_parse_request_full(char* data, size_t* length, size_t capacity,
                             char* path, size_t path_size,
                             nl_http_method_t* method,
                             const char** body, size_t* body_size) {
    size_t len = *length;
    if (len > capacity) return NL_PARSE_BAD;
    if (!data || len == 0) return NL_PARSE_INCOMPLETE_HDR;

    // Find end of headers (double CRLF)
    const char* header_end = nlpx_memmem(data, len, "\r\n\r\n", 4);
    size_t sep = 4;
    if (!header_end) {
        header_end = nlpx_memmem(data, len, "\n\n", 2);
        sep = 2;
    }
    /* 半截头不再当完整请求处理（原实现找不到分隔符时以 data+len 兜底，
     * 静默/半截连接会立即被误解析并响应，A4 的根源之一）。 */
    if (!header_end) return len >= capacity ? NL_PARSE_BAD : NL_PARSE_INCOMPLETE_HDR;

    if (sep == 4) {
        nl_upload_t upload = {0};
        int framing = nl_upload_headers(&upload, data, (size_t)(header_end - data) + 4);
        if (framing < 0) return NL_PARSE_BAD;
        if (framing > 0) {
            int rc = nl_upload_scan(&upload, data, len, capacity);
            if (!rc && len < capacity) return NL_PARSE_INCOMPLETE_BODY;
            if (rc != 1 || nl_upload_commit(&upload, data, length)) return NL_PARSE_BAD;
            len = *length;
            header_end = data + len - upload.decoded - 4;
        }
    }

    // Parse first line: METHOD PATH VERSION
    // 只复制首行而非整个头部，且优先用栈缓冲：消除每请求一次 malloc + 全头部 memcpy
    size_t header_len = (size_t)(header_end - data);
    size_t line_len = 0;
    while (line_len < header_len && data[line_len] != '\n') line_len++;
    if (line_len > 0 && data[line_len - 1] == '\r') line_len--;
    char stack_line[256];
    char* line;
    if (line_len < sizeof(stack_line)) {
        line = stack_line;
    } else {
        line = (char*)malloc(line_len + 1);
        if (!line) return NL_PARSE_BAD;
    }
    memcpy(line, data, line_len);
    line[line_len] = '\0';

    char* space1 = strchr(line, ' ');
    char* space2 = space1 ? strchr(space1 + 1, ' ') : NULL;

    int rc = NL_PARSE_INCOMPLETE_BODY;
    if (space1 && space2) {
        *space1 = '\0';
        *space2 = '\0';

        // Parse method（公共层统一映射：PATCH/HEAD/OPTIONS/TRACE/CONNECT
        // 不再回退 GET——REST 方法分发依赖完整方法集）
        *method = (nl_http_method_t)nl_px_parse_method(line);

        // Parse path
        strncpy(path, space1 + 1, path_size - 1);
        path[path_size - 1] = '\0';

        /* 合法分块已规范化；仍有 TE、CL 冲突或长度超出缓冲时拒绝。 */
        const char* line_nl = memchr(data, '\n', header_len);   /* 头区 = 首行之后到空行 */
        const char* hdrs = line_nl ? line_nl + 1 : (const char*)header_end;
        size_t hdrs_len = (size_t)(header_end - hdrs);
        long long cl = nl_px_req_content_length(hdrs, hdrs_len);
        if (cl < 0 || (unsigned long long)cl > capacity - header_len - sep) {
            rc = NL_PARSE_BAD;
        } else {
            // Body starts after headers
            size_t body_start = (size_t)(header_end - data) + sep; // skip \r\n\r\n
            if (len - body_start < (size_t)cl) {
                rc = NL_PARSE_INCOMPLETE_BODY;   // body 未收齐：继续等（不再提前响应）
            } else {
                *body_size = (size_t)cl;         // 只取 CL 长度（多余字节按管道化丢弃，与既有一致）
                *body = cl > 0 ? data + body_start : NULL;
                rc = 0;
            }
        }
    } else {
        /* 头已收齐但请求行无两个空格 → 非法（原实现静默按 GET 空 body 处理） */
        *method = NL_METHOD_GET;
        *body_size = 0;
        *body = NULL;
        rc = NL_PARSE_BAD;
    }

    if (line != stack_line) free(line);
    return rc;
}

int nl_px_legacy_req_keepalive_buf(const char* d, size_t dl) {
    if (!d || dl < 12) return 0;
    const char* nl = memchr(d, '\n', dl);
    if (!nl) return 0;
    int v11 = 0;
    for (const char* p = d; p + 8 <= nl + 1; p++)
        if (memcmp(p, "HTTP/1.1", 8) == 0) { v11 = 1; break; }
    if (!v11) return 0;
    const char* he = nlpx_memmem(d, dl, "\r\n\r\n", 4);
    size_t hend = he ? (size_t)(he - d) : dl;
    for (size_t i = 0; i + 10 < hend; i++) {
        int m = 1;
        for (int k = 0; k < 10; k++) {
            char c = d[i + k];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (c != "connection"[k]) { m = 0; break; }
        }
        if (!m) continue;
        size_t j = i + 10;
        while (j < hend && d[j] != '\n' && d[j] != ':') j++;
        if (j < hend && d[j] == ':') {
            j++;
            size_t eol = j;
            while (eol < hend && d[eol] != '\n') eol++;
            for (size_t t = j; t + 5 <= eol; t++) {
                int cm = 1;
                for (int k = 0; k < 5; k++) {
                    char c = d[t + k];
                    if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
                    if (c != "close"[k]) { cm = 0; break; }
                }
                if (cm) return 0;
            }
        }
        i = (j > i) ? j : i + 1;
    }
    return 1;
}

int nl_px_legacy_resp_declares_close(const char* r, size_t n) {
    size_t lim = n < 512 ? n : 512;
    for (size_t i = 0; i + 19 <= lim; i++) {
        int m = 1;
        for (int k = 0; k < 19; k++) {
            char c = r[i + k];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (c != "connection: close"[k]) { m = 0; break; }
        }
        if (m) return 1;
    }
    return 0;
}

/* ---------------- 请求重组 ---------------- */

int nl_px_passthrough(char* out, size_t out_cap, const char* raw, size_t raw_len) {
    if (!out || !raw || raw_len == 0) return 0;
    if (raw_len > out_cap) return 0;   /* 放不下：不转发（保持整包语义） */
    memcpy(out, raw, raw_len);
    return (int)raw_len;
}

int nl_px_build_request(char* out, size_t out_cap,
                        const char* method, const char* path, const char* proto,
                        const char* upstream_host,
                        const char* raw_hdrs, size_t raw_hdrs_len,
                        const char* peer_ip) {
    if (!out || out_cap == 0 || !method || !path || !proto || !upstream_host) return -1;

    int total = snprintf(out, out_cap, "%s %s %s\r\nHost: %s\r\n",
                         method, path, proto, upstream_host);
    if (total < 0 || (size_t)total >= out_cap) return -1;

    /* 真实客户端 IP（调用方经 getpeername 取得；旧实现硬编码 127.0.0.1） */
    if (peer_ip && peer_ip[0]) {
        int n = snprintf(out + total, out_cap - (size_t)total,
                         "X-Forwarded-For: %s\r\n", peer_ip);
        if (n > 0 && (size_t)n < out_cap - (size_t)total) total += n;
    }

    /*
     * 透传客户端原始头：Host / X-Forwarded-For 已改写（避免重复），
     * Connection 原值透传（WS 升级依赖 Connection: Upgrade），未自带时补
     * keep-alive；Upgrade / Sec-WebSocket-* / Content-Length / Cookie 等全透传。
     * （旧实现 raw_hdrs 恒传 NULL，这些头全丢，WS/POST 反代不可能成立。）
     */
    int has_conn = 0;
    size_t i = 0;
    while (raw_hdrs && i < raw_hdrs_len) {
        size_t ls = i;
        while (i < raw_hdrs_len && raw_hdrs[i] != '\n') i++;
        size_t le = i;
        if (i < raw_hdrs_len) i++;                        /* 跳过 '\n' */
        if (le > ls && raw_hdrs[le - 1] == '\r') le--;
        size_t llen = le - ls;
        if (llen == 0) continue;                          /* 空行由本函数统一补 */
        size_t nl = 0;
        while (nl < llen && raw_hdrs[ls + nl] != ':') nl++;
        if (nl == 0 || nl >= llen) continue;              /* 无冒号的非法行丢弃 */
        if ((nl == 4 && nl_px_ci_starts(raw_hdrs + ls, nl, "host")) ||
            (nl == 16 && nl_px_ci_starts(raw_hdrs + ls, nl, "x-forwarded-for")) ||
            (nl == 17 && nl_px_ci_starts(raw_hdrs + ls, nl, "transfer-encoding"))) {
            /* 第108轮：TE 头防御性丢弃 —— 引擎不支持 chunked 请求体（入口已
             * 400 拒绝），透传给上游会与本函数重组后的 Content-Length 语义
             * 冲突，形成请求走私面；Host/XFF 同理为本函数改写项。 */
            continue;
        }
        if (nl == 10 && nl_px_ci_starts(raw_hdrs + ls, nl, "connection")) has_conn = 1;
        if ((size_t)total + llen + 2 >= out_cap) break;    /* 头过长：截断 */
        memcpy(out + total, raw_hdrs + ls, llen);
        total += (int)llen;
        out[total++] = '\r';
        out[total++] = '\n';
    }
    if (!has_conn) {
        static const char ka[] = "Connection: keep-alive\r\n";
        size_t kal = sizeof(ka) - 1;
        if ((size_t)total + kal + 2 < out_cap) {
            memcpy(out + total, ka, kal);
            total += (int)kal;
        }
    }
    /* 头部空行终止符：旧实现缺失 → 真实上游一直等请求头结束，请求挂死 */
    if ((size_t)total + 2 > out_cap) return -1;
    out[total++] = '\r';
    out[total++] = '\n';
    return total;
}

/* ---------------- 响应 framing ---------------- */

static void px_parse_headers(nl_px_ctx* c, const char* hdr, int hlen) {
    const char* end = hdr + hlen;
    int status = 0;
    const char* sp = (const char*)memchr(hdr, ' ', (size_t)hlen);
    if (sp && sp + 4 <= end) {
        status = (sp[1] - '0') * 100 + (sp[2] - '0') * 10 + (sp[3] - '0');
    }
    /* 101：协议升级（WS 等）。此后是裸字节双向隧道，不存在 HTTP 消息边界，
     * 不能落入 1xx 的 no_body 判定（否则会关闭客户端并污染连接池）。 */
    if (status == 101) { c->up_parse = NL_PX_UP_TUNNEL; return; }

    int no_body = (c->req_is_head != 0) ||
                  (status >= 100 && status < 200) || status == 204 || status == 304;
    int conn_close = 0;
    long long cl = -1;
    int chunked = 0;

    const char* line = px_memfind(hdr, (size_t)hlen, "\r\n", 2);
    if (line) line += 2; else line = end;
    while (line < end) {
        const char* le = px_memfind(line, (size_t)(end - line), "\r\n", 2);
        if (!le) break;
        size_t ll = (size_t)(le - line);
        if (ll == 0) break;
        if (ll >= 11 && nl_px_ci_starts(line, ll, "connection:")) {
            if (px_ci_has(line + 11, ll - 11, "close")) conn_close = 1;
        } else if (ll >= 15 && nl_px_ci_starts(line, ll, "content-length:")) {
            cl = 0; int got = 0;
            for (size_t k = 15; k < ll; k++) {
                char ch = line[k];
                if (ch >= '0' && ch <= '9') {
                    /* 与 pl_chunk_complete / nl_h2_chunk_complete 同界：无上界时
                     * 恶意上游的超长数字会让 long long 有符号溢出（UB），
                     * 回绕后 up_cl 变小值 → 状态机错位、复用时响应体串位 */
                    if (cl > (1LL << 40)) { cl = -1; conn_close = 1; break; }
                    cl = cl * 10 + (ch - '0'); got = 1;
                }
                else if (got) break;
                else if (ch == ' ' || ch == '\t') continue;
                else break;
            }
        } else if (ll >= 18 && nl_px_ci_starts(line, ll, "transfer-encoding:")) {
            if (px_ci_has(line + 18, ll - 18, "chunked")) chunked = 1;
        }
        line = le + 2;
    }

    if (conn_close) { c->up_parse = NL_PX_UP_EOF; return; }   /* 对端将关闭 */
    if (no_body)    { c->up_parse = NL_PX_UP_DONE; return; }
    if (cl == 0)    { c->up_parse = NL_PX_UP_DONE; return; }
    if (cl > 0) {
        c->up_cl = (int64_t)cl;
        c->up_parse = NL_PX_UP_CL;
        return;
    }
    if (chunked) {
        c->chunk_state = NL_PX_CHUNK_SIZE;
        c->chunk_rem = 0;
        c->up_hlen = 0;
        c->up_parse = NL_PX_UP_CHUNK;
        return;
    }
    /* 无 Content-Length 且非 chunked：body 以 EOF 结束 → 不可复用 */
    c->up_parse = NL_PX_UP_EOF;
}

static void px_parse_chunked(nl_px_ctx* c, const char* data, size_t* ppos, size_t len) {
    size_t pos = *ppos;
    while (pos < len) {
        uint8_t cs = c->chunk_state;
        if (cs == NL_PX_CHUNK_SIZE || cs == NL_PX_CHUNK_TRAILER) {
            char* lb = c->linebuf;
            if (!lb || c->linecap < 4) { c->up_parse = NL_PX_UP_EOF; *ppos = pos; return; }
            int lim = (int)(c->linecap - 1);
            while (pos < len) {
                char ch = data[pos++];
                if (c->up_hlen < lim) lb[c->up_hlen++] = ch;
                else { c->up_parse = NL_PX_UP_EOF; *ppos = pos; return; }
                if (ch == '\n') break;
            }
            if (c->up_hlen > 0 && lb[c->up_hlen - 1] == '\n') {
                int line_len = c->up_hlen;
                while (line_len > 0 && (lb[line_len - 1] == '\n' || lb[line_len - 1] == '\r'))
                    line_len--;
                if (cs == NL_PX_CHUNK_SIZE) {
                    long long sz = 0;
                    int ok = 0;
                    for (int i = 0; i < line_len; i++) {
                        char ch = lb[i];
                        int d;
                        if (ch == ';') break;                  /* chunk 扩展：忽略其后 */
                        else if (ch >= '0' && ch <= '9') d = ch - '0';
                        else if (ch >= 'a' && ch <= 'f') d = ch - 'a' + 10;
                        else if (ch >= 'A' && ch <= 'F') d = ch - 'A' + 10;
                        else if (ch == ' ' || ch == '\t') { if (!ok) continue; else break; }
                        else { c->up_parse = NL_PX_UP_EOF; c->up_hlen = 0; *ppos = pos; return; }
                        /* 与 nl_h2_chunk_complete 同界（1<<40）：16 个 'F' 就能让
                         * long long 有符号溢出（UB），回绕成小值后 chunk_rem 失真，
                         * 状态机错位导致响应体与下一响应串位 */
                        if (sz > (1LL << 40)) {
                            c->up_parse = NL_PX_UP_EOF; c->up_hlen = 0; *ppos = pos; return;
                        }
                        sz = sz * 16 + d;
                        ok = 1;
                    }
                    c->up_hlen = 0;
                    if (sz == 0) { c->chunk_state = NL_PX_CHUNK_TRAILER; }
                    else { c->chunk_rem = sz; c->chunk_state = NL_PX_CHUNK_DATA; }
                } else {
                    c->up_hlen = 0;
                    if (line_len == 0) { c->up_parse = NL_PX_UP_DONE; *ppos = pos; return; }
                }
            }
            continue;
        }
        if (cs == NL_PX_CHUNK_DATA) {
            long long take = (long long)(len - pos);
            if (take > c->chunk_rem) take = c->chunk_rem;
            pos += (size_t)take;
            c->chunk_rem -= take;
            if (c->chunk_rem == 0) { c->chunk_state = NL_PX_CHUNK_CRLF; c->chunk_rem = 2; }
            continue;
        }
        if (cs == NL_PX_CHUNK_CRLF) {
            long long take = (long long)(len - pos);
            if (take > c->chunk_rem) take = c->chunk_rem;
            pos += (size_t)take;
            c->chunk_rem -= take;
            if (c->chunk_rem == 0) c->chunk_state = NL_PX_CHUNK_SIZE;
            continue;
        }
        break;
    }
    *ppos = pos;
}

int nl_px_feed_response(nl_px_ctx* c, const char* data, size_t len) {
    if (!c || !data || len == 0) return c ? c->up_parse : NL_PX_UP_HDR;
    if (!c->linebuf) {
        c->up_parse = NL_PX_UP_EOF;
        return c->up_parse;
    }
    int lim = (int)(c->linecap >= 64 ? c->linecap - 2 : 62);

    size_t pos = 0;
    while (pos < len) {
        uint8_t st = c->up_parse;
        if (st == NL_PX_UP_DONE || st == NL_PX_UP_EOF || st == NL_PX_UP_TUNNEL)
            return st;                                       /* 终态：停止解析 */
        if (st == NL_PX_UP_HDR) {
            char* hb = c->linebuf;
            int found = 0;
            while (pos < len) {
                if (c->up_hlen >= lim) { c->up_parse = NL_PX_UP_EOF; return c->up_parse; }
                char ch = data[pos++];
                hb[c->up_hlen++] = ch;
                if (c->up_hlen >= 4 && hb[c->up_hlen - 4] == '\r' && hb[c->up_hlen - 3] == '\n' &&
                    hb[c->up_hlen - 2] == '\r' && hb[c->up_hlen - 1] == '\n') { found = 1; break; }
            }
            if (found) {
                /* 上游响应状态行（首行 "HTTP/1.x NNN"）：每响应只在头收齐时
                 * 解析一次，供 INFO 档访问日志输出结果码（0=非 HTTP/未解析）。 */
                if (c->resp_status == 0 && c->up_hlen >= 12 &&
                    memcmp(hb, "HTTP/", 5) == 0)
                    c->resp_status = atoi(hb + 9);
                px_parse_headers(c, hb, c->up_hlen);
                c->up_hlen = 0;
            }
            continue;
        }
        if (st == NL_PX_UP_CL) {
            long long rem = c->up_cl;
            long long take = (long long)(len - pos);
            if (take >= rem) { pos += (size_t)rem; c->up_cl = 0; c->up_parse = NL_PX_UP_DONE; }
            else { c->up_cl = rem - take; pos = len; }
            continue;
        }
        if (st == NL_PX_UP_CHUNK) { px_parse_chunked(c, data, &pos, len); continue; }
        return st;
    }
    return c->up_parse;
}

/* ---------------- 路由匹配 ---------------- */

int nl_px_path_match(const char* route_path, const char* req_path) {
    if (!route_path || !req_path) return 0;

    /* 第192轮：RFC 3986 规范化——两侧统一剥 query/fragment、percent-decode、
     * dot-segment 归一（`%2e%2e%2f` ≡ `..`），规范化失败（坏编码 / 越根 /
     * 反斜杠）视为不匹配。两端都可能含特殊字符；常见纯字面路径（无
     * '%' '.' '?' '#' '\'）跳过拷贝，直接比较，热路径零额外开销。 */
    int need = 0;
    for (const char* p = route_path; *p; p++)
        if (*p == '%' || *p == '.' || *p == '?' || *p == '#' || *p == '\\') {
            need = 1; break;
        }
    if (!need)
        for (const char* p = req_path; *p; p++)
            if (*p == '%' || *p == '.' || *p == '?' || *p == '#' || *p == '\\') {
                need = 1; break;
            }

    char rbuf[4096], qbuf[4096];
    const char* r = route_path, *q = req_path;
    if (need) {
        if (nl_uri_normalize(route_path, rbuf, sizeof(rbuf)) != NL_URI_OK) return 0;
        if (nl_uri_normalize(req_path, qbuf, sizeof(qbuf)) != NL_URI_OK) return 0;
        r = rbuf;
        q = qbuf;
    }
    return strcmp(r, q) == 0;
}

/* 第195轮：目录（前缀）路由匹配——与 nl_px_path_match 同源的规范化流程，
 * 仅把"整段相等"放宽为"规范化后 req 以 route_prefix 为前缀"。
 * 对齐 nginx location 前缀匹配语义：纯字节前缀，边界由调用方用尾斜杠控制
 * （/api/ 不匹配 /apifoo，/api 匹配两者）。 */
int nl_px_path_match_prefix(const char* route_prefix, const char* req_path) {
    if (!route_prefix || !req_path || route_prefix[0] == '\0') return 0;

    /* 与 nl_px_path_match 相同的快路径判定：无特殊字符时免规范化拷贝 */
    int need = 0;
    for (const char* p = route_prefix; *p; p++)
        if (*p == '%' || *p == '.' || *p == '?' || *p == '#' || *p == '\\') {
            need = 1; break;
        }
    if (!need)
        for (const char* p = req_path; *p; p++)
            if (*p == '%' || *p == '.' || *p == '?' || *p == '#' || *p == '\\') {
                need = 1; break;
            }

    char rbuf[4096], qbuf[4096];
    const char* r = route_prefix, *q = req_path;
    if (need) {
        if (nl_uri_normalize(route_prefix, rbuf, sizeof(rbuf)) != NL_URI_OK) return 0;
        if (nl_uri_normalize(req_path, qbuf, sizeof(qbuf)) != NL_URI_OK) return 0;
        r = rbuf;
        q = qbuf;
    }

    size_t rlen = strlen(r);
    return strncmp(q, r, rlen) == 0;
}

/* 第195轮：目录转发的上游请求路径改写（nginx proxy_pass URI 拼接语义）。
 *   match_path / is_prefix  命中路由的 path 与是否目录（前缀）路由
 *   up_uri                  上游 URI 部分（如 "/v1/"）；空 → 路径原样透传
 *   req_path                客户端原始请求路径（含 query，字节原样）
 * 规则：up_uri 为空直接透传（等价 nginx `proxy_pass http://backend;`）；
 * 否则剥掉命中前缀（精确路由剥整段）拼接 up_uri，再原样挂回 ?query。
 * 原始 path 不以 match_path 字面开头（规范化差异等边缘情况）时安全回退
 * 原样透传。返回写入字节数（不含 NUL），<0 表示容量不足/参数非法。 */
int nl_px_dir_rewrite(const char* match_path, int is_prefix,
                      const char* up_uri, const char* req_path,
                      char* out, size_t cap) {
    if (!out || cap == 0 || !req_path) return -1;
    if (!up_uri || up_uri[0] == '\0') {
        size_t n = strlen(req_path);
        if (n + 1 > cap) return -1;
        memcpy(out, req_path, n + 1);
        return (int)n;
    }
    if (!match_path) return -1;

    /* 拆 query（fragment 已被上游规范化流程剥掉，此处只认 '?'） */
    const char* q = strchr(req_path, '?');
    size_t plen = q ? (size_t)(q - req_path) : strlen(req_path);

    /* 剥前缀：精确路由剥整段；前缀路由要求字面开头，否则回退透传 */
    size_t mlen = strlen(match_path);
    const char* rest;
    size_t rest_len;
    if (is_prefix) {
        if (plen < mlen || memcmp(req_path, match_path, mlen) != 0) {
            size_t qlen0 = q ? strlen(q) : 0;
            if (plen + qlen0 + 1 > cap) return -1;
            memcpy(out, req_path, plen);
            if (q) memcpy(out + plen, q, qlen0 + 1);
            else out[plen] = '\0';
            return (int)(plen + qlen0);
        }
        rest = req_path + mlen;
        rest_len = plen - mlen;
    } else {
        rest = "";
        rest_len = 0;
    }

    size_t ulen = strlen(up_uri);
    size_t qlen = q ? strlen(q) : 0;
    if (ulen + rest_len + qlen + 1 > cap) return -1;
    memcpy(out, up_uri, ulen);
    memcpy(out + ulen, rest, rest_len);
    if (q) memcpy(out + ulen + rest_len, q, qlen + 1);
    else out[ulen + rest_len] = '\0';
    return (int)(ulen + rest_len + qlen);
}

/* ---------------- 每上游连接的 framing 状态 ---------------- */

void nl_px_upstate_reset(nl_px_upstate* st) {
    if (!st) return;
    st->up_parse = NL_PX_UP_HDR;
    st->chunk_state = NL_PX_CHUNK_SIZE;
    st->req_is_head = 0;
    st->up_cl = 0;
    st->chunk_rem = 0;
    st->up_hlen = 0;
    st->resp_status = 0;
}

int nl_px_upstate_feed(nl_px_upstate* st, char* linebuf, size_t linecap,
                       const char* data, size_t len) {
    if (!st) return NL_PX_UP_HDR;
    if (!data || len == 0) return (int)st->up_parse;
    nl_px_ctx c;
    c.up_parse    = st->up_parse;
    c.chunk_state = st->chunk_state;
    c.req_is_head = st->req_is_head;
    c.up_cl       = st->up_cl;
    c.chunk_rem   = st->chunk_rem;
    c.up_hlen     = st->up_hlen;
    c.resp_status = st->resp_status;   /* 必须拷入：漏拷会读栈垃圾，
                                        * 污染"==0 才解析状态行"的判断 */
    c.linebuf     = linebuf;
    c.linecap     = linecap < 64 ? 64 : linecap;
    nl_px_feed_response(&c, data, len);
    st->up_parse    = c.up_parse;
    st->chunk_state = c.chunk_state;
    st->up_cl       = c.up_cl;
    st->chunk_rem   = c.chunk_rem;
    st->up_hlen     = c.up_hlen;
    st->resp_status = c.resp_status;
    return (int)st->up_parse;
}

/* ---------------- 本地响应头 ----------------
 * 第204轮：Connection 值由 keepalive 参数决定，必须与调用方实际连接行为
 * 一致（复用则 keep-alive，关闭则 close），消除"声称 close 却不关"的空壳。
 */

int nl_px_build_redirect_head(char* out, size_t cap, int code, const char* location,
                              int keepalive) {
    if (!out || cap == 0 || !location) return -1;
    const char* rtext = (code == 301) ? "Moved Permanently" : "Found";
    int n = snprintf(out, cap,
        "HTTP/1.1 %d %s\r\n"
        "Location: %s\r\n"
        "Content-Length: 0\r\n"
        "Connection: %s\r\n\r\n",
        code, rtext, location, keepalive ? "keep-alive" : "close");
    if (n <= 0 || (size_t)n >= cap) return -1;
    return n;
}

int nl_px_build_body_head(char* out, size_t cap, const char* content_type,
                          long long content_len, int chunked, int keepalive) {
    if (!out || cap == 0) return -1;
    const char* ct = (content_type && content_type[0]) ? content_type : "text/plain";
    int n;
    if (chunked) {
        n = snprintf(out, cap,
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: %s\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Connection: %s\r\n\r\n",
            ct, keepalive ? "keep-alive" : "close");
    } else {
        n = snprintf(out, cap,
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: %s\r\n"
            "Content-Length: %lld\r\n"
            "Connection: %s\r\n\r\n",
            ct, content_len, keepalive ? "keep-alive" : "close");
    }
    if (n <= 0 || (size_t)n >= cap) return -1;
    return n;
}

/* ---------------- 第204轮：请求头行查找 / token 判断 ---------------- */

/* 在 [hdrs, hdrs+n) 中按行查找 name（不区分大小写，形如 "name:"）。
 * 找到返回 1 并输出 value 区间（已去掉首尾空白与行尾 \r），否则返回 0。 */
static int px_find_header(const char* hdrs, size_t n, const char* name,
                          const char** vstart, size_t* vlen) {
    if (!hdrs || !name) return 0;
    size_t nlen = strlen(name);
    size_t i = 0;
    while (i < n) {
        size_t ls = i;
        while (i < n && hdrs[i] != '\n') i++;
        size_t le = i;
        if (i < n) i++;                       /* 跳过 \n */
        if (le > ls && hdrs[le - 1] == '\r') le--;
        if (le - ls > nlen && hdrs[ls + nlen] == ':' &&
            nl_px_ci_starts(hdrs + ls, le - ls, name)) {
            size_t v = ls + nlen + 1;
            while (v < le && (hdrs[v] == ' ' || hdrs[v] == '\t')) v++;
            *vstart = hdrs + v;
            *vlen = le - v;
            return 1;
        }
    }
    return 0;
}

/* value 中是否存在逗号分隔的 token（不区分大小写），如 close / keep-alive */
static int px_token_has(const char* v, size_t n, const char* tok) {
    if (!v || !tok) return 0;
    size_t tn = strlen(tok);
    size_t i = 0;
    while (i < n) {
        while (i < n && (v[i] == ' ' || v[i] == '\t' || v[i] == ',')) i++;
        size_t s = i;
        while (i < n && v[i] != ',' && v[i] != ' ' && v[i] != '\t') i++;
        if (i - s == tn) {
            size_t k = 0;
            for (; k < tn; k++) {
                char a = v[s + k];
                if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
                if (a != tok[k]) break;
            }
            if (k == tn) return 1;
        }
    }
    return 0;
}

/* 安全 chunked 解块（第110轮，外部审计高危）：
 * 原 nl_h2_dechunk / pl_dechunk 两份逐字相同实现的十六进制长度解析
 * 无溢出检查——FFFFFFFFFFFFFFFF 使 sz*16+v 回绕，随后 off+sz 检查被
 * off+sz 加法回绕绕过，memcpy 以近 SIZE_MAX 越界读写（ASan 已复现）。
 * 加固三处：①解析循环与 chunk_complete 同阈值 1<<40 上限；②长度
 * 比较改减法形式（先确保 off<=n）；③memcpy 前对输出游标 w 再做
 * 界内双重防线。输出缓冲为 n 字节（解块结果恒 <= 输入）。 */
char* nl_px_dechunk(const char* d, size_t n, size_t* out_len) {
    char* out = (char*)malloc(n ? n : 1);
    if (!out) return NULL;
    size_t off = 0, w = 0;
    for (;;) {
        size_t i = off;
        while (i + 1 < n && !(d[i] == '\r' && d[i + 1] == '\n')) i++;
        if (i + 1 >= n) break;
        unsigned long long sz = 0;
        int any = 0, bad = 0;
        for (size_t k = off; k < i; k++) {
            char c = d[k];
            int v = -1;
            if (c >= '0' && c <= '9') v = c - '0';
            else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
            else break;
            sz = sz * 16 + (unsigned)v;
            any = 1;
            if (sz > (1ull << 40)) { bad = 1; break; }   /* 与 chunk_complete 同阈值 */
        }
        if (bad || !any) break;
        off = i + 2;
        if (sz == 0) break;
        if (off > n || (size_t)sz > n - off) break;      /* 减法比较，防 off+sz 回绕 */
        if (w > n || (size_t)sz > n - w) break;          /* 输出界内双重防线 */
        memcpy(out + w, d + off, (size_t)sz);
        w += (size_t)sz;
        off += (size_t)sz;
        if (off + 2 <= n) off += 2;
    }
    *out_len = w;
    return out;
}

long long nl_px_req_content_length(const char* hdrs, size_t hdrs_len) {
    if (!hdrs) return 0;
    /* A7：行遍历收集全部 Content-Length —— 重复且值不一致 → 非法（RFC 7230
     * §3.3.3），原先只取第一个导致 body 消费错位、状态机等不齐余量而挂起。
     * 第108轮：同遍统计全部 transfer-encoding 头 —— 原先只查第一个 TE 头，
     * "TE: identity" + "TE: chunked" 的第二个被漏过，chunked 残体绕过 A8
     * 拒绝直接进连接状态机（外部压测实测返回 200 而非 400）。任一 TE 含
     * chunked、或 TE 头重复出现（合并语义 RFC 7230 §3.3.3 复杂，保守拒绝
     * 防请求走私）→ 返回 -1（调用方 400 拒绝）。
     * 收紧为"出现任意 Transfer-Encoding 即 -1"——legacy 状态机只按
     * Content-Length 消费请求体，任何 TE（含原实现漏掉的 CL+TE:gzip/identity
     * 同现、单 TE:gzip 无 CL）都意味着 framing 未知：单机直连虽无碍，但置于
     * 不合规反代后是经典请求走私面（前后端对 CL/TE 取舍不一致），对齐引擎
     * 侧拒绝（RFC 7230 §3.3.3：消息含 TE 即不可按 CL 消费）。 */
    long long first = 0;
    int seen = 0;
    int te_count = 0;
    size_t i = 0;
    while (i < hdrs_len) {
        size_t eol = i;
        while (eol < hdrs_len && hdrs[eol] != '\n') eol++;
        size_t line_end = eol;
        if (line_end > i && hdrs[line_end - 1] == '\r') line_end--;
        if (line_end - i >= 18 && hdrs[i + 17] == ':' &&
            nl_px_ci_starts(hdrs + i, line_end - i, "transfer-encoding")) {
            te_count++;
        }
        if (line_end - i >= 15) {   /* "content-length:" 15 字节 */
            const char* name = hdrs + i;
            const char* colon = name + 14;
            int match = 1;
            for (int k = 0; k < 14; k++) {
                char c = name[k];
                if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                if (c != "content-length"[k]) { match = 0; break; }
            }
            if (match && *colon == ':') {
                const char* p = colon + 1;
                while (p < hdrs + line_end && (*p == ' ' || *p == '\t')) p++;
                long long x = 0;
                int any = 0, bad = 0;
                while (p < hdrs + line_end && *p >= '0' && *p <= '9') {
                    if (x > ((long long)1 << 52)) { bad = 1; break; }
                    x = x * 10 + (*p - '0');
                    any = 1;
                    p++;
                }
                /* 尾部残留非空白字符 → 值非法 */
                while (p < hdrs + line_end && (*p == ' ' || *p == '\t')) p++;
                if (bad || !any || p != hdrs + line_end) return -1;
                if (seen && x != first) return -1;   /* A7：重复且不一致 */
                first = x;
                seen = 1;
            }
        }
        i = eol + 1;
    }
    if (te_count > 0) return -1;              /* 任意 TE：legacy 只按 CL 消费，framing 未知 → 400（含原 chunked/重复 TE/CL+TE 同现三规则） */
    return seen ? first : 0;   /* 无 CL 头 → 0；重复一致 → 该值 */
}

int nl_px_req_keepalive(const char* proto, const char* hdrs, size_t hdrs_len) {
    if (!proto || !hdrs) return 0;
    /* chunked / 非法 Content-Length：无法安全消费请求体 → 不复用 */
    if (nl_px_req_content_length(hdrs, hdrs_len) < 0) return 0;
    const char* v;
    size_t vn;
    int conn_close = 0, conn_ka = 0;
    if (px_find_header(hdrs, hdrs_len, "connection", &v, &vn)) {
        conn_close = px_token_has(v, vn, "close");
        conn_ka    = px_token_has(v, vn, "keep-alive");
    }
    if (strcmp(proto, "HTTP/1.1") == 0) return conn_close ? 0 : 1;
    if (strcmp(proto, "HTTP/1.0") == 0) return conn_ka ? 1 : 0;
    return 0;   /* HTTP/2 及未知版本不复用 */
}

/* ---------------- 第211轮：请求头单遍评估 / 头终止符定位 ---------------- */

/* 单次行遍历同时得出 keep-alive 与 Content-Length。此前 pr_parse_dispatch
 * 每请求调 nl_px_req_keepalive（内部完整行扫描：先 CL、再 connection）后又
 * 调 nl_px_req_content_length（第三次完整行扫描），同一请求头被扫 3 遍；
 * 合并为 1 遍，语义与两函数组合结果完全一致：
 *   返回值 = nl_px_req_content_length(hdrs, hdrs_len)
 *   *ka_out = nl_px_req_keepalive(proto, hdrs, hdrs_len)
 * ka_out 可为 NULL（只要 CL 时）。 */
long long nl_px_req_eval(const char* proto, const char* hdrs, size_t hdrs_len,
                         int* ka_out) {
    if (ka_out) *ka_out = 0;
    if (!hdrs) return 0;

    int te_seen = 0;                               /* 全部 transfer-encoding 头计数 */
    int conn_close = 0, conn_ka = 0;                 /* 全部 connection 头统计（任一含 close 即关） */
    long long first = 0;
    int cl_seen = 0, cl_bad = 0;

    size_t i = 0;
    while (i < hdrs_len) {
        size_t ls = i;
        while (i < hdrs_len && hdrs[i] != '\n') i++;
        size_t le = i;
        if (i < hdrs_len) i++;                       /* 跳过 \n */
        if (le > ls && hdrs[le - 1] == '\r') le--;
        size_t llen = le - ls;
        const char* line = hdrs + ls;
        /* 与 px_find_header 同规则：name 后紧跟 ':'，且不区分大小写前缀匹配 */
        if (llen > 17 && line[17] == ':' &&
            nl_px_ci_starts(line, llen, "transfer-encoding")) {
            /* 第108轮：统计全部 TE 头；任一 TE 即判 -1（末尾统一），
             * 不再区分 chunked/重复/同现——legacy 只按 CL 消费。 */
            te_seen++;
        } else if (llen > 10 && line[10] == ':' &&
                   nl_px_ci_starts(line, llen, "connection")) {
            const char* v = line + 11;
            size_t vn = le - (ls + 11);
            while (vn && (*v == ' ' || *v == '\t')) { v++; vn--; }
            if (px_token_has(v, vn, "close")) conn_close = 1;
            if (px_token_has(v, vn, "keep-alive")) conn_ka = 1;
        } else if (llen >= 15 && line[14] == ':' &&
                   nl_px_ci_starts(line, llen, "content-length")) {
            /* 与 nl_px_req_content_length 相同的值解析与 A7 dup 判定 */
            const char* p = line + 15;
            while (p < hdrs + le && (*p == ' ' || *p == '\t')) p++;
            long long x = 0;
            int any = 0;
            while (p < hdrs + le && *p >= '0' && *p <= '9') {
                if (x > ((long long)1 << 52)) { cl_bad = 1; break; }
                x = x * 10 + (*p - '0');
                any = 1;
                p++;
            }
            while (p < hdrs + le && (*p == ' ' || *p == '\t')) p++;
            if (cl_bad || !any || p != hdrs + le) {
                cl_bad = 1;
                break;   /* 非法 CL：结果已是 -1，后续行无需再看 */
            }
            if (cl_seen && x != first) { cl_bad = 1; break; }  /* A7：dup 不一致 */
            first = x;
            cl_seen = 1;
        }
    }

    long long cl = cl_bad ? -1 : (cl_seen ? first : 0);
    /* 任意 TE 头 → -1（与 nl_px_req_content_length 同规则）——legacy
     * 只按 CL 消费，TE 存在即 framing 未知，含原 chunked/重复 TE/CL+TE 同现。 */
    if (te_seen > 0) cl = -1;
    if (ka_out) {
        if (cl < 0 || !proto) *ka_out = 0;
        else if (strcmp(proto, "HTTP/1.1") == 0) *ka_out = conn_close ? 0 : 1;
        else if (strcmp(proto, "HTTP/1.0") == 0) *ka_out = conn_ka ? 1 : 0;
        else *ka_out = 0;
    }
    return cl;
}

/* 定位头块终止符 "\r\n\r\n"（返回匹配起点，未找到返回 NULL）。
 * memchr 跳到候选 '\r'（libc SIMD 加速），替代原逐字节 4 次比较的循环。
 * 界限与原 `i + 3 < len` 一致：最晚检查位置 len-4。 */
const char* nl_px_find_hdr_end(const char* buf, size_t len) {
    if (!buf || len < 4) return NULL;
    const char* p = buf;
    const char* end = buf + len - 3;   /* p+3 必须 < buf+len */
    while (p < end) {
        p = (const char*)memchr(p, '\r', (size_t)(end - p));
        if (!p) return NULL;
        if (p[1] == '\n' && p[2] == '\r' && p[3] == '\n') return p;
        p++;
    }
    return NULL;
}

/* ---------------- 第206轮：WebSocket 进引擎（HTTP/WS 同端口） ---------------- */

int nl_px_ws_upgrade_check(const char* hdrs, size_t hdrs_len) {
    if (!hdrs || hdrs_len == 0) return 0;
    const char* v;
    size_t vn;
    /* Upgrade 头含 token "websocket"（不区分大小写，允许 "WebSocket" 等写法） */
    if (!px_find_header(hdrs, hdrs_len, "upgrade", &v, &vn) ||
        !px_token_has(v, vn, "websocket"))
        return 0;
    /* Connection 头含 token "upgrade"（HTTP/1.1 常见 "Upgrade" 单 token） */
    if (!px_find_header(hdrs, hdrs_len, "connection", &v, &vn) ||
        !px_token_has(v, vn, "upgrade"))
        return 0;
    /* 必须带 Sec-WebSocket-Key（101 构造还要取其值算 Accept，此处只验存在） */
    if (!px_find_header(hdrs, hdrs_len, "sec-websocket-key", &v, &vn) || vn == 0)
        return 0;
    return 1;
}

int nl_px_ws_frame_header(const char* d, size_t n, size_t* out_total,
                          size_t* out_hdr, size_t* out_payload, int* out_op) {
    if (!d || !out_total || !out_hdr || !out_payload || !out_op) return -2;
    if (n < 2) return -1;
    unsigned char b0 = (unsigned char)d[0];
    unsigned char b1 = (unsigned char)d[1];
    int op = b0 & 0x0F;
    if (b0 & 0x70) return -2;                    /* RSV：未协商扩展必须为 0 */
    if (!(b1 & 0x80)) return -2;                 /* 客户端帧必须掩码（RFC 6455 §5.1） */
    if (op != 0 && op != 1 && op != 2 &&
        op != 8 && op != 9 && op != 10) return -2;
    size_t hdr = 2;
    size_t plen = b1 & 0x7F;
    if (plen == 126) {
        if (n < 4) return -1;
        plen = ((size_t)(unsigned char)d[2] << 8) | (unsigned char)d[3];
        hdr = 4;
    } else if (plen == 127) {
        if (n < 10) return -1;
        /* 高 4 字节非零即 >4GB，远超上限：按协议错误处理（也防 32 位回绕） */
        for (int i = 0; i < 4; i++)
            if ((unsigned char)d[2 + i]) return -2;
        plen = 0;
        for (int i = 0; i < 8; i++)
            plen = (plen << 8) | (unsigned char)d[2 + i];
        hdr = 10;
    }
    if ((op & 0x8) && plen > 125) return -2;     /* 控制帧 payload <=125（§5.5） */
    /* 先按 plen 判界再算 total：32 位 size_t 上 plen 可达 0xFFFFFFFF（高 4 字节
     * 为 0 已过检），hdr+4+plen 会回绕成小值通过下面的上限检查，
     * 而 out_payload 仍是 4GB → 调用方按它越界。 */
    if (plen > (size_t)NL_WS_ACC_MAX) return -2;
    size_t total = hdr + 4 + plen;               /* 头 + 掩码 4 + payload */
    if (total > (size_t)NL_WS_ACC_MAX) return -2;
    *out_total = total;
    *out_hdr = hdr;
    *out_payload = plen;
    *out_op = op;
    return 0;
}

/* ---------------- 第206轮去重：三平台重复纯逻辑 ---------------- */

/* method 字符串 → nl_http_method_t。与原三平台 if 链逐字一致
 * （方法区分大小写，未知/NULL → GET）。 */
int nl_px_hdr_span(const char* hdrs, size_t hdrs_len, const char* lname,
                   const char** vs, size_t* vlen) {
    if (!hdrs || !lname || !vs || !vlen) return 0;
    size_t nlen = strlen(lname);
    const char* p = hdrs;
    const char* end = hdrs + hdrs_len;
    while (p < end) {
        const char* nl = (const char*)memchr(p, '\n', (size_t)(end - p));
        size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (llen > 0 && p[llen - 1] == '\r') llen--;
        if (llen > nlen && p[nlen] == ':') {
            size_t i;
            for (i = 0; i < nlen; i++) {          /* 前缀大小写不敏感比较 */
                char c = p[i];
                if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                if (c != lname[i]) break;
            }
            if (i == nlen) {
                const char* v = p + nlen + 1;
                size_t vl = llen - nlen - 1;
                while (vl > 0 && (*v == ' ' || *v == '\t')) { v++; vl--; }
                while (vl > 0 && (v[vl - 1] == ' ' || v[vl - 1] == '\t')) vl--;
                *vs = v;
                *vlen = vl;
                return 1;
            }
        }
        p = nl ? nl + 1 : end;
    }
    return 0;
}

int nl_px_parse_method(const char* method_str) {
    if (method_str && strcmp(method_str, "POST") == 0)   return NL_METHOD_POST;
    if (method_str && strcmp(method_str, "PUT") == 0)    return NL_METHOD_PUT;
    if (method_str && strcmp(method_str, "DELETE") == 0) return NL_METHOD_DELETE;
    if (method_str && strcmp(method_str, "PATCH") == 0)  return NL_METHOD_PATCH;
    if (method_str && strcmp(method_str, "HEAD") == 0)   return NL_METHOD_HEAD;
    if (method_str && strcmp(method_str, "OPTIONS") == 0) return NL_METHOD_OPTIONS;
    if (method_str && strcmp(method_str, "TRACE") == 0)  return NL_METHOD_TRACE;
    if (method_str && strcmp(method_str, "CONNECT") == 0) return NL_METHOD_CONNECT;
    if (method_str && strcmp(method_str, "GET") == 0)    return NL_METHOD_GET;
    /* 未知方法返回 UNKNOWN（-1）而非默认 GET——REST/路由分发据此
     * 不命中 GET 路由；各调用方按自身语义显式决定回退 */
    return NL_METHOD_UNKNOWN;
}

/* nl_http_method_t → 方法名（日志用；未知值返回 "UNKNOWN"）。 */
const char* nl_px_method_name(int method) {
    switch (method) {
        case NL_METHOD_GET:     return "GET";
        case NL_METHOD_POST:    return "POST";
        case NL_METHOD_PUT:     return "PUT";
        case NL_METHOD_DELETE:  return "DELETE";
        case NL_METHOD_PATCH:   return "PATCH";
        case NL_METHOD_HEAD:    return "HEAD";
        case NL_METHOD_OPTIONS: return "OPTIONS";
        case NL_METHOD_TRACE:   return "TRACE";
        case NL_METHOD_CONNECT: return "CONNECT";
        default:                return "UNKNOWN";
    }
}

/* TRACE 回显响应头（200 + message/http，RFC 9110 §9.3.1）。 */
int nl_px_trace_header(char* out, size_t cap, int ka, int raw_len) {
    if (!out || cap < 64 || raw_len < 0) return -1;
    int n = snprintf(out, cap,
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: message/http\r\n"
        "Content-Length: %d\r\n"
        "Connection: %s\r\n"
        "\r\n",
        raw_len, ka ? "keep-alive" : "close");
    if (n <= 0 || (size_t)n >= cap) return -1;
    return n;
}

/* CONNECT 白名单登记（锁内主体，平台层加锁后调用）。 */
int nl_px_connect_allow_add(char (*allow_host)[256], int* allow_port, int* cnt,
                            int max, const char* host, int port) {
    if (!allow_host || !allow_port || !cnt || !host || !host[0]) return -1;
    if (*cnt >= max) return -1;   /* 固定上限：不扩容、不 malloc */
    int i = *cnt;
    snprintf(allow_host[i], 256, "%s", host);
    allow_port[i] = port;
    *cnt = i + 1;
    return 0;
}

/* CONNECT 白名单匹配：host 不区分大小写（ASCII 折叠），port=0 任意端口。 */
int nl_px_connect_allowed(char (*allow_host)[256], int* allow_port, int cnt,
                          const char* thost, int tport) {
    if (!allow_host || !allow_port || !thost) return 0;
    for (int i = 0; i < cnt; i++) {
        if (allow_port[i] != 0 && allow_port[i] != tport) continue;
        const char* a = allow_host[i];
        const char* b = thost;
        for (; *a && *b; a++, b++) {
            char ca = *a, cb = *b;
            if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
            if (ca != cb) break;
        }
        if (*a == '\0' && *b == '\0') return 1;
    }
    return 0;
}

/* ---------------- https 扩展契约 ---------------- */

/* 一次探测后表内容不可变；状态用 release/acquire 发布，热路径免锁复制。 */
static int g_tls_state = 0;                 /* 0=未探测, 1=满足, -1=不满足 */
static nl_px_tls_api g_tls_api;
static char g_tls_missing[192];
/* 并发探测保护：多个 TLS 隧道线程可能同时首次调用（此前无锁，
 * 一方 memset g_tls_api 时另一方会复制到半初始化函数表，导致偶发 502）。 */
static int g_tls_probe_lock = 0;

static void px_tls_probe_lock(void) {
    while (__atomic_exchange_n(&g_tls_probe_lock, 1, __ATOMIC_ACQUIRE)) {
        /* spin (探测只发生一次，持锁时间极短) */
    }
}

static void px_tls_probe_unlock(void) {
    __atomic_store_n(&g_tls_probe_lock, 0, __ATOMIC_RELEASE);
}

static void* px_ext_fn(const char* name) {
    return nl_extension_get_func_by_id("https", name);
}

int nl_px_tls_contract_get(nl_px_tls_api* api) {
    int state = __atomic_load_n(&g_tls_state, __ATOMIC_ACQUIRE);
    if (state == 1) {
        if (api) *api = g_tls_api;
        return 1;
    }
    if (state < 0) {
        if (api) memset(api, 0, sizeof(*api));
        return 0;
    }
    px_tls_probe_lock();
    state = __atomic_load_n(&g_tls_state, __ATOMIC_ACQUIRE);
    if (state == 0) {
        /* 宿主可能只调了 web API（nl_web_create/start）而未调 nl_modules_init，
         * 扩展从未加载 → 契约必然失败、HTTPS 上游恒 502。首次探测前先做一次
         * 幂等自动加载（重复注册有去重，dlopen 同库返回同句柄），加载失败
         * 则维持原语义：按未加载报缺能力。 */
        if (!nl_extension_is_loaded("https")) (void)nl_extension_auto_load();
        memset(&g_tls_api, 0, sizeof(g_tls_api));
        /* ISO C 禁止 void*→函数指针直接强转（-Wpedantic）：经 union 转换
         * （GCC/Clang 实现定义行为，无告警） */
#define PX_TLS_BIND(slot, name) do { \
            union { void* v; __typeof__(g_tls_api.slot) f; } u; \
            u.v = px_ext_fn(name); g_tls_api.slot = u.f; } while (0)
        PX_TLS_BIND(conn_wrap, "nlh_tls_conn_wrap");
        PX_TLS_BIND(conn_wrap_nb, "nlh_tls_conn_wrap_nb");
        PX_TLS_BIND(conn_handshake, "nlh_tls_conn_handshake");
        PX_TLS_BIND(conn_alpn, "nlh_tls_conn_alpn");
        PX_TLS_BIND(conn_read,  "nlh_tls_conn_read");
        PX_TLS_BIND(conn_write, "nlh_tls_conn_write");
        PX_TLS_BIND(conn_free,  "nlh_tls_conn_free");
        PX_TLS_BIND(handshake,  "nl_tls_handshake");
#undef PX_TLS_BIND
        if (g_tls_api.conn_wrap && g_tls_api.conn_read &&
            g_tls_api.conn_write && g_tls_api.conn_free) {
            g_tls_api.version = NL_PX_TLS_CONTRACT_VERSION;
            g_tls_api.client_impl = 1;
            __atomic_store_n(&g_tls_state, 1, __ATOMIC_RELEASE);
        } else {
            const char* miss = !g_tls_api.conn_wrap  ? "nlh_tls_conn_wrap" :
                               !g_tls_api.conn_read  ? "nlh_tls_conn_read" :
                               !g_tls_api.conn_write ? "nlh_tls_conn_write" :
                                                       "nlh_tls_conn_free";
            snprintf(g_tls_missing, sizeof(g_tls_missing),
                     "https 扩展未满足必需能力契约：缺少 %s（反代 HTTPS 上游需要完整的 TLS 会话读写能力）",
                     miss);
            __atomic_store_n(&g_tls_state, -1, __ATOMIC_RELEASE);
        }
        state = __atomic_load_n(&g_tls_state, __ATOMIC_ACQUIRE);
    }
    if (state == 1) {
        if (api) *api = g_tls_api;
        px_tls_probe_unlock();
        return 1;
    }
    if (api) memset(api, 0, sizeof(*api));
    px_tls_probe_unlock();
    return 0;
}

const char* nl_px_tls_contract_missing(void) {
    nl_px_tls_api tmp;
    (void)nl_px_tls_contract_get(&tmp);   /* 强制完成一次性探测并同步状态 */
    return __atomic_load_n(&g_tls_state, __ATOMIC_ACQUIRE) == 1 ? "" : g_tls_missing;
}

int nl_px_ring_capacity_from_cpus(int ncpu) {
    if (ncpu < 1) ncpu = 1;
    int cap = ncpu * 64;
    if (cap > 4096) cap = 4096;
    if (cap < 64) cap = 64;
    return cap;
}

int nl_px_connect_timeout(const char* host, int port, int timeout_sec) {
#if defined(_WIN32)
    (void)host; (void)port; (void)timeout_sec;
    return -1;   /* Windows 平台保留 SOCKET 专用实现（netleaf_windows.c） */
#else
    if (!host || !host[0] || port <= 0 || port > 65535) return -1;
    if (timeout_sec <= 0) timeout_sec = 5;
    char portbuf[16];
    snprintf(portbuf, sizeof(portbuf), "%d", port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    if (getaddrinfo(host, portbuf, &hints, &res) != 0 || !res) return -1;
    /* 第134轮：非阻塞 connect + poll 限时（阻塞 connect 不受收发超时约束）。
     * 各候选地址共享同一超时预算；成功后恢复阻塞并保留收发超时，调用方
     * 后续读写语义不变。 */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t deadline = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000
                     + (int64_t)timeout_sec * 1000;
    int fd = -1;
    for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
        if ((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 >= deadline) break;
        int s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s < 0) continue;
        int fl = fcntl(s, F_GETFL, 0);
        if (fl < 0 || fcntl(s, F_SETFL, fl | O_NONBLOCK) < 0) { close(s); continue; }
        int ok = 0;
        if (connect(s, ai->ai_addr, ai->ai_addrlen) == 0) {
            ok = 1;
        } else if (errno == EINPROGRESS) {
            clock_gettime(CLOCK_MONOTONIC, &ts);
            int64_t left = deadline
                         - ((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
            if (left > 0) {
                int pr = nl_px_wait_fd(s, NL_PX_WANT_WRITE, left > INT_MAX ? INT_MAX : (int)left);
                if (pr > 0) {
                    int err = 0;
                    socklen_t el = sizeof(err);
                    if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0)
                        ok = 1;
                }
            }
        }
        if (ok) {
            if (fcntl(s, F_SETFL, fl & ~O_NONBLOCK) < 0) { close(s); continue; }
            struct timeval tv;
            tv.tv_sec = timeout_sec;
            tv.tv_usec = 0;
            if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
                setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
                close(s);
                continue;
            }
            fd = s;
            break;
        }
        close(s);
    }
    freeaddrinfo(res);
    return fd;
#endif
}

void nl_px_acc_slot_begin(char** slot, int* st, const char* method, const char* path) {
    if (!slot) return;
    free(*slot);
    *slot = NULL;
    size_t pl = path ? strlen(path) : 1;
    size_t ml = method ? strlen(method) : 1;
    char* line = (char*)malloc(pl + ml + 2);
    if (!line) return;
    memcpy(line, path ? path : "?", pl);
    line[pl] = ' ';
    memcpy(line + pl + 1, method ? method : "?", ml);
    line[pl + 1 + ml] = '\0';
    *slot = line;
    if (st) *st = 0;
}

void nl_px_acc_slot_status(char** slot, int* st, int status) {
    if (slot && *slot && st) *st = status;
}

char* nl_px_acc_slot_take(char** slot, int* st, int* out_status) {
    if (out_status) *out_status = 0;
    if (!slot || !*slot) return NULL;
    char* line = *slot;
    *slot = NULL;
    if (out_status) *out_status = st ? *st : 0;
    if (st) *st = 0;
    return line;
}
