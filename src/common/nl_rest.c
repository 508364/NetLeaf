/*
 * nl_rest.c - REST 风格路由与请求/响应辅助实现（平台无关）
 *
 * 匹配规则：按 '/' 分段比较。":name" 捕获单段；"*" 匹配尾部全部
 * （存为参数 "*"）；其余段精确相等。方法为 NL_REST_ANY 或相等才算命中。
 * path 命中但方法不符时 serve() 生成 405（Allow 列出该 path 注册的方法）。
 */
#include "nl_rest.h"
#include "nl_proxy_core.h"   /* nl_px_parse_request_line / nl_px_parse_method / nl_px_req_content_length */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void nl_rest_set_access(nl_rest_router_t* r, nl_access_t* acc) {
    if (r) r->access = acc;      /* 不接管所有权，调用方负责销毁 */
}

/* 本地内存查找（避免 memmem 非标准；同 nl_proxy_core 的 px_memfind 思路） */
static const char* rest_memfind(const char* s, size_t n, const char* needle, size_t nl) {
    if (nl == 0) return s;
    if (!s || n < nl) return NULL;
    for (size_t i = 0; i + nl <= n; i++)
        if (s[i] == needle[0] && memcmp(s + i, needle, nl) == 0) return s + i;
    return NULL;
}

/* ---------------- 路由器 ---------------- */

nl_rest_router_t* nl_rest_router_create(void) {
    nl_rest_router_t* r = (nl_rest_router_t*)calloc(1, sizeof(*r));
    return r;
}

void nl_rest_router_destroy(nl_rest_router_t* r) {
    if (!r) return;
    nl_rest_route_t* it = r->head;
    while (it) {
        nl_rest_route_t* next = it->next;
        free(it);
        it = next;
    }
    free(r);
}

nl_status_t nl_rest_add(nl_rest_router_t* r, int method,
                        const char* pattern,
                        nl_rest_handler_t handler, void* userdata) {
    if (!r || !pattern || !pattern[0] || pattern[0] != '/' || !handler)
        return NL_ERROR;
    nl_rest_route_t* route = (nl_rest_route_t*)calloc(1, sizeof(*route));
    if (!route) return NL_ERROR;
    snprintf(route->pattern, sizeof(route->pattern), "%s", pattern);
    route->method = method;
    route->handler = handler;
    route->userdata = userdata;
    /* 尾插：注册顺序即同分匹配的优先级 */
    if (!r->head) {
        r->head = route;
    } else {
        nl_rest_route_t* it = r->head;
        while (it->next) it = it->next;
        it->next = route;
    }
    r->count++;
    return NL_OK;
}

/* ---------------- 路径模板匹配 ----------------
 * 逐段比较；:name 捕获、* 通配尾部。捕获写入 req->param_*。 */
static int rest_match_pattern(const char* pat, const char* path, nl_rest_req_t* req) {
    const char* p = pat;
    const char* q = path;
    req->param_count = 0;
    while (*p || *q) {
        while (*p == '/') p++;
        while (*q == '/') q++;
        if (!*p && !*q) return 1;
        if (!*p || !*q) return 0;                 /* 段数不等 */
        const char* pe = strchr(p, '/');
        size_t plen = pe ? (size_t)(pe - p) : strlen(p);
        const char* qe = strchr(q, '/');
        size_t qlen = qe ? (size_t)(qe - q) : strlen(q);

        if (plen == 1 && p[0] == '*') {
            /* 尾部通配：剩余全部路径存为 "*" 参数 */
            if (req->param_count < NL_REST_MAX_PARAMS) {
                snprintf(req->param_name[req->param_count], NL_REST_MAX_NAME, "*");
                snprintf(req->param_val[req->param_count], NL_REST_MAX_VAL, "%s", q);
            }
            req->param_count++;
            return 1;
        }
        if (p[0] == ':' && plen > 1) {
            if (qlen >= NL_REST_MAX_VAL) return 0;
            if (req->param_count < NL_REST_MAX_PARAMS) {
                size_t nlen = plen - 1;
                if (nlen >= NL_REST_MAX_NAME) nlen = NL_REST_MAX_NAME - 1;
                memcpy(req->param_name[req->param_count], p + 1, nlen);
                req->param_name[req->param_count][nlen] = '\0';
                memcpy(req->param_val[req->param_count], q, qlen);
                req->param_val[req->param_count][qlen] = '\0';
            }
            req->param_count++;
        } else {
            if (plen != qlen || memcmp(p, q, plen) != 0) return 0;
        }
        p = pe ? pe : p + plen;
        q = qe ? qe : q + qlen;
    }
    return 1;
}

/* ---------------- 请求上下文读取 ---------------- */

const char* nl_rest_param(const nl_rest_req_t* req, const char* name) {
    if (!req || !name) return NULL;
    for (int i = 0; i < req->param_count && i < NL_REST_MAX_PARAMS; i++)
        if (strcmp(req->param_name[i], name) == 0) return req->param_val[i];
    return NULL;
}

/* 从预解析的 query 键值表取值（serve 分发前已解析，最多 NL_REST_MAX_QUERIES 对） */
const char* nl_rest_query(nl_rest_req_t* req, const char* key) {
    if (!req || !key) return NULL;
    for (int i = 0; i < req->query_count && i < NL_REST_MAX_QUERIES; i++)
        if (strcmp(req->query_key[i], key) == 0) return req->query_val[i];
    return NULL;
}

/* 头区（"Name: value\r\n..."）按名字取值（大小写不敏感）；
 * 值去首尾空白后拷入 req->hscratch 返回。 */
const char* nl_rest_header(nl_rest_req_t* req, const char* name) {
    if (!req || !name || !req->hdrs || req->hdrs_len == 0) return NULL;
    char lname[NL_REST_MAX_NAME];
    size_t nlen = strlen(name);
    if (nlen >= sizeof(lname)) return NULL;
    for (size_t i = 0; i < nlen; i++) {          /* nl_px_ci_starts 的 prefix 须小写 */
        char c = name[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        lname[i] = c;
    }
    lname[nlen] = '\0';
    const char* p = req->hdrs;
    const char* end = req->hdrs + req->hdrs_len;
    while (p < end) {
        const char* nl = (const char*)memchr(p, '\n', (size_t)(end - p));
        size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (llen > 0 && p[llen - 1] == '\r') llen--;
        if (llen > nlen && p[nlen] == ':' &&
            nl_px_ci_starts(p, nlen, lname)) {
            const char* v = p + nlen + 1;
            size_t vlen = llen - nlen - 1;
            while (vlen > 0 && (*v == ' ' || *v == '\t')) { v++; vlen--; }
            while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) vlen--;
            if (vlen >= NL_REST_MAX_VAL) vlen = NL_REST_MAX_VAL - 1;
            memcpy(req->hscratch, v, vlen);
            req->hscratch[vlen] = '\0';
            return req->hscratch;
        }
        p = nl ? nl + 1 : end;
    }
    return NULL;
}

/* ---------------- 响应辅助 ---------------- */

void nl_rest_resp_status(nl_rest_resp_t* resp, int status) {
    if (resp) resp->status = status;
}

void nl_rest_resp_header(nl_rest_resp_t* resp, const char* name, const char* value) {
    if (!resp || !name || !value) return;
    size_t used = strlen(resp->headers);
    if (used + strlen(name) + strlen(value) + 4 >= sizeof(resp->headers)) return;
    snprintf(resp->headers + used, sizeof(resp->headers) - used,
             "%s: %s\r\n", name, value);
}

static void rest_set_body(nl_rest_resp_t* resp, const char* data, size_t len,
                          const char* ctype) {
    if (!resp) return;
    free(resp->body);
    resp->body = NULL;
    resp->body_len = 0;
    if (data && len > 0) {
        resp->body = (char*)malloc(len);
        if (resp->body) {
            memcpy(resp->body, data, len);
            resp->body_len = len;
        }
    }
    if (ctype) snprintf(resp->content_type, sizeof(resp->content_type), "%s", ctype);
}

void nl_rest_resp_text(nl_rest_resp_t* resp, const char* text) {
    rest_set_body(resp, text, text ? strlen(text) : 0, "text/plain; charset=utf-8");
}

void nl_rest_resp_json(nl_rest_resp_t* resp, const char* json_str) {
    rest_set_body(resp, json_str, json_str ? strlen(json_str) : 0,
                  "application/json; charset=utf-8");
}

void nl_rest_resp_json_obj(nl_rest_resp_t* resp, void* nl_json_obj) {
    if (!resp) return;
    if (!nl_json_obj) {
        rest_set_body(resp, "null", 4, "application/json; charset=utf-8");
        return;
    }
    char* s = nl_json_stringify(nl_json_obj, 0);
    rest_set_body(resp, s, s ? strlen(s) : 0, "application/json; charset=utf-8");
    free(s);
}

void nl_rest_resp_html(nl_rest_resp_t* resp, const char* html) {
    rest_set_body(resp, html, html ? strlen(html) : 0, "text/html; charset=utf-8");
}

/* ---------------- 响应组装 ---------------- */

static const char* rest_status_text(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 422: return "Unprocessable Content";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        default:  return "Unknown";
    }
}

static void rest_build(nl_rest_resp_t* resp, int head_request,
                       char** out, size_t* out_len) {
    if (resp->status == 204 || resp->body_len == 0) {
        if (resp->status == 204) { free(resp->body); resp->body = NULL; resp->body_len = 0; }
    }
    size_t blen = head_request ? 0 : resp->body_len;   /* HEAD：不带 body，CL 保留原值 */
    char head[1024];
    int hn = snprintf(head, sizeof(head),
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Length: %zu\r\n"
                      "%s"
                      "\r\n",
                      resp->status, rest_status_text(resp->status),
                      resp->content_type, resp->body_len, resp->headers);
    if (hn < 0) hn = 0;
    if ((size_t)hn >= sizeof(head)) hn = (int)sizeof(head) - 1;

    size_t total = (size_t)hn + blen;
    char* buf = (char*)malloc(total ? total : 1);
    if (buf) {
        memcpy(buf, head, (size_t)hn);
        if (blen > 0) memcpy(buf + hn, resp->body, blen);
    }
    free(resp->body);
    resp->body = NULL;
    resp->body_len = 0;
    *out = buf;
    *out_len = buf ? total : 0;
}

/* ---------------- 一站式 serve ---------------- */

int nl_rest_serve(nl_rest_router_t* r, const char* raw, size_t raw_len,
                  char** out, size_t* out_len) {
    return nl_rest_serve_from(r, raw, raw_len, -1, out, out_len);
}

int nl_rest_serve_from(nl_rest_router_t* r, const char* raw, size_t raw_len,
                       intptr_t peer_fd, char** out, size_t* out_len) {
    if (!r || !out || !out_len) return NL_REST_BAD;
    *out = NULL;
    *out_len = 0;
    if (!raw || raw_len < 4 || r->count == 0) return NL_REST_NOMATCH;

    /* 首行：METHOD SP PATH SP VERSION（拷贝到本地，path 可就地切 query） */
    const char* line_end = memchr(raw, '\n', raw_len);
    if (!line_end || line_end == raw) return NL_REST_BAD;
    char mstr[16], path[1024], ver[32];
    if (nl_px_parse_request_line(raw, (size_t)(line_end - raw),
                                 mstr, sizeof(mstr),
                                 path, sizeof(path),
                                 ver, sizeof(ver)) != 0)
        return NL_REST_BAD;
    int method = nl_px_parse_method(mstr);

    /* 头区定位：从首行之后（hdrs）开始，绝不能回溯到首行内的 \r\n——
     * 无头请求 "…HTTP/1.1\r\n\r\n" 的 "\r\n\r\n" 会从首行尾 \r 匹配，
     * hend 落在 hdrs 之前会让 hdrs_len 下溢成巨大值（segfault）。 */
    const char* hdrs = line_end + 1;
    size_t avail = raw_len - (size_t)(hdrs - raw);
    const char* hend = NULL;
    size_t hsep = 0;
    if (avail >= 2 && hdrs[0] == '\r' && hdrs[1] == '\n') {
        hend = hdrs; hsep = 2;                       /* 无头：hdrs 处即空行 */
    } else if (avail >= 1 && hdrs[0] == '\n') {
        hend = hdrs; hsep = 1;                       /* 无头（LF-only） */
    } else {
        hend = rest_memfind(hdrs, avail, "\r\n\r\n", 4);
        hsep = 4;
        if (!hend) {
            hend = rest_memfind(hdrs, avail, "\n\n", 2);
            hsep = 2;
        }
        if (!hend) return NL_REST_BAD;               /* 头未收齐/格式坏 */
    }
    size_t hdrs_len = (size_t)(hend - hdrs);

    /* query 分离（path 为本地拷贝，可写） */
    char* qmark = strchr(path, '?');
    const char* query = "";
    if (qmark) {
        *qmark = '\0';
        query = qmark + 1;
    }

    /* body：按 Content-Length 收齐才执行 handler——未收齐（TCP 分段/单次
     * recv 模型）返回 INCOMPLETE，杜绝静默缩短 body 交(handler)处理 */
    long long cl = nl_px_req_content_length(hdrs, hdrs_len);
    if (cl < 0) return NL_REST_BAD;
    const char* body = hend + hsep;
    size_t body_avail = raw_len - (size_t)(body - raw);
    if ((size_t)cl > body_avail) return NL_REST_INCOMPLETE;
    size_t body_size = (size_t)cl;

    nl_rest_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = method;
    req.method_str = mstr;
    req.path = path;
    req.query = query;
    req.hdrs = hdrs;
    req.hdrs_len = hdrs_len;
    req.body = body;
    req.body_size = body_size;

    /* query 预解析（最多 NL_REST_MAX_QUERIES 对） */
    {
        const char* p = query;
        while (*p && req.query_count < NL_REST_MAX_QUERIES) {
            const char* amp = strchr(p, '&');
            size_t seglen = amp ? (size_t)(amp - p) : strlen(p);
            const char* eq = (const char*)memchr(p, '=', seglen);
            size_t real_klen = eq ? (size_t)(eq - p) : seglen;  /* 真实键长（截断前） */
            size_t klen = real_klen;
            if (klen >= NL_REST_MAX_NAME) klen = NL_REST_MAX_NAME - 1;
            memcpy(req.query_key[req.query_count], p, klen);
            req.query_key[req.query_count][klen] = '\0';
            if (eq) {
                /* 值长度必须用真实键长算——键名截断后再减会放大 vlen，
                 * memcpy 越过段尾读到相邻内存（越界读 + 串值） */
                size_t vlen = seglen - real_klen - 1;
                if (vlen >= NL_REST_MAX_VAL) vlen = NL_REST_MAX_VAL - 1;
                memcpy(req.query_val[req.query_count], eq + 1, vlen);
                req.query_val[req.query_count][vlen] = '\0';
            }
            req.query_count++;
            if (!amp) break;
            p = amp + 1;
        }
    }

    /* 路由匹配：方法+路径同时命中 -> 执行；仅 path 命中 -> 记录方法集。
     * 访问控制在首次路径命中时判定一次（405 探测同样受保护）：
     * 拒绝 -> 401/403 响应 DONE；放行 -> 继续原分发。 */
    nl_rest_route_t* path_hit = NULL;
    int allow_mask = 0;
    int acc_done = 0, acc_st = 0;
    char acc_xh[192];
    acc_xh[0] = '\0';
    for (nl_rest_route_t* it = r->head; it; it = it->next) {
        if (!rest_match_pattern(it->pattern, path, &req)) continue;
        if (r->access && !acc_done) {
            acc_done = 1;
            char pip[64];
            pip[0] = '\0';
            /* 仅 IP 名单需要来源（省 getpeername syscall；纯凭据零开销） */
            if (peer_fd >= 0 && nl_access_needs_peer(r->access))
                nl_access_peer_ip(peer_fd, pip, sizeof(pip));
            acc_st = nl_access_check(r->access, pip[0] ? pip : NULL,
                                     raw, raw_len, acc_xh, sizeof(acc_xh));
            if (acc_st) break;                 /* 拒绝：结束匹配 */
        }
        if (it->method == NL_REST_ANY || it->method == method) {
            nl_rest_resp_t resp;
            memset(&resp, 0, sizeof(resp));
            resp.status = 200;
            snprintf(resp.content_type, sizeof(resp.content_type),
                     "application/json; charset=utf-8");
            it->handler(&req, &resp, it->userdata);
            rest_build(&resp, method == NL_METHOD_HEAD, out, out_len);
            return NL_REST_DONE;
        }
        if (!path_hit) path_hit = it;
        if (it->method >= 0 && it->method < 32)
            allow_mask |= (1 << it->method);
    }

    if (acc_st) {
        /* 访问控制拒绝：统一构造 401/403（HEAD 按 RFC 去 body、保留 CL） */
        if (nl_access_deny_response(acc_st, acc_xh, out, out_len) != NL_OK)
            return NL_REST_BAD;
        if (method == NL_METHOD_HEAD && *out && *out_len > 0) {
            const char* he = rest_memfind(*out, *out_len, "\r\n\r\n", 4);
            if (he) *out_len = (size_t)(he - *out) + 4;
        }
        return NL_REST_DONE;
    }

    if (path_hit) {
        /* path 命中、方法不符 -> 405 + Allow 头（RFC 9110 §15.5.6） */
        nl_rest_resp_t resp;
        memset(&resp, 0, sizeof(resp));
        resp.status = 405;
        snprintf(resp.content_type, sizeof(resp.content_type),
                 "application/json; charset=utf-8");
        char allow[64] = "";
        size_t used = 0;
        for (int m = 0; m < 32; m++) {
            if (allow_mask & (1 << m)) {
                const char* nm = nl_px_method_name(m);
                int n = snprintf(allow + used, sizeof(allow) - used, "%s%s",
                                 used ? ", " : "", nm);
                if (n > 0) used += (size_t)n;
                if (used >= sizeof(allow)) break;
            }
        }
        if (allow[0]) nl_rest_resp_header(&resp, "Allow", allow);
        nl_rest_resp_json(&resp, "{\"error\":\"method not allowed\"}");
        rest_build(&resp, method == NL_METHOD_HEAD, out, out_len);
        return NL_REST_DONE;
    }
    return NL_REST_NOMATCH;
}
