/*
 * rest_kv - REST 内存 KV 示例（web 引擎路径）
 *
 * 演示 nl_web_add_route_handler + 路径参数 + 方法分发 + JSON 响应：
 *   GET    /items       列表
 *   POST   /items       创建（body 原文入库，返回 {"id":N}）
 *   GET    /items/:id   单条
 *   PUT    /items/:id   更新
 *   DELETE /items/:id   删除
 *   GET    /            说明页（text/html）
 * 运行：rest_kv <port>（默认 18090）
 */
#include "netleaf.h"
#include "nl_rest.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define KV_MAX 64

typedef struct {
    int  used;
    char data[512];
} kv_slot_t;

static kv_slot_t g_kv[KV_MAX];

static int kv_find(int id) {
    if (id < 1 || id > KV_MAX) return -1;
    return g_kv[id - 1].used ? id - 1 : -1;
}

static int kv_alloc(void) {
    for (int i = 0; i < KV_MAX; i++)
        if (!g_kv[i].used) return i;
    return -1;
}

static void h_list(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)req; (void)ud;
    char buf[4096];
    size_t n = 0;
    n += (size_t)snprintf(buf + n, sizeof(buf) - n, "{\"items\":[");
    int first = 1;
    for (int i = 0; i < KV_MAX; i++) {
        if (!g_kv[i].used) continue;
        n += (size_t)snprintf(buf + n, sizeof(buf) - n,
                              "%s{\"id\":%d,\"value\":%s}",
                              first ? "" : ",", i + 1, g_kv[i].data);
        first = 0;
        if (n > sizeof(buf) - 128) break;
    }
    snprintf(buf + n, sizeof(buf) - n, "]}");
    nl_rest_resp_json(resp, buf);
}

static void h_create(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)ud;
    int slot = kv_alloc();
    if (slot < 0) {
        nl_rest_resp_status(resp, 503);
        nl_rest_resp_json(resp, "{\"error\":\"kv full\"}");
        return;
    }
    size_t len = req->body_size < sizeof(g_kv[0].data) - 1
               ? req->body_size : sizeof(g_kv[0].data) - 1;
    if (len == 0) {
        nl_rest_resp_status(resp, 400);
        nl_rest_resp_json(resp, "{\"error\":\"empty body\"}");
        return;
    }
    memcpy(g_kv[slot].data, req->body, len);
    g_kv[slot].data[len] = '\0';
    g_kv[slot].used = 1;
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"id\":%d}", slot + 1);
    nl_rest_resp_status(resp, 201);
    nl_rest_resp_json(resp, buf);
}

static void h_get(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)ud;
    const char* ids = nl_rest_param(req, "id");
    int id = ids ? atoi(ids) : 0;
    int slot = kv_find(id);
    if (slot < 0) {
        nl_rest_resp_status(resp, 404);
        nl_rest_resp_json(resp, "{\"error\":\"not found\"}");
        return;
    }
    char buf[600];
    snprintf(buf, sizeof(buf), "{\"id\":%d,\"value\":%s}", id, g_kv[slot].data);
    nl_rest_resp_json(resp, buf);
}

static void h_update(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)ud;
    const char* ids = nl_rest_param(req, "id");
    int id = ids ? atoi(ids) : 0;
    int slot = kv_find(id);
    if (slot < 0) {
        nl_rest_resp_status(resp, 404);
        nl_rest_resp_json(resp, "{\"error\":\"not found\"}");
        return;
    }
    size_t len = req->body_size < sizeof(g_kv[0].data) - 1
               ? req->body_size : sizeof(g_kv[0].data) - 1;
    if (len == 0) {
        nl_rest_resp_status(resp, 400);
        nl_rest_resp_json(resp, "{\"error\":\"empty body\"}");
        return;
    }
    memcpy(g_kv[slot].data, req->body, len);
    g_kv[slot].data[len] = '\0';
    nl_rest_resp_json(resp, "{\"ok\":true}");
}

static void h_delete(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)ud;
    const char* ids = nl_rest_param(req, "id");
    int id = ids ? atoi(ids) : 0;
    int slot = kv_find(id);
    if (slot < 0) {
        nl_rest_resp_status(resp, 404);
        nl_rest_resp_json(resp, "{\"error\":\"not found\"}");
        return;
    }
    g_kv[slot].used = 0;
    nl_rest_resp_status(resp, 204);
    nl_rest_resp_json(resp, "");
}

static void h_index(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)req; (void)ud;
    nl_rest_resp_html(resp,
        "<!doctype html><meta charset=utf-8><title>rest_kv</title>"
        "<h1>NetLeaf REST KV</h1><ul>"
        "<li>GET /items</li><li>POST /items (body=value)</li>"
        "<li>GET /items/:id</li><li>PUT /items/:id</li>"
        "<li>DELETE /items/:id</li></ul>");
}

int main(int argc, char** argv) {
    int port = argc > 1 ? atoi(argv[1]) : 18090;
    nl_log_set_level(NL_LOG_DEBUG);

    nl_web_server_t* w = nl_web_create(port);
    if (!w) { fprintf(stderr, "create failed\n"); return 1; }

    if (nl_web_add_route_handler(w, NL_METHOD_GET, "/", h_index, NULL) != NL_OK ||
        nl_web_add_route_handler(w, NL_METHOD_GET, "/items", h_list, NULL) != NL_OK ||
        nl_web_add_route_handler(w, NL_METHOD_POST, "/items", h_create, NULL) != NL_OK ||
        nl_web_add_route_handler(w, NL_METHOD_GET, "/items/:id", h_get, NULL) != NL_OK ||
        nl_web_add_route_handler(w, NL_METHOD_PUT, "/items/:id", h_update, NULL) != NL_OK ||
        nl_web_add_route_handler(w, NL_METHOD_DELETE, "/items/:id", h_delete, NULL) != NL_OK) {
        fprintf(stderr, "route register failed\n");
        return 1;
    }

    if (nl_web_start(w) != 0) { fprintf(stderr, "start failed\n"); return 1; }
    printf("READY\n");
    fflush(stdout);
    char line[64];
    if (fgets(line, sizeof(line), stdin)) {}
    nl_web_stop(w);
    nl_web_destroy(w);
    return 0;
}
