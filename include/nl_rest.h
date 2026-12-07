/*
 * nl_rest.h - REST 风格路由与请求/响应辅助（平台无关）
 *
 * 能力：
 *   - 路径参数路由：/users/:id（:name 捕获一段）、尾部通配段（斜杠+星号）
 *   - 按 HTTP 方法分发：同一 path 可为 GET/POST/PUT/DELETE/PATCH 等
 *     分别注册 handler；path 命中但方法不符时自动回 405（带 Allow 头）
 *   - 请求上下文：路径参数、query 键值、请求头读取
 *   - 响应辅助：状态码、自定义头、text/json/html 响应体
 *   - 一站式 nl_rest_serve()：原始 HTTP 请求字节 -> 匹配 -> 处理 ->
 *     完整 HTTP 响应字节（调用方直接 send，无需再拼响应）
 *
 * 接入方式（两条服务路径共用本层）：
 *   - nl_server：nl_server_set_rest() 挂载后，legacy/worker 路径优先走
 *     REST；无匹配回退原有 handler
 *   - web 引擎：nl_web_add_route_handler() 注册；无匹配回退静态内容路由
 *
 * 生命周期：req 内的 param/query/header 指针在 handler 返回前有效；
 * resp.body 由 nl_rest_serve 在组装响应后释放，handler 勿 free。
 */
#ifndef NETLEAF_NL_REST_H
#define NETLEAF_NL_REST_H

#include "netleaf.h"    /* nl_http_method_t / NL_API / nl_status_t */
#include "nl_access.h"  /* nl_access_t（路由器级访问控制守卫） */

/* 任意方法（注册时用） */
#define NL_REST_ANY            (-1)

#define NL_REST_MAX_PARAMS     8
#define NL_REST_MAX_QUERIES    8
#define NL_REST_MAX_NAME       48
#define NL_REST_MAX_VAL        256

/* nl_rest_serve() 返回值 */
#define NL_REST_DONE           0    /* 已匹配并处理，*out 为完整 HTTP 响应（调用方 free） */
#define NL_REST_NOMATCH        1    /* 无路由匹配：调用方回退原有处理/静态路由 */
#define NL_REST_INCOMPLETE     2    /* Content-Length 声明的 body 未收齐：
                                     * 不执行 handler，调用方补收后重试或拒绝
                                     * （engine/worker 调用前已判齐，不会收到） */
#define NL_REST_BAD            (-1) /* 请求无法解析（非 HTTP / 头未收齐） */

typedef struct nl_rest_req {
    int          method;                /* nl_http_method_t */
    const char*  method_str;            /* "GET" 等原始串 */
    const char*  path;                  /* 不含 query 的路径 */
    const char*  query;                 /* '?' 之后原始串，无则 "" */
    const char*  hdrs;                  /* 首行后到头区结束（不含尾空行） */
    size_t       hdrs_len;
    const char*  body;
    size_t       body_size;

    int          param_count;
    char         param_name[NL_REST_MAX_PARAMS][NL_REST_MAX_NAME];
    char         param_val[NL_REST_MAX_PARAMS][NL_REST_MAX_VAL];

    int          query_count;
    char         query_key[NL_REST_MAX_QUERIES][NL_REST_MAX_NAME];
    char         query_val[NL_REST_MAX_QUERIES][NL_REST_MAX_VAL];

    /* 读取函数的返回暂存（各自独立，避免相互覆盖） */
    char         qscratch[NL_REST_MAX_VAL];
    char         hscratch[NL_REST_MAX_VAL];
} nl_rest_req_t;

typedef struct nl_rest_resp {
    int   status;                       /* 默认 200 */
    char  content_type[128];            /* 默认 application/json; charset=utf-8 */
    char  headers[512];                 /* 额外响应头，每行以 "\r\n" 结尾 */
    char* body;                         /* 响应体（堆，serve 组装后释放） */
    size_t body_len;
} nl_rest_resp_t;

typedef void (*nl_rest_handler_t)(const nl_rest_req_t* req,
                                  nl_rest_resp_t* resp,
                                  void* userdata);

typedef struct nl_rest_route {
    char              pattern[256];
    int               method;           /* NL_METHOD_* 或 NL_REST_ANY */
    nl_rest_handler_t handler;
    void*             userdata;
    struct nl_rest_route* next;
} nl_rest_route_t;

typedef struct nl_rest_router {
    nl_rest_route_t* head;
    int              count;
    nl_access_t*     access;            /* 访问控制守卫（nl_rest_set_access 挂载，
                                         * 不接管所有权；NULL=不启用） */
} nl_rest_router_t;

/* ---- 路由器 ---- */
NL_API nl_rest_router_t* nl_rest_router_create(void);
NL_API void              nl_rest_router_destroy(nl_rest_router_t* r);

/**
 * @brief 注册 REST 路由
 * @param method  NL_METHOD_GET 等；NL_REST_ANY 匹配任意方法
 * @param pattern 路径模板："/users/:id"（:name 捕获单段）、尾部通配段
 *                （一个独立的星号段匹配其后全部路径，如 /files/ 加星号段）
 * @return NL_OK / NL_ERROR（参数非法或内存不足）
 */
NL_API nl_status_t nl_rest_add(nl_rest_router_t* r, int method,
                               const char* pattern,
                               nl_rest_handler_t handler, void* userdata);

/* ---- 请求上下文读取（指针在 handler 返回前有效） ---- */
NL_API const char* nl_rest_param(const nl_rest_req_t* req, const char* name);
NL_API const char* nl_rest_query(nl_rest_req_t* req, const char* key);
NL_API const char* nl_rest_header(nl_rest_req_t* req, const char* name);

/* ---- 响应辅助 ---- */
NL_API void nl_rest_resp_status(nl_rest_resp_t* resp, int status);
NL_API void nl_rest_resp_header(nl_rest_resp_t* resp, const char* name, const char* value);
NL_API void nl_rest_resp_text(nl_rest_resp_t* resp, const char* text);      /* text/plain; charset=utf-8 */
NL_API void nl_rest_resp_json(nl_rest_resp_t* resp, const char* json_str);  /* application/json */
NL_API void nl_rest_resp_json_obj(nl_rest_resp_t* resp, void* nl_json_obj); /* 经 nl_json_stringify 序列化 */
NL_API void nl_rest_resp_html(nl_rest_resp_t* resp, const char* html);      /* text/html; charset=utf-8 */

/* ---- 服务路径接入 ---- */

/**
 * @brief 挂载 REST 路由器到 nl_server（不接管所有权，调用方负责销毁）
 *
 * 挂载后 HTTP 请求优先走 REST 分发；无匹配回退原有 handler。
 */
NL_API void nl_server_set_rest(nl_server_t* server, nl_rest_router_t* router);

/**
 * @brief 向 web 引擎注册 REST 动态路由（懒创建路由器，服务端持有）
 *
 * 引擎查找顺序：REST 路由（含路径参数）-> 静态内容路由 -> 404/反代。
 */
NL_API nl_status_t nl_web_add_route_handler(nl_web_server_t* server, int method,
                                            const char* pattern,
                                            nl_rest_handler_t handler,
                                            void* userdata);

/**
 * @brief 向 web 引擎的 REST 路由器挂载访问控制（懒创建路由器，服务端持有）
 *
 * 挂载后引擎内所有 REST 路由命中时先过守卫；静态/反代路由不受影响。
 * access 不接管所有权，调用方负责销毁。未调用 add_route_handler 也可用
 * （内部先建空路由器再挂载）。
 */
NL_API void nl_web_set_access(nl_web_server_t* server, nl_access_t* acc);

/* ---- 一站式处理 ---- */
/**
 * @brief 原始 HTTP 请求 -> 匹配路由 -> 执行 handler -> 完整 HTTP 响应
 *
 * 返回 NL_REST_DONE 时 *out 为 malloc 的完整响应字节（含状态行/头/body），
 * 调用方发送后 free；HEAD 请求自动去掉 body（Content-Length 保留）。
 * path 命中但 method 不符 -> 405 + Allow 头（也算 DONE）。
 * 无匹配 -> NL_REST_NOMATCH（调用方回退）；解析失败 -> NL_REST_BAD。
 */
NL_API int nl_rest_serve(nl_rest_router_t* r, const char* raw, size_t raw_len,
                         char** out, size_t* out_len);

/**
 * @brief 同 nl_rest_serve，另带对端 fd（访问控制白名单需要真实来源 IP）
 *
 * 路由命中（含 405 探测）后、handler 执行前先过路由器的 access 守卫：
 * 拒绝 -> 本层构造 401/403 响应并返回 NL_REST_DONE。peer_fd 传 -1 表示
 * 来源未知（白名单场景按未命中拒绝）。未挂 access 时行为与 nl_rest_serve
 * 完全一致。
 */
NL_API int nl_rest_serve_from(nl_rest_router_t* r, const char* raw, size_t raw_len,
                              intptr_t peer_fd, char** out, size_t* out_len);

/* ---- 访问控制挂载 ---- */
/** @brief 挂载访问控制到路由器（不接管所有权，调用方负责销毁） */
NL_API void nl_rest_set_access(nl_rest_router_t* r, nl_access_t* acc);

#endif /* NETLEAF_NL_REST_H */
