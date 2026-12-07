/*
 * test_access.c - 访问控制核心逻辑单测（平台无关）
 * 覆盖：三层判定顺序（IP 黑/白名单 -> 凭据）、X-API-Key/Bearer/Basic
 * 校验、拒绝响应构造、REST 守卫集成（serve_from）、配置边界。
 */
#include "nl_access.h"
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

static void h_ok(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)req; (void)ud;
    nl_rest_resp_json(resp, "{\"ok\":true}");
}

static const char* RQ =
    "GET /users/1 HTTP/1.1\r\nHost: t\r\n\r\n";
static const char* RQ_KEY =
    "GET /users/1 HTTP/1.1\r\nHost: t\r\nX-API-Key: sekret\r\n\r\n";
static const char* RQ_BEARER =
    "GET /users/1 HTTP/1.1\r\nHost: t\r\nAuthorization: Bearer sekret\r\n\r\n";
static const char* RQ_BASIC =
    "GET /users/1 HTTP/1.1\r\nHost: t\r\nAuthorization: Basic dXNlcjpwYXNz\r\n\r\n";
static const char* RQ_BADKEY =
    "GET /users/1 HTTP/1.1\r\nHost: t\r\nX-API-Key: wrong\r\n\r\n";

int main(void) {
    char xh[256];

    /* 1. 未配置：零配置即放行 */
    {
        nl_access_t* a = nl_access_create();
        CHECK(nl_access_check(a, "10.0.0.1", RQ, strlen(RQ), xh, sizeof(xh)) == 0,
              "unconfigured access passes");
        nl_access_destroy(a);
    }

    /* 2. IP 黑名单：命中 403，未命中放行 */
    {
        nl_access_t* a = nl_access_create();
        CHECK(nl_access_deny_ip(a, "10.0.0.9") == NL_OK, "deny ip registered");
        CHECK(nl_access_check(a, "10.0.0.9", RQ, strlen(RQ), xh, sizeof(xh)) == 403,
              "deny hit -> 403");
        CHECK(nl_access_check(a, "10.0.0.1", RQ, strlen(RQ), xh, sizeof(xh)) == 0,
              "deny miss -> pass");
        CHECK(nl_access_deny_ip(a, "not-an-ip") == NL_ERROR, "bad ip rejected");
        nl_access_destroy(a);
    }

    /* 3. IP 白名单：命中放行、未命中 403、未知来源 403 */
    {
        nl_access_t* a = nl_access_create();
        CHECK(nl_access_allow_ip(a, "192.168.1.10") == NL_OK, "allow ip registered");
        CHECK(nl_access_check(a, "192.168.1.10", RQ, strlen(RQ), xh, sizeof(xh)) == 0,
              "allow hit -> pass");
        CHECK(nl_access_check(a, "192.168.1.11", RQ, strlen(RQ), xh, sizeof(xh)) == 403,
              "allow miss -> 403");
        CHECK(nl_access_check(a, NULL, RQ, strlen(RQ), xh, sizeof(xh)) == 403,
              "unknown peer -> 403 under allow");
        nl_access_destroy(a);
    }

    /* 4. 黑名单优先于白名单 */
    {
        nl_access_t* a = nl_access_create();
        nl_access_allow_ip(a, "10.0.0.5");
        nl_access_deny_ip(a, "10.0.0.5");
        CHECK(nl_access_check(a, "10.0.0.5", RQ, strlen(RQ), xh, sizeof(xh)) == 403,
              "deny wins over allow");
        nl_access_destroy(a);
    }

    /* 5. Token：X-API-Key / Bearer 正确过、错误 401 带 WWW-Authenticate */
    {
        nl_access_t* a = nl_access_create();
        nl_access_add_token(a, "sekret");
        CHECK(nl_access_check(a, "1.2.3.4", RQ_KEY, strlen(RQ_KEY), xh, sizeof(xh)) == 0,
              "x-api-key match -> pass");
        CHECK(nl_access_check(a, "1.2.3.4", RQ_BEARER, strlen(RQ_BEARER),
                              xh, sizeof(xh)) == 0, "bearer match -> pass");
        int st = nl_access_check(a, "1.2.3.4", RQ_BADKEY, strlen(RQ_BADKEY),
                                 xh, sizeof(xh));
        CHECK(st == 401, "wrong key -> 401");
        CHECK(strstr(xh, "WWW-Authenticate: Basic") != NULL,
              "401 carries WWW-Authenticate");
        st = nl_access_check(a, "1.2.3.4", RQ, strlen(RQ), xh, sizeof(xh));
        CHECK(st == 401, "missing credentials -> 401");
        nl_access_destroy(a);
    }

    /* 6. Basic：正确凭证过、错误 401、realm 可定制 */
    {
        nl_access_t* a = nl_access_create();
        nl_access_set_basic(a, "user", "pass");
        nl_access_set_realm(a, "api");
        CHECK(nl_access_check(a, "1.2.3.4", RQ_BASIC, strlen(RQ_BASIC),
                              xh, sizeof(xh)) == 0, "basic match -> pass");
        int st = nl_access_check(a, "1.2.3.4", RQ, strlen(RQ), xh, sizeof(xh));
        CHECK(st == 401, "basic missing -> 401");
        CHECK(strstr(xh, "realm=\"api\"") != NULL, "custom realm in header");
        nl_access_destroy(a);
    }

    /* 7. 组合：IP 过但凭据缺 -> 401；IP 挡住则 403（先于凭据） */
    {
        nl_access_t* a = nl_access_create();
        nl_access_allow_ip(a, "10.0.0.5");
        nl_access_deny_ip(a, "10.0.0.9");
        nl_access_add_token(a, "sekret");
        CHECK(nl_access_check(a, "10.0.0.5", RQ_KEY, strlen(RQ_KEY),
                              xh, sizeof(xh)) == 0, "ip+token both pass");
        CHECK(nl_access_check(a, "10.0.0.5", RQ, strlen(RQ), xh, sizeof(xh)) == 401,
              "ip pass but no cred -> 401");
        CHECK(nl_access_check(a, "10.0.0.9", RQ_KEY, strlen(RQ_KEY),
                              xh, sizeof(xh)) == 403, "ip deny -> 403 before cred");
        nl_access_destroy(a);
    }

    /* 8. 拒绝响应构造：状态行 / CL / JSON body */
    {
        char* out = NULL;
        size_t ol = 0;
        CHECK(nl_access_deny_response(401, "WWW-Authenticate: Basic realm=\"r\"\r\n",
                                      &out, &ol) == NL_OK, "deny response built");
        CHECK(out && strstr(out, "HTTP/1.1 401 Unauthorized\r\n") != NULL,
              "401 status line");
        CHECK(out && strstr(out, "WWW-Authenticate: Basic realm=\"r\"\r\n") != NULL,
              "401 extra header present");
        CHECK(out && strstr(out, "{\"error\":\"unauthorized\"}") != NULL,
              "401 json body");
        free(out);
        out = NULL;
        CHECK(nl_access_deny_response(403, "", &out, &ol) == NL_OK, "403 built");
        CHECK(out && strstr(out, "HTTP/1.1 403 Forbidden\r\n") != NULL,
              "403 status line");
        free(out);
    }

    /* 9. REST 守卫集成：serve_from 挂 access 后拒绝/放行/未挂回退 */
    {
        nl_rest_router_t* r = nl_rest_router_create();
        nl_rest_add(r, NL_METHOD_GET, "/users/:id", h_ok, NULL);
        char* out = NULL;
        size_t ol = 0;

        /* 未挂 access：正常分发 */
        CHECK(nl_rest_serve_from(r, RQ, strlen(RQ), -1, &out, &ol) == NL_REST_DONE,
              "no access -> handler runs");
        CHECK(out && strstr(out, "\"ok\":true") != NULL, "handler body present");
        free(out); out = NULL;

        /* 挂 token access：无凭据 -> 401 DONE；带凭据 -> 200 */
        nl_access_t* a = nl_access_create();
        nl_access_add_token(a, "sekret");
        nl_rest_set_access(r, a);
        int rc = nl_rest_serve_from(r, RQ, strlen(RQ), -1, &out, &ol);
        CHECK(rc == NL_REST_DONE, "guarded request is DONE (not NOMATCH)");
        CHECK(out && strstr(out, "HTTP/1.1 401 Unauthorized") != NULL,
              "guard denies with 401");
        free(out); out = NULL;
        rc = nl_rest_serve_from(r, RQ_KEY, strlen(RQ_KEY), -1, &out, &ol);
        CHECK(rc == NL_REST_DONE && out && strstr(out, "\"ok\":true") != NULL,
              "valid token reaches handler");
        free(out); out = NULL;

        /* 无匹配路径仍回退（NOMATCH），不受守卫影响 */
        const char* other = "GET /other HTTP/1.1\r\nHost: t\r\n\r\n";
        CHECK(nl_rest_serve_from(r, other, strlen(other), -1, &out, &ol)
              == NL_REST_NOMATCH, "unmatched path still NOMATCH");
        free(out); out = NULL;

        /* 旧接口 nl_rest_serve 等价 serve_from(-1) */
        CHECK(nl_rest_serve(r, RQ, strlen(RQ), &out, &ol) == NL_REST_DONE,
              "legacy serve honors guard");
        free(out);

        nl_rest_set_access(r, NULL);
        nl_rest_router_destroy(r);
        nl_access_destroy(a);
    }

    /* 10. 性能 sanity：未配置判定必须走零开销快路径 */
    {
        nl_access_t* a = nl_access_create();
        volatile int sink = 0;
        for (int i = 0; i < 1000000; i++)
            sink += nl_access_check(a, "1.2.3.4", RQ, strlen(RQ), xh, sizeof(xh));
        CHECK(sink == 0, "1M unconfigured checks all pass");
        nl_access_destroy(a);
    }

    /* 11. 代理头选项（FRP/反代取真实 IP，默认不信任防伪造绕过） */
    {
        const char* rq_xff =
            "GET / HTTP/1.1\r\nHost: t\r\n"
            "X-Forwarded-For: 9.9.9.9, 1.2.3.4\r\n\r\n";
        const char* rq_xff_single =
            "GET / HTTP/1.1\r\nHost: t\r\nX-Forwarded-For: 1.2.3.4\r\n\r\n";
        const char* rq_xri =
            "GET / HTTP/1.1\r\nHost: t\r\nX-Real-IP: 1.2.3.4\r\n\r\n";

        /* 默认 DIRECT：代理头一律忽略，按 TCP 对端（127.0.0.1）判 */
        nl_access_t* a = nl_access_create();
        nl_access_deny_ip(a, "1.2.3.4");
        CHECK(nl_access_check(a, "127.0.0.1", rq_xff, strlen(rq_xff),
                              xh, sizeof(xh)) == 0,
              "DIRECT mode ignores XFF (forged header cannot bypass)");
        CHECK(nl_access_check(a, "1.2.3.4", rq_xff, strlen(rq_xff),
                              xh, sizeof(xh)) == 403,
              "DIRECT mode still denies real TCP peer");

        /* XFF 模式：最右值（紧邻代理追加）参与名单 */
        nl_access_set_proxy_peer(a, NL_ACCESS_PEER_X_FORWARDED_FOR);
        CHECK(nl_access_check(a, "127.0.0.1", rq_xff_single,
                              strlen(rq_xff_single), xh, sizeof(xh)) == 403,
              "XFF mode: rightmost value denied");
        CHECK(nl_access_check(a, "127.0.0.1", rq_xff, strlen(rq_xff),
                              xh, sizeof(xh)) == 403,
              "XFF mode: rightmost of chain denied");
        /* 左侧伪造值不参与名单匹配 */
        nl_access_deny_ip(a, "9.9.9.9");
        CHECK(nl_access_check(a, "127.0.0.1", rq_xff, strlen(rq_xff),
                              xh, sizeof(xh)) == 403,
              "XFF chain: rightmost (real) still wins");
        nl_access_t* f = nl_access_create();
        nl_access_deny_ip(f, "9.9.9.9");
        nl_access_set_proxy_peer(f, NL_ACCESS_PEER_X_FORWARDED_FOR);
        CHECK(nl_access_check(f, "127.0.0.1", rq_xff, strlen(rq_xff),
                              xh, sizeof(xh)) == 0,
              "XFF leftmost forged value does not hit deny");
        nl_access_destroy(f);
        /* 头缺失回退 TCP 对端 */
        CHECK(nl_access_check(a, "1.2.3.4", RQ, strlen(RQ), xh, sizeof(xh)) == 403,
              "XFF mode falls back to TCP peer when header absent");

        /* X-Real-IP 模式 */
        nl_access_set_proxy_peer(a, NL_ACCESS_PEER_X_REAL_IP);
        CHECK(nl_access_check(a, "127.0.0.1", rq_xri, strlen(rq_xri),
                              xh, sizeof(xh)) == 403,
              "X-Real-IP mode: header value denied");
        nl_access_destroy(a);

        /* 白名单 + XFF：FRP 后真实客户端放行、TCP 对端（frpc）不在名单也放行 */
        nl_access_t* w = nl_access_create();
        nl_access_allow_ip(w, "1.2.3.4");
        nl_access_set_proxy_peer(w, NL_ACCESS_PEER_X_FORWARDED_FOR);
        CHECK(nl_access_check(w, "127.0.0.1", rq_xff_single,
                              strlen(rq_xff_single), xh, sizeof(xh)) == 0,
              "allow list honors XFF (FRP real client passes)");
        CHECK(nl_access_check(w, "127.0.0.1", RQ, strlen(RQ),
                              xh, sizeof(xh)) == 403,
              "allow list denies when no XFF (unknown real client)");
        nl_access_destroy(w);
    }

    /* 12. XFF 边界：超长头尾部不截断 / 空尾项回退 / 非法尾项不覆盖 */
    {
        /* 超长头（前缀 >256 字节填充），最右项为真实来源 1.2.3.4 */
        char big[600];
        size_t off = 0;
        off += (size_t)snprintf(big + off, sizeof(big) - off,
                                "GET / HTTP/1.1\r\nHost: t\r\n"
                                "X-Forwarded-For: ");
        for (int i = 0; i < 30; i++)      /* 30 x "10.0.0.1, " 填充超 256 */
            off += (size_t)snprintf(big + off, sizeof(big) - off, "10.0.0.1, ");
        off += (size_t)snprintf(big + off, sizeof(big) - off,
                                "1.2.3.4\r\n\r\n");

        nl_access_t* a = nl_access_create();
        nl_access_deny_ip(a, "1.2.3.4");
        nl_access_set_proxy_peer(a, NL_ACCESS_PEER_X_FORWARDED_FOR);
        CHECK(nl_access_check(a, "127.0.0.1", big, off, xh, sizeof(xh)) == 403,
              "long XFF: rightmost real source still denied (no truncation)");

        /* 空尾项：回退 TCP 对端（deny 127.0.0.1 命中），且不读未初始化 */
        const char* rq_empty_tail =
            "GET / HTTP/1.1\r\nHost: t\r\nX-Forwarded-For: 1.2.3.4, \r\n\r\n";
        nl_access_deny_ip(a, "127.0.0.1");
        CHECK(nl_access_check(a, "127.0.0.1", rq_empty_tail,
                              strlen(rq_empty_tail), xh, sizeof(xh)) == 403,
              "empty rightmost falls back to TCP peer");
        CHECK(nl_access_check(a, "9.9.9.9", rq_empty_tail,
                              strlen(rq_empty_tail), xh, sizeof(xh)) == 0,
              "empty rightmost: non-denied peer passes (no garbage IP)");

        /* 非法尾项文本：不覆盖 TCP 对端（deny 127.0.0.1 仍命中，防绕过） */
        const char* rq_bad_tail =
            "GET / HTTP/1.1\r\nHost: t\r\nX-Forwarded-For: not-an-ip\r\n\r\n";
        CHECK(nl_access_check(a, "127.0.0.1", rq_bad_tail,
                              strlen(rq_bad_tail), xh, sizeof(xh)) == 403,
              "invalid rightmost does not overwrite TCP peer (no bypass)");
        nl_access_destroy(a);
    }

    printf("test_access: %d checks, %d failed -> %s\n",
           checks, fails, fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
