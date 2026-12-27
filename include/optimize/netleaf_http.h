#ifndef NETLEAF_HTTP_H
#define NETLEAF_HTTP_H

#include <stddef.h>
#include <stdint.h>

// DLL export/import macros
#ifdef _WIN32
    #if defined(NL_HTTP_STATIC)
        /* 静态/源码级包含（如 test_http_frames 直接包含
         * netleaf_http_common.c）：符号在本 TU 内定义，
         * 不得标 dllimport，否则 MinGW 对定义处报
         * "redeclared without dllimport attribute" 告警。 */
        #define NL_API
    #elif defined(NL_EXPORTS)
        #define NL_API __declspec(dllexport)
    #else
        #define NL_API __declspec(dllimport)
    #endif
#else
    #define NL_API
#endif

/* ============================================================
 * 短名转接层（向后兼容）
 *
 * 原长名接口（nl_http_* / nl_http2_*）标记为 deprecated，
 * 直接调用时编译器产生告警但仍可编译运行；一一对应的短名（nlh_*）
 * 为推荐用法，无告警。短名实现见 src/http/netleaf_http_shortnames.c，
 * 随核心库 netleaf_core 导出，签名与原长名完全一致。
 * ============================================================ */
/* 库自身源码构建时（内部 .c 调用原长名实现体）关闭 deprecated 告警，
 * 仅对外部用户调用产生告警。内部 .c 在 include 本头前 #define NL_HTTP_INTERNAL_BUILD。 */
#ifndef NL_HTTP_INTERNAL_BUILD
#ifdef _WIN32
    /* MSVC / MinGW(GCC) 均支持 __declspec(deprecated) */
    #define NL_HTTP_DEPRECATED __declspec(deprecated)
#elif defined(__GNUC__) || defined(__clang__)
    #define NL_HTTP_DEPRECATED __attribute__((deprecated))
#else
    #define NL_HTTP_DEPRECATED
#endif
#else
    #define NL_HTTP_DEPRECATED
#endif

// HTTPS 编译门控：仅在启用 NL_HTTPS_ENABLE 时暴露 TLS 相关 API。
// 编译时由 BUILD_TLS / BUILD_TLS3 CMake 选项驱动（见 src/tls/CMakeLists.txt、
// src/tls3/CMakeLists.txt 链接逻辑）。
// 未定义该宏时，nl_https_server_* / nl_http_client_connect 等 HTTPS/TLS
// 接口不可用（符号缺失或退化为不可用），HTTPS 服务端请链接 netleaf_https。
// 底层 TLS 后端由 NL_HTTPS_USE_TLS3 切换：
//   - 未定义：tls2（mbedTLS 2.28.x，TLS 1.0-1.3）
//   - 定义：  tls3（mbedTLS 3.x，TLS 1.2/1.3）
#ifdef NL_HTTPS_ENABLE
    #ifdef NL_HTTPS_USE_TLS3
        #include "netleaf_tls3.h"
    #else
        #include "netleaf_tls2.h"
    #endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nl_http_request nl_http_request_t;
typedef struct nl_http_response nl_http_response_t;
typedef struct nl_http_server nl_http_server_t;
typedef struct nl_http2_server nl_http2_server_t;
typedef struct nl_http2_stream nl_http2_stream_t;

// ============================================================
// HTTPS 支持（可选：编译时定义 NL_HTTPS_ENABLE 并链接 netleaf_tls）
// ============================================================

/* 结果码：-100 = TLS 不可用（未编译或握手失败前返回） */
#define NL_HTTP_TLS_UNAVAILABLE (-100)

/**
 * HTTPS 服务端 TLS 配置。
 * 仅需填充 cert_file/key_file；CA/对端校验等字段留 NULL 即可。
 */
typedef struct nl_http_tls_server_cfg {
    const char* cert_file;   /**< 服务端证书 (PEM) */
    const char* key_file;    /**< 服务端私钥 (PEM) */
    const char* key_pass;    /**< 私钥口令；NULL = 未加密 */
    int         client_auth; /**< 1 = 要求客户端证书 (mTLS)；0 = 单向 TLS */
} nl_http_tls_server_cfg_t;

/**
 * HTTPS 客户端 TLS 配置。
 * ca_file 为 NULL 时不校验服务端证书（适用于自签场景）；
 * 生产环境应始终提供 ca_file 并启用 hostname 校验。
 */
typedef struct nl_http_tls_client_cfg {
    const char* ca_file;    /**< CA 证书文件；NULL = 不校验 */
    const char* cert_file;  /**< 客户端证书（mTLS 时提供）；NULL = 无 */
    const char* key_file;   /**< 客户端私钥；NULL = 无 */
    int         verify;     /**< 1 = 校验服务端证书；0 = 跳过 */
} nl_http_tls_client_cfg_t;

typedef void (*nl_http_handler)(const nl_http_request_t* req, nl_http_response_t* resp, void* user_data);
typedef int  (*nlh_ws_send_fn)(void* conn, const void* data, size_t len, int opcode);
typedef void (*nlh_ws_on_message)(void* conn, const void* data, size_t len, int opcode, void* user_data);
typedef void (*nlh_ws_on_close)(void* conn, void* user_data);

/* ============================================================
 * HTTPS 服务端（由 netleaf_https 扩展导出）
 *
 * 接口职责：nl_http_server 只启动明文 HTTP（HTTP/1.1 或 h2c）；启动 HTTPS
 * 请使用 nl_https_server。netleaf_https 只做 tls2/tls3 传输适配，HTTP/1.1、
 * HTTP/2 与 WS 协议状态机全部由 netleaf_core 承担。
 *
 * 端口/协议共存规则（重要）：
 *   - h1 的 HTTP 与 h1 的 WS（HTTP Upgrade / 101）可以同端口；
 *   - h2 与 h2 的 WS（RFC 8441 Extended CONNECT）可以同端口；
 *   - h1 不能使用 h2 的 WS（Extended CONNECT），h2 也不能使用 h1 的 WS
 *     Upgrade（RFC 9113 禁止 h2 的 Upgrade 机制），反之亦然；
 *     同一明文 nl_http_server 的 enable_http2 为监听级开关，h1 与 h2 互斥。
 *
 * TLS 下按 ALPN 协商选择版本（默认启用 HTTP/2，可用 enable_http2(0) 关闭）：
 * 协商为 h2 的连接使用 core HTTP/2 会话（WS 走 Extended CONNECT），否则
 * 使用 core HTTP/1.1 会话（WS 走 Upgrade）；两者共用同一 TLS 监听端口。
 * 需链接 netleaf_https（NL_HTTPS_ENABLE 构建），否则符号缺失。
 * ============================================================ */
typedef struct nl_https_server nl_https_server_t;
typedef nl_https_server_t nlh_tls_server_t;   /* 旧名兼容别名 */

/** 创建 HTTPS 服务端（内部复制 cert/key 等路径字符串，调用后 cfg 可失效）。 */
NL_API nl_https_server_t* nl_https_server_create(int port, const nl_http_tls_server_cfg_t* cfg);
/** enable=1（默认）时 ALPN 提供 "h2"，协商为 h2 的连接走 HTTP/2 over TLS；0 = 仅 HTTP/1.1。 */
NL_API void nl_https_server_enable_http2(nl_https_server_t* srv, int enable);
/** 启动服务端；@return 0 = 成功，负返回 = 错误。 */
NL_API int  nl_https_server_start(nl_https_server_t* srv);
/** 停止服务端（关闭监听句柄并回收 accept 线程）。 */
NL_API void nl_https_server_stop(nl_https_server_t* srv);
/** 销毁服务端（须先 stop）；srv 为 NULL 时安全返回。 */
NL_API void nl_https_server_destroy(nl_https_server_t* srv);
/** 设置 HTTPS 请求处理器（须在 start 前调用）。 */
NL_API void nl_https_server_set_handler(nl_https_server_t* srv,
                                        nl_http_handler handler, void* user_data);
/** 注册同端口 WSS 回调（h2 走 Extended CONNECT，h1 走 Upgrade；on_message 为 NULL 则不启用）。 */
NL_API void nl_https_server_set_ws_handler(nl_https_server_t* srv,
                                           nlh_ws_on_message on_message,
                                           nlh_ws_on_close on_close,
                                           void* user_data);
/** WSS 回调内推送一帧（conn 为 nlh_ws_on_message 收到的会话句柄，HTTPS 下 TLS 由 https 库适配）。 */
NL_API int nl_https_server_ws_send(void* conn, const void* data, size_t len, int opcode);

/* 旧 TLS 服务端 API（兼容保留，等价于 nl_https_server_*） */
NL_API NL_HTTP_DEPRECATED nlh_tls_server_t* nlh_tls_server_create(int port, const nl_http_tls_server_cfg_t* cfg);
NL_API NL_HTTP_DEPRECATED void nlh_tls_server_enable_http2(nlh_tls_server_t* srv, int enable);
NL_API NL_HTTP_DEPRECATED int  nlh_tls_server_start(nlh_tls_server_t* srv);
NL_API NL_HTTP_DEPRECATED void nlh_tls_server_stop(nlh_tls_server_t* srv);
NL_API NL_HTTP_DEPRECATED void nlh_tls_server_destroy(nlh_tls_server_t* srv);

/**
 * 创建 HTTPS 客户端连接并完成 TLS 握手。
 * 仅在 NL_HTTPS_ENABLE 构建时可用，否则返回 NULL。
 * @return nl_http_client_t* 句柄；NULL = 失败（含 TLS 不可用）
 * @deprecated 推荐使用短名 nlh_client_connect（签名一致，无告警）。
 */
typedef struct nl_http_client nl_http_client_t;

NL_API NL_HTTP_DEPRECATED nl_http_client_t* nl_http_client_connect(const char* host, int port,
                                                 const nl_http_tls_client_cfg_t* cfg);
NL_API NL_HTTP_DEPRECATED void nl_http_client_close(nl_http_client_t* client);
/**
 * 发送 HTTP/1.1 请求并读取完整响应，响应 body 写入 out_buf。
 * 仅在 NL_HTTPS_ENABLE 构建时可用，否则返回 NL_HTTP_TLS_UNAVAILABLE。
 * @return 200..599 = HTTP 状态码；负数 = 错误（NL_HTTP_TLS_UNAVAILABLE 等）
 * @deprecated 推荐使用短名 nlh_client_request（签名一致，无告警）。
 */
NL_API NL_HTTP_DEPRECATED int nl_http_client_request(nl_http_client_t* client,
                                   const char* method,
                                   const char* path,
                                   const char* body, size_t body_len,
                                   char* out_buf, size_t out_buf_size,
                                   size_t* out_body_len);

// HTTP 方法枚举（优化层 HTTP 客户端/服务端专用，如 nlh_req_method 的返回值）。
//
// 命名说明（v2.4.2）：本类型原名 nl_http_method_t，与 include/netleaf.h 中
// 核心 web/router 的同名类型冲突（两者成员与取值均不同，同一编译单元同时
// 包含两个头会报 "conflicting types for 'nl_http_method_t'"）。自 v2.4.2 起
// 更名为 nlh_http_method_t，与优化层 nlh_* 短名体系保持一致，两个头可安全
// 同包包含。旧名 nl_http_method_t 不再提供，显式书写旧名的代码请改用
// nlh_http_method_t；使用 NL_HTTP_* 常量的代码不受影响。
typedef enum {
    NL_HTTP_GET,
    NL_HTTP_POST,
    NL_HTTP_PUT,
    NL_HTTP_DELETE,
    NL_HTTP_HEAD,
    NL_HTTP_OPTIONS,
    NL_HTTP_PATCH,
    NL_HTTP_TRACE,        /* 第205轮：回显请求（message/http） */
    NL_HTTP_CONNECT,      /* 第205轮：隧道/未实现时回 501 */
    NL_HTTP_UNKNOWN
} nlh_http_method_t;

typedef enum {
    NL_HTTP_VERSION_1_0,
    NL_HTTP_VERSION_1_1,
    NL_HTTP_VERSION_2,
    NL_HTTP_VERSION_3
} nl_http_version_t;

typedef enum {
    NL_H2_FRAME_DATA = 0x0,
    NL_H2_FRAME_HEADERS = 0x1,
    NL_H2_FRAME_PRIORITY = 0x2,
    NL_H2_FRAME_RST_STREAM = 0x3,
    NL_H2_FRAME_SETTINGS = 0x4,
    NL_H2_FRAME_PUSH_PROMISE = 0x5,
    NL_H2_FRAME_PING = 0x6,
    NL_H2_FRAME_GOAWAY = 0x7,
    NL_H2_FRAME_WINDOW_UPDATE = 0x8,
    NL_H2_FRAME_CONTINUATION = 0x9
} nl_h2_frame_type_t;

typedef enum {
    NL_H2_SETTINGS_HEADER_TABLE_SIZE = 0x1,
    NL_H2_SETTINGS_ENABLE_PUSH = 0x2,
    NL_H2_SETTINGS_MAX_CONCURRENT_STREAMS = 0x3,
    NL_H2_SETTINGS_INITIAL_WINDOW_SIZE = 0x4,
    NL_H2_SETTINGS_MAX_FRAME_SIZE = 0x5,
    NL_H2_SETTINGS_MAX_HEADER_LIST_SIZE = 0x6,
    NL_H2_SETTINGS_ENABLE_CONNECT_PROTOCOL = 0x8   /* RFC 8441 Extended CONNECT */
} nl_h2_settings_id_t;

typedef enum {
    NL_H2_NO_ERROR = 0x0,
    NL_H2_PROTOCOL_ERROR = 0x1,
    NL_H2_INTERNAL_ERROR = 0x2,
    NL_H2_FLOW_CONTROL_ERROR = 0x3,
    NL_H2_SETTINGS_TIMEOUT = 0x4,
    NL_H2_STREAM_CLOSED = 0x5,
    NL_H2_FRAME_SIZE_ERROR = 0x6,
    NL_H2_REFUSED_STREAM = 0x7,
    NL_H2_CANCEL = 0x8,
    NL_H2_COMPRESSION_ERROR = 0x9,
    NL_H2_CONNECT_ERROR = 0xa,
    NL_H2_ENHANCE_YOUR_CALM = 0xb,
    NL_H2_INADEQUATE_SECURITY = 0xc,
    NL_H2_HTTP_1_1_REQUIRED = 0xd
} nl_h2_error_code_t;

/* ------------------------------------------------------------------
 * 旧 TLS 服务端/WSS 接口（兼容保留；新代码请用 nl_https_server_*）
 * ------------------------------------------------------------------ */
NL_API NL_HTTP_DEPRECATED void nlh_tls_server_set_handler(nlh_tls_server_t* srv,
                                          nl_http_handler handler, void* user_data);
NL_API NL_HTTP_DEPRECATED void nlh_tls_server_set_ws_handler(nlh_tls_server_t* srv,
                                          nlh_ws_on_message on_message,
                                          nlh_ws_on_close on_close,
                                          void* user_data);
NL_API NL_HTTP_DEPRECATED int nlh_tls_ws_send(void* conn, const void* data, size_t len, int opcode);

/* 以下原长名接口均标记 NL_HTTP_DEPRECATED：调用仍可用但产生告警，
 * 推荐使用下方一一对应的 nlh_* 短名（签名一致、无告警）。 */
NL_API NL_HTTP_DEPRECATED nl_http_server_t* nl_http_server_create(int port);
NL_API NL_HTTP_DEPRECATED void nl_http_server_destroy(nl_http_server_t* server);
NL_API NL_HTTP_DEPRECATED int nl_http_server_start(nl_http_server_t* server);
NL_API NL_HTTP_DEPRECATED void nl_http_server_stop(nl_http_server_t* server);
NL_API NL_HTTP_DEPRECATED void nl_http_server_set_handler(nl_http_server_t* server, nl_http_handler handler, void* user_data);
NL_API NL_HTTP_DEPRECATED void nl_http_server_enable_http2(nl_http_server_t* server, int enable);
/** 为明文 HTTP 服务端注册同端口 WebSocket 回调：
 *  - enable_http2=0（HTTP/1.1）：WS 走 Upgrade/101；
 *  - enable_http2=1（h2c）：WS 走 RFC 8441 Extended CONNECT。
 *  两者不能在同一明文监听上混用（h1 不可用 Extended CONNECT，h2 不可用
 *  Upgrade）；须在 start 前调用，on_message 为 NULL 则不启用。 */
NL_API void nl_http_server_set_ws_handler(nl_http_server_t* server,
                                          nlh_ws_on_message on_message,
                                          nlh_ws_on_close on_close,
                                          void* user_data);
/** 明文 HTTP 服务端 WS 回调内推送一帧（conn 为回调收到的会话句柄）。 */
NL_API int nl_http_ws_send(void* conn, const void* data, size_t len, int opcode);

NL_API NL_HTTP_DEPRECATED nl_http2_server_t* nl_http2_server_create(int port);
NL_API NL_HTTP_DEPRECATED void nl_http2_server_destroy(nl_http2_server_t* server);
NL_API NL_HTTP_DEPRECATED int nl_http2_server_start(nl_http2_server_t* server);
NL_API NL_HTTP_DEPRECATED void nl_http2_server_stop(nl_http2_server_t* server);
NL_API NL_HTTP_DEPRECATED void nl_http2_server_set_handler(nl_http2_server_t* server, nl_http_handler handler, void* user_data);

NL_API NL_HTTP_DEPRECATED nlh_http_method_t nl_http_request_get_method(const nl_http_request_t* req);
NL_API NL_HTTP_DEPRECATED nl_http_version_t nl_http_request_get_version(const nl_http_request_t* req);
NL_API NL_HTTP_DEPRECATED const char* nl_http_request_get_path(const nl_http_request_t* req);
NL_API NL_HTTP_DEPRECATED const char* nl_http_request_get_header(const nl_http_request_t* req, const char* name);
NL_API NL_HTTP_DEPRECATED const char* nl_http_request_get_body(const nl_http_request_t* req);
NL_API NL_HTTP_DEPRECATED size_t nl_http_request_get_body_size(const nl_http_request_t* req);

NL_API NL_HTTP_DEPRECATED void nl_http_response_set_status(nl_http_response_t* resp, int status);
NL_API NL_HTTP_DEPRECATED void nl_http_response_set_header(nl_http_response_t* resp, const char* name, const char* value);
NL_API NL_HTTP_DEPRECATED void nl_http_response_set_body(nl_http_response_t* resp, const char* body, size_t len);
NL_API NL_HTTP_DEPRECATED void nl_http_response_set_file(nl_http_response_t* resp, const char* path, size_t size);

/* ============================================================
 * 短名转接层（nlh_*）：与原长名一一对应、签名完全一致、无告警
 *
 * 实现在 src/http/netleaf_http_shortnames.c，随核心库 netleaf_core 导出。
 * 推荐新代码一律使用下列短名；原长名保留 deprecated 仅作过渡。
 * ============================================================ */
NL_API nl_http_server_t* nlh_server_create(int port);
NL_API void nlh_server_destroy(nl_http_server_t* server);
NL_API int nlh_server_start(nl_http_server_t* server);
NL_API void nlh_server_stop(nl_http_server_t* server);
NL_API void nlh_server_set_handler(nl_http_server_t* server, nl_http_handler handler, void* user_data);
NL_API void nlh_server_enable_http2(nl_http_server_t* server, int enable);
NL_API void nlh_server_set_ws_handler(nl_http_server_t* server,
                                      nlh_ws_on_message on_message,
                                      nlh_ws_on_close on_close,
                                      void* user_data);
NL_API int  nlh_ws_send(void* conn, const void* data, size_t len, int opcode);

NL_API nl_http2_server_t* nlh_h2_create(int port);
NL_API void nlh_h2_destroy(nl_http2_server_t* server);
NL_API int nlh_h2_start(nl_http2_server_t* server);
NL_API void nlh_h2_stop(nl_http2_server_t* server);
NL_API void nlh_h2_set_handler(nl_http2_server_t* server, nl_http_handler handler, void* user_data);

NL_API nlh_http_method_t nlh_req_method(const nl_http_request_t* req);
NL_API nl_http_version_t nlh_req_version(const nl_http_request_t* req);
NL_API const char* nlh_req_path(const nl_http_request_t* req);
NL_API const char* nlh_req_header(const nl_http_request_t* req, const char* name);
NL_API const char* nlh_req_body(const nl_http_request_t* req);
NL_API size_t nlh_req_body_size(const nl_http_request_t* req);

NL_API void nlh_resp_status(nl_http_response_t* resp, int status);
NL_API void nlh_resp_header(nl_http_response_t* resp, const char* name, const char* value);
NL_API void nlh_resp_body(nl_http_response_t* resp, const char* body, size_t len);
/** 以文件内容作为响应体（等价于 TransmitFile/sendfile 语义，但适用于 TLS）。
 *  size 为文件字节数，用于生成 Content-Length；正文由传输层分块发送。
 *  v3.1.0：文件不存在/不可读时自动改回 404 + 空正文（不再发 200 后挂死）。 */
NL_API void nlh_resp_file(nl_http_response_t* resp, const char* path, size_t size);

#ifdef NL_HTTPS_ENABLE
/**
 * 创建 HTTP/1.1 客户端连接。
 * - cfg != NULL：执行 TLS 握手（HTTPS）；TLS 后端不可用时返回 NULL。
 * - cfg == NULL：明文 HTTP 连接（v3.1.0 起支持），不依赖 TLS 后端。
 * @return 句柄；NULL = 失败
 * 连接成功后设置读写超时（默认 30 秒，可用环境变量
 * NETLEAF_HTTP_CLIENT_TIMEOUT_MS 以毫秒覆盖）；nlh_client_request 在未读到
 * 任何响应字节（对端关闭/读超时）时返回负值，不再返回 200；请求读取中发生
 * 读错误/超时（即使已收到部分字节）同样返回负值。nlh_client_request 另有请求
 * 总时限（默认 60 秒，可用 NETLEAF_HTTP_CLIENT_TOTAL_TIMEOUT_MS 以毫秒覆盖，
 * <=0 表示不限制总时长）。
 */
NL_API nl_http_client_t* nlh_client_connect(const char* host, int port,
                                            const nl_http_tls_client_cfg_t* cfg);
NL_API void nlh_client_close(nl_http_client_t* client);
/**
 * 发送 HTTP/1.1 请求并读取响应到 out_buf。
 * 注意：out_buf 中是原始响应（状态行 + 响应头 + \\r\\n\\r\\n + body），
 * 需自行按 \\r\\n\\r\\n 切割；可用 nlh_resp_body_offset 求 body 起点。
 * @return 200..599 = HTTP 状态码；负数 = 错误（NL_HTTP_TLS_UNAVAILABLE 等）
 */
NL_API int nlh_client_request(nl_http_client_t* client,
                               const char* method,
                               const char* path,
                               const char* body, size_t body_len,
                               char* out_buf, size_t out_buf_size,
                               size_t* out_body_len);
/**
 * 第206轮：流式裸收发（WebSocket / 自定义协议等非"请求-响应"场景；
 * nlh_client_request 一发一收的模型不适用，且 101 之后连接不再是 HTTP）。
 * write 循环发完全部字节（TLS 单次约 16KB 上限内部消化）；
 * read 最多读 len 字节，>0 = 读到字节数，<=0 = 对端关闭/错误；收发等待上限为
 * 连接时设定的读写超时（默认 30 秒，环境变量可覆盖），TLS 经非阻塞等待循环实现。
 * 与 nlh_client_request 共用同一连接句柄，勿与之混用于同一请求周期。
 */
NL_API int nlh_client_write(nl_http_client_t* client, const void* data, size_t len);
NL_API int nlh_client_read(nl_http_client_t* client, void* buf, size_t len);
#endif /* NL_HTTPS_ENABLE */

/**
 * 求原始响应（nlh_client_request 的 out_buf 内容）中 body 的起始偏移：
 * 即首个 \\r\\n\\r\\n 之后的位置；未找到头结束符时返回 0。
 * 用法：body = raw + nlh_resp_body_offset(raw, raw_len)。
 */
NL_API size_t nlh_resp_body_offset(const char* raw, size_t len);

#ifdef __cplusplus
}
#endif

#endif
