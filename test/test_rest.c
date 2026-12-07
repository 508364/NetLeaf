/*
 * test_rest.c - REST 路由核心逻辑单测（平台无关）
 * 覆盖：精确/参数/通配匹配、方法分发、405+Allow、query/header 读取、
 * 响应状态码与正文、无匹配回退。
 */
#include "nl_rest.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks = 0, fails = 0;
#define CHECK(cond, msg) do { \
    checks++; \
    if (!(cond)) { fails++; printf("FAIL: %s (line %d)\n", msg, __LINE__); } \
} while (0)

/* ---- 测试 handler ---- */

static void h_get_item(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)ud;
    const char* id = nl_rest_param(req, "id");
    const char* lang = nl_rest_header((nl_rest_req_t*)req, "Accept-Language");
    char buf[256];
    snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"lang\":\"%s\"}",
             id ? id : "-", lang ? lang : "-");
    nl_rest_resp_status(resp, 200);
    nl_rest_resp_json(resp, buf);
}

static void h_post_item(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)ud;
    char buf[512];
    snprintf(buf, sizeof(buf), "{\"received\":%zu,\"body\":\"%.*s\"}",
             req->body_size, (int)req->body_size, req->body ? req->body : "");
    nl_rest_resp_status(resp, 201);
    nl_rest_resp_json(resp, buf);
    nl_rest_resp_header(resp, "X-REST", "1");
}

static void h_query(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)ud;
    const char* page = nl_rest_query((nl_rest_req_t*)req, "page");
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"page\":\"%s\"}", page ? page : "-");
    nl_rest_resp_json(resp, buf);
}

static void h_any(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)req; (void)ud;
    nl_rest_resp_text(resp, "any-method");
}

/* 回显第一对 query 的值（长键名截断场景的越界读回归检测） */
static void h_qecho(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)ud;
    char buf[320];
    const char* val = NULL;
    if (req->query_count > 0) val = req->query_val[0];
    snprintf(buf, sizeof(buf), "{\"v\":\"%s\"}", val ? val : "-");
    nl_rest_resp_json(resp, buf);
}

static void h_files(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)ud;
    const char* rest = nl_rest_param(req, "*");
    char buf[256];
    snprintf(buf, sizeof(buf), "{\"rest\":\"%s\"}", rest ? rest : "-");
    nl_rest_resp_json(resp, buf);
}

static const char* find_header_block(const char* resp) {
    const char* p = strstr(resp, "\r\n\r\n");
    return p ? p + 4 : NULL;
}

int main(void) {
    nl_rest_router_t* r = nl_rest_router_create();
    CHECK(r != NULL, "router create");

    CHECK(nl_rest_add(r, NL_METHOD_GET, "/items/:id", h_get_item, NULL) == NL_OK,
          "add param route");
    CHECK(nl_rest_add(r, NL_METHOD_POST, "/items/:id", h_post_item, NULL) == NL_OK,
          "add POST same pattern");
    CHECK(nl_rest_add(r, NL_METHOD_GET, "/query", h_query, NULL) == NL_OK, "add query route");
    CHECK(nl_rest_add(r, NL_METHOD_GET, "/qecho", h_qecho, NULL) == NL_OK, "add qecho route");
    CHECK(nl_rest_add(r, NL_REST_ANY, "/any", h_any, NULL) == NL_OK, "add ANY route");
    CHECK(nl_rest_add(r, NL_METHOD_GET, "/files/*", h_files, NULL) == NL_OK, "add wildcard route");
    CHECK(nl_rest_add(r, NL_METHOD_GET, "", NULL, NULL) == NL_ERROR, "reject empty pattern");

    char* out = NULL;
    size_t out_len = 0;
    int rc;

    /* 1. 参数路由 + header 读取 */
    rc = nl_rest_serve(r,
        "GET /items/42 HTTP/1.1\r\nHost: x\r\nAccept-Language: zh\r\n\r\n",
        60, &out, &out_len);
    /* 上面长度是手写的——用 strlen 更稳 */
    free(out); out = NULL;
    {
        const char* req1 = "GET /items/42 HTTP/1.1\r\nHost: x\r\nAccept-Language: zh\r\n\r\n";
        rc = nl_rest_serve(r, req1, strlen(req1), &out, &out_len);
        CHECK(rc == NL_REST_DONE, "param route matched");
        CHECK(out && out_len > 0 && out[out_len] == '\0',
              "response NUL-terminated (strstr legal)");   /* UB 盲区回归 */
        CHECK(out && strstr(out, "HTTP/1.1 200 OK") != NULL, "200 status line");
        CHECK(out && strstr(out, "\"id\":\"42\"") != NULL, "param id captured");
        CHECK(out && strstr(out, "\"lang\":\"zh\"") != NULL, "header read case-insensitive");
        /* 原断言 "? 1 : 1" 两分支恒真——永真盲区；改为验证 body 确实在头块之后 */
        CHECK(out && find_header_block(out) &&
              strstr(find_header_block(out), "\"id\":\"42\"") != NULL,
              "body after header block");
        free(out); out = NULL;
    }

    /* 2. 同 path 不同方法分发 */
    {
        const char* req2 = "POST /items/7 HTTP/1.1\r\nContent-Length: 5\r\n\r\nhello";
        rc = nl_rest_serve(r, req2, strlen(req2), &out, &out_len);
        CHECK(rc == NL_REST_DONE, "POST matched");
        CHECK(out && strstr(out, "HTTP/1.1 201 Created") != NULL, "201 status");
        CHECK(out && strstr(out, "\"body\":\"hello\"") != NULL, "body passed");
        CHECK(out && strstr(out, "X-REST: 1") != NULL, "custom header");
        free(out); out = NULL;
    }

    /* 3. path 命中、方法不符 -> 405 + Allow */
    {
        const char* req3 = "DELETE /items/7 HTTP/1.1\r\n\r\n";
        rc = nl_rest_serve(r, req3, strlen(req3), &out, &out_len);
        CHECK(rc == NL_REST_DONE, "method mismatch handled");
        CHECK(out && strstr(out, "HTTP/1.1 405") != NULL, "405 status");
        CHECK(out && strstr(out, "Allow:") != NULL, "Allow header present");
        CHECK(out && strstr(out, "GET") != NULL && strstr(out, "POST") != NULL,
              "Allow lists GET and POST");
        free(out); out = NULL;
    }

    /* 4. query 读取 */
    {
        const char* req4 = "GET /query?page=2&x=1 HTTP/1.1\r\n\r\n";
        rc = nl_rest_serve(r, req4, strlen(req4), &out, &out_len);
        CHECK(rc == NL_REST_DONE, "query route matched");
        CHECK(out && strstr(out, "\"page\":\"2\"") != NULL, "query value read");
        free(out); out = NULL;
    }

    /* 5. ANY 方法 */
    {
        const char* req5 = "PATCH /any HTTP/1.1\r\n\r\n";
        rc = nl_rest_serve(r, req5, strlen(req5), &out, &out_len);
        CHECK(rc == NL_REST_DONE, "ANY method matched");
        CHECK(out && strstr(out, "any-method") != NULL, "ANY body");
        free(out); out = NULL;
    }

    /* 6. 尾部通配 */
    {
        const char* req6 = "GET /files/a/b/c.txt HTTP/1.1\r\n\r\n";
        rc = nl_rest_serve(r, req6, strlen(req6), &out, &out_len);
        CHECK(rc == NL_REST_DONE, "wildcard matched");
        CHECK(out && strstr(out, "\"rest\":\"a/b/c.txt\"") != NULL, "wildcard capture");
        free(out); out = NULL;
    }

    /* 7. 无匹配 -> 回退 */
    {
        const char* req7 = "GET /nope HTTP/1.1\r\n\r\n";
        rc = nl_rest_serve(r, req7, strlen(req7), &out, &out_len);
        CHECK(rc == NL_REST_NOMATCH, "no match returns NOMATCH");
        CHECK(out == NULL, "no response on NOMATCH");
    }

    /* 8. HEAD 不带 body（Content-Length 保留） */
    {
        const char* req8 = "HEAD /items/9 HTTP/1.1\r\n\r\n";
        rc = nl_rest_serve(r, req8, strlen(req8), &out, &out_len);
        CHECK(rc == NL_REST_DONE, "HEAD matched");
        CHECK(out && strstr(out, "Content-Length:") != NULL, "HEAD keeps Content-Length");
        CHECK(out && strstr(out, "\r\n\r\n{\"id\"") == NULL, "HEAD has no body");
        free(out); out = NULL;
    }

    /* 9. 坏请求 */
    {
        rc = nl_rest_serve(r, "GARBAGE", 7, &out, &out_len);
        CHECK(rc == NL_REST_BAD, "bad request rejected");
    }

    /* 10. body 未收齐 -> INCOMPLETE（不执行 handler、无响应分配） */
    {
        const char* req10 =
            "POST /items/7 HTTP/1.1\r\nContent-Length: 50\r\n\r\nshort";
        rc = nl_rest_serve(r, req10, strlen(req10), &out, &out_len);
        CHECK(rc == NL_REST_INCOMPLETE, "truncated body -> INCOMPLETE");
        CHECK(out == NULL, "no response when body incomplete");
        /* 收齐后正常处理（同请求补足 45 字节） */
        char full[256];
        int n = snprintf(full, sizeof(full), "%s%*s", req10, 45, "");
        rc = nl_rest_serve(r, full, (size_t)n, &out, &out_len);
        CHECK(rc == NL_REST_DONE, "complete body served after resume");
        free(out); out = NULL;
    }

    /* 11. 超长 query 键名（>NL_REST_MAX_NAME 截断）：值不得越界串读 */
    {
        char req11[512];
        char longkey[80];
        memset(longkey, 'k', sizeof(longkey) - 1);
        longkey[sizeof(longkey) - 1] = '\0';   /* 79 字符 > 47 上限 */
        int n = snprintf(req11, sizeof(req11),
                         "GET /qecho?%s=VALUE123 HTTP/1.1\r\n\r\n", longkey);
        rc = nl_rest_serve(r, req11, (size_t)n, &out, &out_len);
        CHECK(rc == NL_REST_DONE, "long-key query request handled");
        /* 精确断言：值带右引号边界——越界串读时 "v":"VALUE123" 不成立 */
        CHECK(out && strstr(out, "\"v\":\"VALUE123\"") != NULL,
              "query value exact (no cross-segment read)");
        free(out); out = NULL;
    }

    /* 12. 未知方法不误入 GET/ANY 路由（parse_method -> NL_METHOD_UNKNOWN） */
    {
        const char* req12 = "BREW /items/1 HTTP/1.1\r\n\r\n";
        rc = nl_rest_serve(r, req12, strlen(req12), &out, &out_len);
        CHECK(rc == NL_REST_DONE, "unknown method on known path handled");
        CHECK(out && strstr(out, "HTTP/1.1 405") != NULL,
              "unknown method -> 405 (not GET 200)");
        free(out); out = NULL;
        const char* req12b = "BREW /zzz HTTP/1.1\r\n\r\n";
        rc = nl_rest_serve(r, req12b, strlen(req12b), &out, &out_len);
        CHECK(rc == NL_REST_NOMATCH, "unknown method unknown path -> 404");
        const char* req12c = "BREW /any HTTP/1.1\r\n\r\n";
        rc = nl_rest_serve(r, req12c, strlen(req12c), &out, &out_len);
        CHECK(rc == NL_REST_DONE && out && strstr(out, "405") != NULL,
              "unknown method misses ANY route too");
        free(out); out = NULL;
    }

    nl_rest_router_destroy(r);
    printf("test_rest: %d checks, %d failed -> %s\n",
           checks, fails, fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
