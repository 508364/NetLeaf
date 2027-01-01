#ifndef NETLEAF_H
#define NETLEAF_H 1

/**
 * @file netleaf.h
 * @brief NetLeaf 主头文件 v2.4.0
 * @date 2026-09-18
 */

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "netleaf_module.h"

// Version macros
#define NETLEAF_VERSION "3.1.2-01/01-10f"
#define NETLEAF_VERSION_MAJOR 3
#define NETLEAF_VERSION_MINOR 1
#define NETLEAF_VERSION_PATCH 2

// Network types
typedef enum {
    NL_NET_TCP,
    NL_NET_UDP
} nl_net_type_t;

// Protocol types
typedef enum {
    NL_PROTO_TCP,
    NL_PROTO_HTTP,
    NL_PROTO_WEBSOCKET,
    NL_PROTO_MQTT,
    NL_PROTO_UDP
} nl_proto_t;

// Protocol types (legacy alias for compatibility)
typedef nl_proto_t nl_protocol_t;

// HTTP method types（核心 web / router API 专用，如 nl_http_handler_t 的方法入参）。
//
// 命名说明（v2.4.2）：优化层 HTTP 客户端/服务端的方法枚举已更名为
// nlh_http_method_t（见 include/optimize/netleaf_http.h），与本类型区分。
// 两个头此前各自定义同名 nl_http_method_t，同一编译单元同时包含会报
// "conflicting types"；更名后不再重定义，可安全同包包含。
typedef enum {
    NL_METHOD_UNKNOWN = -1,  /* 未知方法（BREW 等）：不误入 GET 路由 */
    NL_METHOD_GET = 0,
    NL_METHOD_POST,
    NL_METHOD_PUT,
    NL_METHOD_DELETE,
    NL_METHOD_PATCH,
    NL_METHOD_HEAD,
    NL_METHOD_OPTIONS,
    NL_METHOD_TRACE,      /* 第205轮：回显请求（message/http） */
    NL_METHOD_CONNECT     /* 第205轮：隧道/未实现时回 501 */
} nl_http_method_t;

// HTTP handler type
//
// IMPORTANT: *response ownership contract
// ---------------------------------------------------------------
// After the handler returns, netleaf will call free() on *response
// when *response != NULL.  This means:
//
//   - *response MUST point to heap memory obtained via malloc /
//     calloc / realloc (or equivalent NL-owned allocator).
//   - Passing a string literal, static/global char array, or any
//     non-heap pointer will cause netleaf to call free() on an
//     invalid pointer, which is undefined behaviour (typically
//     "free(): invalid pointer" and process crash).
//   - To return no response, set *response = NULL and *response_len = 0.
//
// Example:
//     char* html = malloc(256);
//     int n = snprintf(html, 256, "OK path=%s", path);
//     *response = html;
//     *response_len = (size_t)n;
//
//     // or simply: *response = NULL; *response_len = 0;
typedef void (*nl_http_handler_t)(const char* path, nl_http_method_t method, const char* body, size_t body_size, char** response, size_t* response_len, void* userdata);

// Request handler type (legacy alias)
typedef nl_http_handler_t nl_request_handler;

// UDP message handler type
typedef void (*nl_udp_message_handler)(const char* data, size_t len, void* userdata);

// UDP v2 message handler type (BUG-201)
//   - peer_addr  : 对端 IPv4 地址字符串（"192.168.1.1"）
//   - peer_port  : 对端端口（网络字节序已转换为 host 序）
// 该扩展 API 允许 echo/ack 服务器根据 peer 信息回复数据。
typedef void (*nl_udp_message_handler_v2)(const char* data, size_t len,
                                          const char* peer_addr, int peer_port,
                                          void* userdata);

// Socket descriptor
#ifdef _WIN32
    #include <winsock2.h>
    typedef SOCKET nl_sock_t;
#else
    typedef int nl_sock_t;
#endif

// Maximum path length
#define NL_MAX_PATH 260
#define NL_MAX_URL_LEN 2048
#define NL_MAX_HEADER_LEN 8192
#define NL_MAX_BODY_LEN (1024 * 1024 * 100) // 100MB

// Server configuration
typedef struct {
    const char* host;
    int port;
    nl_net_type_t type;
    int max_connections;
    int timeout_ms;
    bool ssl_enabled;
} nl_server_config_t;

// Client configuration
typedef struct {
    const char* host;
    int port;
    nl_net_type_t type;
    int timeout_ms;
    bool ssl_enabled;
} nl_client_config_t;

// Error codes
typedef enum {
    NL_OK = 0,
    NL_ERROR = -1,
    NL_ENOTSUPPORTED = -2,
    NL_EINVAL = -10,
    NL_ECONNREFUSED = -11,
    NL_ECONNECT = -12,
    NL_EAGAIN = -13,
    NL_ECLOSED = -14,
    NL_ETIMEOUT = -15,
    NL_ENOMEM = -16,
    NL_EADDRINUSE = -17,
    NL_ETOOLARGE = -18,
    NL_EPROTO = -19,
    NL_ENOENT = -20,
    NL_EPARSE = -21,
    NL_ESYNTAX = -22,
    NL_EFILE = -23
} nl_errno_t;

// JSON status type (alias for error codes)
typedef nl_errno_t nl_status_t;

// JSON value types
typedef enum {
    NL_JSON_NULL = 0,
    NL_JSON_BOOL,
    NL_JSON_INT,
    NL_JSON_DOUBLE,
    NL_JSON_STRING,
    NL_JSON_ARRAY,
    NL_JSON_OBJECT
} nl_json_type_t;

// Socket option type
typedef enum {
    NL_OPT_TCP_NODELAY = 0,
    NL_OPT_TCP_KEEPALIVE,
    NL_OPT_SO_SNDBUF,
    NL_OPT_SO_RCVBUF,
    NL_OPT_SO_REUSEADDR,
    NL_OPT_SO_REUSEPORT,
    NL_OPT_SO_BROADCAST,
    NL_OPT_CONCURRENCY,     /**< 并发度 (1..64), default 4; TCP/HTTP/WEBSOCKET.
                                 Windows: IOCP 完成线程数（worker 池已废弃）；
                                 Linux/macOS: worker 池大小（须先调用
                                 nl_server_start_workers() 显式启用，默认不建池） */
    NL_OPT_RCVTIMEO_MS,     /**< 6f：客户端 recv 超时（毫秒，SO_RCVTIMEO）。
                                 0=恢复阻塞（默认）；>0 时超时 recv 返回 NL_EAGAIN */
    NL_OPT_SNDTIMEO_MS      /**< 6f：客户端 send 超时（毫秒，SO_SNDTIMEO）。
                                 0=恢复阻塞（默认）；>0 时超时 send 返回 NL_EAGAIN */
} nl_socket_option_t;

// Server handle
typedef struct nl_server nl_server_t;

// Client handle
typedef struct nl_client nl_client_t;

// WebSocket handle
typedef struct nl_ws_conn nl_ws_conn_t;

// Linkagg handle
typedef struct nl_linkagg_handle nl_linkagg_handle_t;

// Config handle (internal)
typedef struct nl_config nl_config_t;

// Buffer handle
typedef struct nl_buffer nl_buffer_t;

// Web server handle (for advanced web features)
typedef struct nl_web_server nl_web_server_t;

// Redirect type for web server
typedef enum {
    NL_REDIRECT_PERMANENT = 301,
    NL_REDIRECT_TEMPORARY = 302
} nl_redirect_type_t;

// Error page variables alias (for compatibility)
typedef struct {
    int status_code;
    const char* error_message;
    const char* requested_path;
    const char* suggestion;
    const char* server_version;
    const char* timestamp;
} nl_error_page_vars_t;

// Error page return codes
#define NL_ERROR_PAGE_OK 0
#define NL_ERROR_PAGE_NOT_FOUND -1

// TOML value types
typedef enum {
    NL_TOML_NULL = 0,
    NL_TOML_BOOL,
    NL_TOML_INT,
    NL_TOML_FLOAT,
    NL_TOML_STRING,
    NL_TOML_ARRAY,
    NL_TOML_TABLE
} nl_toml_type_t;

// File server handle
typedef struct nl_file_server nl_file_server_t;

// Router handle
typedef struct nl_router nl_router_t;

// =========================================
// Version Information
// =========================================

/**
 * @brief Get NetLeaf version string
 */
NL_API const char* nl_version_string(void);

/**
 * @brief Get NetLeaf version number
 */
NL_API void nl_version(int* major, int* minor, int* patch);

/**
 * @brief Get NetLeaf major/minor/patch version parts
 */
NL_API int nl_version_major(void);
NL_API int nl_version_minor(void);
NL_API int nl_version_patch(void);

// =========================================
// Server API
// =========================================

/**
 * @brief Create a new server
 * @param config Server configuration
 * @return Server handle or NULL on failure
 */
NL_API nl_server_t* nl_server_create(nl_protocol_t protocol, int port);

/**
 * @brief Start the server
 * @param server Server handle
 * @return NL_OK on success
 */
NL_API int nl_server_start(nl_server_t* server);

/**
 * @brief Stop the server
 * @param server Server handle
 */
NL_API void nl_server_stop(nl_server_t* server);

/**
 * @brief Destroy the server
 * @param server Server handle
 */
NL_API void nl_server_destroy(nl_server_t* server);

/**
 * @brief Set HTTP handler for server
 */
NL_API void nl_server_set_handler(nl_server_t* server, nl_request_handler handler, void* user_data);

/**
 * @brief Set UDP message handler for server
 *
 * Windows 实现说明：接收路径为 16 槽 IOCP 接收环（多条 outstanding
 * WSARecvFrom），handler 同步执行期间其余槽位仍由内核异步填充，
 * 突发 datagram 吸收上限 = 16 个已缓冲包 + socket 队列，显著降低
 * handler 慢时的丢包概率。Linux/macOS 仍为单线程 recvfrom 循环。
 */
NL_API void nl_server_set_udp_handler(nl_server_t* server, nl_udp_message_handler handler, void* user_data);

/**
 * @brief Set UDP v2 message handler for server (BUG-201)
 *
 * 与 nl_server_set_udp_handler 的区别：v2 回调会附带对端
 * IPv4 地址字符串（host-序 int port）作为入参，允许
 * echo / ack 类 UDP 服务器回包到正确的 peer。
 *
 * 与 nl_server_set_udp_handler 互斥：后设的会覆盖先设的。
 * 同时设置了 v1 和 v2 时，v2 优先级更高。
 */
NL_API void nl_server_set_udp_handler_v2(nl_server_t* server, nl_udp_message_handler_v2 handler, void* user_data);

/**
 * @brief Set socket option for server
 */
NL_API int nl_server_set_option(nl_server_t* server, nl_socket_option_t option, int value);

/**
 * @brief Set concurrency level for server
 * @details Windows (TCP/HTTP/WEBSOCKET): IOCP 完成线程数（listener 线程自身
 *          即线程 0，故总完成线程数 = concurrency）；worker 池已彻底废弃。
 *          Linux/macOS: worker 池大小——但仅设置本项**不会**创建池，
 *          须先调用 nl_server_start_workers() 显式启用（默认纯 epoll/kqueue）。
 *          合法范围 1..64，默认 4。UDP 不受此项影响（接收环固定 16 槽）。
 * @see nl_server_start_workers
 */
NL_API int nl_server_set_concurrency(nl_server_t* server, int concurrency);

/**
 * @brief 显式启用 TCP/HTTP/WebSocket 服务的 worker 线程池
 *
 * Linux/macOS 默认不创建任何 worker 线程：listen 事件由 epoll/kqueue 监听线程
 * 就地处理（单线程事件驱动）。只有调用本函数后，nl_server_start 才会按
 * 并发度（nl_server_set_concurrency，默认 4）创建 worker 池。
 * 仅设置并发度而未调用本函数时，仍然走纯 epoll/kqueue 路径。
 * 必须在 nl_server_start 之前调用。
 *
 * Windows 为 IOCP 模型，本就没有 worker 池，调用为无操作。
 *
 * @return NL_OK 成功；NL_EINVAL 参数为空；NL_ERROR 服务器已启动
 */
NL_API int nl_server_start_workers(nl_server_t* server);

/**
 * @brief Get socket option for server
 */
NL_API int nl_server_get_option(nl_server_t* server, nl_socket_option_t option, int* value);

/**
 * @brief Server connection callback
 */
typedef void (*nl_server_connect_cb)(nl_server_t* server, nl_client_t* client, void* userdata);

/**
 * @brief Server disconnect callback
 */
typedef void (*nl_server_disconnect_cb)(nl_server_t* server, nl_client_t* client, void* userdata);

/**
 * @brief Set server callbacks
 */
NL_API void nl_server_set_connect_cb(nl_server_t* server, nl_server_connect_cb cb, void* userdata);
NL_API void nl_server_set_disconnect_cb(nl_server_t* server, nl_server_disconnect_cb cb, void* userdata);

// =========================================
// Client API
// =========================================

/**
 * @brief Create a new client
 * @param config Client configuration
 * @return Client handle or NULL on failure
 */
NL_API nl_client_t* nl_client_create(nl_protocol_t protocol);

/**
 * @brief Connect to server
 * @param client Client handle
 * @param host Host to connect to
 * @param port Port to connect to
 * @return NL_OK on success
 */
NL_API int nl_client_connect(nl_client_t* client, const char* host, int port);

/**
 * @brief Disconnect from server
 * @param client Client handle
 */
NL_API void nl_client_disconnect(nl_client_t* client);

/**
 * @brief Destroy the client
 * @param client Client handle
 */
NL_API void nl_client_destroy(nl_client_t* client);

/**
 * @brief Send data to server
 * @param client Client handle
 * @param data Data to send
 * @param len Data length
 * @return Number of bytes sent or error code
 */
NL_API int nl_client_send(nl_client_t* client, const void* data, size_t len);

/**
 * @brief Receive data from server
 * @param client Client handle
 * @param buf Output buffer
 * @param len Buffer length
 * @return Number of bytes received or error code
 */
NL_API int nl_client_recv(nl_client_t* client, void* buf, size_t len);

/**
 * @brief Send UDP data to specific host
 */
NL_API int nl_client_send_to(nl_client_t* client, const char* host, int port, const void* data, size_t len);

/**
 * @brief Receive UDP data from any host
 */
NL_API int nl_client_recv_from(nl_client_t* client, void* buf, size_t len, char* from_addr, size_t addr_len, int* from_port);

/**
 * @brief Set socket option for client
 */
NL_API int nl_client_set_option(nl_client_t* client, nl_socket_option_t option, int value);

/**
 * @brief Get socket option for client
 */
NL_API int nl_client_get_option(nl_client_t* client, nl_socket_option_t option, int* value);

/**
 * @brief Get client socket fd
 */
NL_API int nl_client_get_fd(nl_client_t* client);

// =========================================
// Config API (Internal)
// =========================================

/**
 * @brief Create config handle
 */
NL_API nl_config_t* nl_config_create(void);

/**
 * @brief Destroy config handle
 */
NL_API void nl_config_destroy(nl_config_t* config);

/**
 * @brief Load config from file
 */
NL_API int nl_config_load(nl_config_t* config, const char* path);

/**
 * @brief Save config to file
 */
NL_API int nl_config_save(nl_config_t* config, const char* path);

// =========================================
// Buffer API
// =========================================

/**
 * @brief Create a new buffer
 */
NL_API nl_buffer_t* nl_buffer_create(size_t capacity);

/**
 * @brief Destroy a buffer
 */
NL_API void nl_buffer_destroy(nl_buffer_t* buffer);

/**
 * @brief Clear a buffer
 */
NL_API void nl_buffer_clear(nl_buffer_t* buffer);

/**
 * @brief Write data to buffer
 */
NL_API size_t nl_buffer_write(nl_buffer_t* buffer, const void* data, size_t len);

/**
 * @brief Read data from buffer
 */
NL_API size_t nl_buffer_read(nl_buffer_t* buffer, void* data, size_t len);

/**
 * @brief Get buffer size
 */
NL_API size_t nl_buffer_size(nl_buffer_t* buffer);

// =========================================
// WebSocket API (use include/optimize/netleaf_websocket.h instead)
// =========================================

/**
 * @brief WebSocket connection handler type
 */
typedef void (*nl_ws_handler)(nl_ws_conn_t* ws, const char* msg, size_t len, void* userdata);

// =========================================
// HTTP API (use include/optimize/netleaf_http.h for full API)
// =========================================

// Note: HTTP types and functions are defined in include/optimize/netleaf_http.h

// =========================================
// MQTT API (Optional - include netleaf_mqtt.h to use)
// =========================================
// To use MQTT functionality, include: #include "netleaf_mqtt.h"
// MQTT module is optional and can be enabled with BUILD_MQTT=ON

// =========================================
// Async API
// =========================================

/**
 * @brief Execute callback in async context
 */
NL_API void nl_async_exec(void (*cb)(void*), void* userdata);

/**
 * @brief Schedule timer callback
 */
NL_API void* nl_timer_create(int interval_ms, void (*cb)(void*), void* userdata);
NL_API void nl_timer_destroy(void* timer);

// =========================================
// Encoding/Decoding API
// =========================================

/**
 * @brief URL encode
 */
NL_API char* nl_url_encode(const char* input);

/**
 * @brief URL decode
 */
NL_API char* nl_url_decode(const char* input);

/**
 * @brief JSON escape
 */
NL_API char* nl_json_escape(const char* input);

/**
 * @brief Parse JSON string, returns json handle (use nl_json_destroy to free)
 */
NL_API void* nl_json_parse(const char* json_str, nl_status_t* error_code, int* error_line, int* error_col);

/**
 * @brief Parse JSON from file, returns json handle (use nl_json_destroy to free)
 */
NL_API void* nl_json_parse_file(const char* file_path, nl_status_t* error_code);

/**
 * @brief Destroy JSON handle
 */
NL_API void nl_json_destroy(void* json);

/**
 * @brief Get JSON value type (nl_json_type_t)
 */
NL_API int nl_json_get_type(void* json);

/**
 * @brief Get JSON boolean value
 */
NL_API int nl_json_get_bool(void* json);

/**
 * @brief Get JSON integer value
 */
NL_API int64_t nl_json_get_int(void* json);

/**
 * @brief Get JSON double value
 */
NL_API double nl_json_get_double(void* json);

/**
 * @brief Get JSON string value
 */
NL_API const char* nl_json_get_string(void* json);

/**
 * @brief Get JSON array element count
 */
NL_API size_t nl_json_array_size(void* json);

/**
 * @brief Get JSON array element by index
 */
NL_API void* nl_json_array_get(void* json, size_t index);

/**
 * @brief Get JSON object member by key
 */
NL_API void* nl_json_object_get(void* json, const char* key);

/**
 * @brief Check whether a JSON object contains a key
 */
NL_API int nl_json_has_key(void* json, const char* key);

/**
 * @brief Serialize a JSON handle to a string (caller frees)
 */
NL_API char* nl_json_stringify(void* json, int pretty);

/**
 * @brief Serialize a JSON handle to a file
 */
NL_API int nl_json_save_file(void* json, const char* file_path, int pretty);

/**
 * @brief Get a human-readable message for a JSON status code
 */
NL_API const char* nl_json_error_message(nl_status_t error_code);

// =========================================
// TOML API
// =========================================

/**
 * @brief Parse TOML string, returns toml handle (use nl_toml_destroy to free)
 */
NL_API void* nl_toml_parse(const char* toml_str, nl_status_t* error_code, int* error_line, int* error_col);

/**
 * @brief Parse TOML from file, returns toml handle (use nl_toml_destroy to free)
 */
NL_API void* nl_toml_parse_file(const char* file_path, nl_status_t* error_code);

/**
 * @brief Destroy TOML handle
 */
NL_API void nl_toml_destroy(void* toml);

/**
 * @brief Get TOML value type (nl_toml_type_t)
 */
NL_API int nl_toml_get_type(void* toml);

/**
 * @brief Get TOML boolean value
 */
NL_API int nl_toml_get_bool(void* toml);

/**
 * @brief Get TOML integer value
 */
NL_API int64_t nl_toml_get_int(void* toml);

/**
 * @brief Get TOML float value
 */
NL_API double nl_toml_get_float(void* toml);

/**
 * @brief Get TOML string value
 */
NL_API const char* nl_toml_get_string(void* toml);

/**
 * @brief Get TOML array element count
 */
NL_API size_t nl_toml_array_size(void* toml);

/**
 * @brief Get TOML array element by index
 */
NL_API void* nl_toml_array_get(void* toml, size_t index);

/**
 * @brief Get TOML table member by key
 */
NL_API void* nl_toml_table_get(void* toml, const char* key);

/**
 * @brief Check whether a TOML table contains a key
 */
NL_API int nl_toml_has_key(void* toml, const char* key);

/**
 * @brief Serialize a TOML handle to a string (caller frees)
 */
NL_API char* nl_toml_stringify(void* toml);

/**
 * @brief Serialize a TOML handle to a file
 */
NL_API int nl_toml_save_file(void* toml, const char* file_path);

/**
 * @brief Get a human-readable message for a TOML status code
 */
NL_API const char* nl_toml_error_message(nl_status_t error_code);

/**
 * @brief Base64 encode
 */
NL_API char* nl_base64_encode(const char* input, size_t len);

/**
 * @brief Base64 decode
 */
NL_API char* nl_base64_decode(const char* input, size_t* out_len);

// =========================================
// Utility API
// =========================================

/**
 * @brief Get system info
 */
typedef struct {
    int cpu_count;
    size_t total_memory;
    size_t free_memory;
    char hostname[256];
} nl_sysinfo_t;

NL_API nl_sysinfo_t nl_get_sysinfo(void);

/**
 * @brief Print server status
 */
NL_API void nl_print_status(nl_server_t* server);

/**
 * @brief Print module information
 */
NL_API void nl_print_modules(void);

// =========================================
// Logging API
// =========================================

/**
 * @brief Log level enumeration
 */
typedef enum {
    NL_LOG_DEBUG = 0,
    NL_LOG_INFO,
    NL_LOG_WARN,
    NL_LOG_ERROR
} nl_log_level_t;

/**
 * @brief Log callback type
 */
typedef void (*nl_log_callback)(nl_log_level_t level, const char* message, void* userdata);

/**
 * @brief Set log level
 */
NL_API void nl_log_set_level(nl_log_level_t level);

/**
 * @brief Publish a synchronous log callback and its userdata as a pair.
 * Replacing a callback does not wait for earlier invocations. Keep the old
 * callback and userdata valid until all earlier logging calls have returned.
 */
NL_API void nl_log_set_callback(nl_log_callback callback, void* userdata);

/**
 * @brief Get current log level
 */
NL_API nl_log_level_t nl_log_get_level(void);

/**
 * @brief 开启/关闭日志文件 sink（平台无关统一日志系统）
 *
 * 设置后每条通过级别过滤的日志会同步追加写入指定文件
 * （无论是否设置了 callback），格式与 stderr 一致（不含颜色）：
 *   [级别] [T线程ID] [YYYY-MM-DD HH:MM:SS.mmm] 消息
 *
 * stderr 输出在控制台下会按级别着色（DEBUG 青 / INFO 绿 / WARN 黄 /
 * ERROR 红）；文件 sink 永不着色，保证落盘内容可被 grep/解析。
 *
 * @param path      文件路径；NULL 或空串关闭文件 sink
 * @param max_bytes 单文件大小上限（字节），达到后轮转；0 表示不轮转
 * @param keep      轮转保留的历史文件个数（path.1 .. path.N），
 *                  超出的最旧文件被删除；<0 按 0 处理
 * @return NL_OK 成功（含关闭）；NL_ERROR 打开文件失败
 *
 * 轮转链示例（keep=2）：写满 -> path 变 path.1，原 path.1 变 path.2，
 * 原 path.2 被删除，重新打开 path 继续写。
 */
NL_API int nl_log_set_file(const char* path, size_t max_bytes, int keep);

/**
 * @brief 关闭日志文件 sink（等价于 nl_log_set_file(NULL, 0, 0)）
 */
NL_API void nl_log_close_file(void);

/**
 * @brief 输出一行 INFO 访问日志（异步批量，第108轮）。
 *
 * 与 nl_log(INFO,...) 字节格式一致，但热路径只入有界环、由后台线程
 * 按 5ms 批量写 stderr/文件（P0-2：每请求同步 write 在 Windows 压测下
 * 使 QPS 掉至 1/8）。设置了 callback 时退化为同步分发（保持既有语义）；
 * ERROR/WARN 等其他日志始终同步。line 为 "路径 方法"，输出行尾随 status。
 */
NL_API void nl_log_acc(const char* line, int status);

/**
 * @brief 异步输出一条已格式化的 INFO 访问日志正文（不含前缀/时间戳）。
 *
 * 与 nl_log(INFO, "%s", line) 的正文输出一致，但走访问日志有界环，
 * 由后台线程批量落盘。用于 legacy/worker 等自带完整访问行字段的路径
 * （方法/路径/状态码/字节数/对端地址），避免每请求同步 write。
 * 当前级别高于 INFO 时忽略；回调模式下退化为同步分发。
 */
NL_API void nl_log_acc_line(const char* line);

/**
 * @brief 排空异步访问日志缓冲（测试断言前 / 进程退出钩子）。
 * 返回时调用时刻前写入的访问日志行已全部落到 sink。
 */
NL_API void nl_log_flush(void);

/**
 * @brief Log a message
 */
NL_API void nl_log(nl_log_level_t level, const char* format, ...);

/**
 * @brief 设置当前线程的日志来源（输出行最前的 [source]），NULL/空复位为 core
 */
NL_API void nl_log_set_source(const char* source);

/**
 * @brief 查询当前线程日志来源（永远非 NULL，未设置返回 "core"）
 */
NL_API const char* nl_log_get_source(void);

/**
 * @brief 按扩展识别 id 设置当前线程日志来源（扩展接入接口）。
 *
 * 与 nl_extension 注册表联动：ext_id 必须是已注册扩展的 library_id，
 * 否则拒绝（NL_ERROR）且不改变当前来源。接入后该线程日志行最前
 * 输出 [ext_id]。
 *
 * @param ext_id 扩展识别 id（如 "https"、"lang"）
 * @return NL_OK 成功；NL_ERROR id 为空或未注册
 */
NL_API int nl_log_set_source_ext(const char* ext_id);

/**
 * @brief 输出英文原文日志，并在 lang 扩展可用且当前语言注册了 code 译文时，
 *        紧跟输出一条本地化译文行（同 level）。
 *
 * 设计约定（安全边界）：lang 只能"追加"译文，英文原文恒定输出、不可被扩展
 * 篡改。时机判定：lang 未加载 / 词条未注册 / 译文与原文相同（如 en_us）时
 * 只输出原文一行。
 *
 * @param level   日志级别
 * @param code    词条 code（NL_LOGMSG_*，见 src/common/nl_log_lang.h）
 * @param format  英文 printf 模板；注册的译文模板必须与其占位同构
 */
NL_API void nl_log_localized(nl_log_level_t level, int code, const char* format, ...);

/**
 * @brief Log debug message
 */
NL_API void nl_log_debug(const char* format, ...);

/**
 * @brief Log info message
 */
NL_API void nl_log_info(const char* format, ...);

/**
 * @brief Log warning message
 */
NL_API void nl_log_warn(const char* format, ...);

/**
 * @brief Log error message
 */
NL_API void nl_log_error(const char* format, ...);

// =========================================
// Debug API
// =========================================

/**
 * @brief Enable/disable debug mode
 */
NL_API void nl_debug_enable(int enable);

/**
 * @brief Check if debug mode is enabled
 */
NL_API int nl_debug_is_enabled(void);

// =========================================
// Memory/RAM Info API
// =========================================

/**
 * @brief RAM unit enumeration
 */
typedef enum {
    NL_RAM_UNIT_BINARY = 1024,      // Binary units (1024 bytes)
    NL_RAM_UNIT_DECIMAL = 1000      // Decimal units (1000 bytes)
} nl_ram_unit_t;

/**
 * @brief Get RAM information
 */
typedef struct {
    size_t total;
    size_t free;
    size_t used;
    double usage_percent;
} nl_ram_info_t;

NL_API nl_ram_info_t nl_get_ram_info(nl_ram_unit_t unit);

// =========================================
// Web Server API (Internal)
// =========================================

/**
 * @brief Create WebSocket connection handle
 */
NL_API nl_ws_conn_t* nl_ws_conn_create(int sock);

/**
 * @brief Create system info
 */
NL_API nl_sysinfo_t nl_sys_info_create(void);

/**
 * @brief Create a web server
 */
NL_API nl_web_server_t* nl_web_create(int port);

/**
 * @brief Destroy a web server
 */
NL_API void nl_web_destroy(nl_web_server_t* server);

/**
 * @brief Set web server encoding
 */
NL_API void nl_web_set_encoding(nl_web_server_t* server, const char* encoding);

/**
 * @brief Validate whether an encoding name is supported by the web layer
 * @param encoding Encoding name, e.g. "UTF-8" / "GBK" / "GB2312" / "GB18030" / "BIG5"
 *                 (case-insensitive; NULL returns 0)
 * @return 1 if supported, 0 otherwise
 */
NL_API int nl_web_validate_encoding(const char* encoding);

/**
 * @brief Get route count
 */
NL_API int nl_web_get_route_count(nl_web_server_t* server);

/**
 * @brief Start a web server
 */
NL_API int nl_web_start(nl_web_server_t* server);

/**
 * @brief Stop a web server
 */
NL_API void nl_web_stop(nl_web_server_t* server);

/**
 * @brief Dynamically set the web worker pool target size
 * @details High-load tuning: sizes the dynamic worker thread pool. 0 disables
 *          the pool (falls back to the accept thread); values > 64 are capped.
 *          Apply before nl_web_start for the current start, or before a
 *          restart for an already-started server. Returns 0 on success, -1 on
 *          a NULL server.
 */
NL_API int nl_web_set_worker_count(nl_web_server_t* server, int target);

/**
 * @brief P6: Set the number of epoll engine instances (SO_REUSEPORT).
 * @details 0 = auto (第188轮): the instance count scales dynamically with load
 *          between 1 and min(logical CPUs, 32) — extra instances are started
 *          under high load and retired after ~10s of sustained idleness.
 *          > 0 = fixed instance count (no scaling).
 *          Values > 128 are capped. Apply before nl_web_start.
 *          Linux and macOS support multi-instance; Windows falls back to its
 *          IOCP worker threads (this call is a no-op there).
 */
NL_API int nl_web_set_engine_threads(nl_web_server_t* server, int n);

/**
 * @brief P6: Set the total connection budget across all engine instances.
 * @details 0 = auto (ncpu*64). Divided evenly by engine_count.
 *          Apply before nl_web_start.
 */
NL_API int nl_web_set_max_conns(nl_web_server_t* server, int total);

/**
 * @brief P7: Set idle connection timeout in milliseconds (slowloris defense).
 * @details 0 or negative = default 30000 ms (30 s). Connections idle longer
 *          than this are reclaimed by the engine event loop.
 *          Apply before nl_web_start.
 */
NL_API int nl_web_set_idle_timeout(nl_web_server_t* server, int ms);

/**
 * @brief P5: Force fallback to legacy worker pool instead of the epoll engine.
 * @details enable=1 keeps the old worker-pool code path; enable=0 (default)
 *          uses the epoll data-driven engine. Transition switch for rollback.
 *          Apply before nl_web_start.
 */
NL_API int nl_web_force_legacy_pool(nl_web_server_t* server, int enable);

/* ---------------- 宿主响应回调（端点 / 设置的头 / 数据 / 来自哪里） ---------------- */

/**
 * @brief 宿主（上游/本地路由）响应快照，回调参数。
 * @details 指针仅在回调返回前有效；需要保留请自行拷贝。
 *          流式发送的 body（如 FILE sendfile）data 为 NULL、data_len 为总长度。
 */
typedef struct nl_host_response {
    const char* endpoint;   /**< 端点：请求路径（含 query） */
    const char* headers;    /**< 设置的头：按白名单过滤后的 "Name: Value\r\n" 连续块 */
    size_t headers_len;     /**< headers 字节长（上限 8192，超出截断） */
    const char* data;       /**< 数据：body（内存可得时；流式发送时为 NULL） */
    size_t data_len;        /**< 数据长度（流式时为总长度，未知为 0） */
    const char* origin;     /**< 来自哪里①：上游地址（host:port）或 "local" */
    const char* route;      /**< 来自哪里②：路由信息（"路径 类型"，如 "/api PROXY"） */
} nl_host_response_t;

typedef void (*nl_host_response_cb)(const nl_host_response_t* resp, void* user);

/**
 * @brief 注册宿主响应回调：每次响应完成时推送一次（所有响应，含本地路由与代理转发）。
 * @details cb=NULL 注销。线程安全由调用方保证（建议在 nl_web_start 前设置）。
 */
NL_API int nl_web_set_host_response_cb(nl_web_server_t* server, nl_host_response_cb cb, void* user);

/**
 * @brief 设置"只看哪些头"白名单（响应头过滤，大小写不敏感）。
 * @details names=NULL 或 count<=0 清除白名单（返回全部头）。每元素如 "Content-Type"。
 *          仅影响回调的 headers 字段，不改变实际发送的响应。
 */
NL_API int nl_web_set_response_header_filter(nl_web_server_t* server, const char* const* names, int count);


/**
 * @brief 监听地址族模式（IPv4 / IPv6 / 双栈）
 */
typedef enum {
    NL_WEB_LISTEN_DUAL = 0,  /**< 显式双栈通配监听，失败回退 IPv4 */
    NL_WEB_LISTEN_V4   = 1,  /**< 仅 IPv4 */
    NL_WEB_LISTEN_V6   = 2,  /**< 仅 IPv6（IPV6_V6ONLY=1，不做 IPv4 回退） */
    NL_WEB_LISTEN_ALL  = 3   /**< 所有 IPv4 和 IPv6 地址共用一个端口，双栈不可用则启动失败 */
} nl_web_listen_mode_t;

/**
 * @brief 设置监听地址族模式，须在 nl_web_start 之前调用。
 * @details 不配置时仅监听 127.0.0.1。仅明确设置模式时仍监听该族所有地址。
 *          NETLEAF_LISTEN_MODE=v4|v6|dual|all，兼容 NETLEAF_LISTEN_IPV6=0。
 *          ALL 不与具体 IP 或 MAC 同时使用；DUAL 允许回退到仅 IPv4。
 * @return NL_OK / NL_EINVAL
 */
NL_API int nl_web_set_listen_mode(nl_web_server_t* server, nl_web_listen_mode_t mode);

/** 启动前指定 IPv4/IPv6 数字地址，NULL 清除。显式地址族须匹配。 */
NL_API int nl_web_set_bind_address(nl_web_server_t* server, const char* address);
/** 启动前按 MAC 选网卡的本地 IP（非二层过滤），NULL 清除。格式 aa:bb:cc:dd:ee:ff
 * 或 aa-bb-cc-dd-ee-ff。仅 MAC 默认 IPv4；同时指定 IP 时须属于该网卡。
 * 无可用匹配地址则启动失败，绝不改绑通配地址。 */
NL_API int nl_web_set_bind_mac(nl_web_server_t* server, const char* mac);

/**
 * @brief Add a route to web server
 */
NL_API int nl_web_add_route(nl_web_server_t* server, const char* path, const char* content, const char* content_type);

/**
 * @brief Remove a route from web server
 */
NL_API int nl_web_remove_route(nl_web_server_t* server, const char* path);

/**
 * @brief Add HTML content to web server
 */
NL_API void nl_web_add_html(nl_web_server_t* server, const char* path, const char* html);

/**
 * @brief Add HTTP 302 redirect
 */
NL_API void nl_web_add_redirect_302(nl_web_server_t* server, const char* path, const char* target_url);

/**
 * @brief Add HTTP redirect (alias of nl_web_add_redirect_302, 三平台可用)
 */
NL_API void nl_web_add_redirect(nl_web_server_t* server, const char* path, const char* target_url);

/* ------------------------------------------------------------------
 * 第206轮：WebSocket 进入 Web 引擎（HTTP 与 WS 同端口）
 *
 * 注册 WS 端点后，同一监听端口上：
 *   - 普通 GET 该 path 未带 Upgrade 头 → 按普通路由处理（WS 路由本身
 *     无内容实体，plan 查表未命中回 404，与现状一致）；
 *   - 带合法 WS 升级头（Upgrade: websocket + Connection: upgrade +
 *     Sec-WebSocket-Key）→ 回 101 Switching Protocols 并切换进帧阶段，
 *     后续帧经回调派发；升级后连接脱离 HTTP 状态机（不再 keep-alive 复用）。
 *
 * conn 为引擎连接句柄（opaque，仅回调期间有效，回调返回后失效）。
 * opcode 取值见 include/optimize/netleaf_websocket.h 的 nl_ws_opcode_t：
 *   TEXT=1 / BINARY=2 / CLOSE=8 / PING=9 / PONG=10。
 * 回调在引擎事件循环线程内同步执行（无跨线程并发）。
 * 限制：仅明文 HTTP+WS（TLS/WSS 同端口为另行任务）；legacy 每请求一连接
 * 路径不支持升级（回 404）；单帧入站累积上限 1MB，单帧出站上限 64KB。
 * ------------------------------------------------------------------ */
typedef int  (*nl_web_ws_send_fn)(void* conn, const void* data, size_t len, int opcode);
typedef void (*nl_web_ws_on_message)(void* conn, const void* data, size_t len, int opcode, void* user_data);
typedef void (*nl_web_ws_on_close)(void* conn, void* user_data);

/**
 * @brief 注册 WebSocket 端点（path 精确匹配，自动剥 query）
 * @param on_message 收到 TEXT/BINARY 帧时回调；PING 引擎已自动回 PONG 后
 *                   仍会以 opcode=PING 派发一次（数据为 ping 载荷）。
 * @param on_close   CLOSE 帧与连接关闭（EOF/错误/协议违规）时回调，
 *                   每条连接至多调用一次；可为 NULL。
 * @return NL_OK / NL_EINVAL / NL_ENOMEM
 */
NL_API int nl_web_add_ws(nl_web_server_t* server, const char* path,
                         nl_web_ws_on_message on_message, nl_web_ws_on_close on_close,
                         void* user_data);

/**
 * @brief 回调内推送一帧（服务端帧，不掩码）—— nl_web_ws_send_fn 的可调用形态
 * @param opcode nl_ws_opcode_t 整值（TEXT/BINARY/CLOSE/PING/PONG）
 * @return 0=已发出或已入队（慢客户端由写事件补发），
 *         -1=失败（非 WS 阶段 / 超 64KB / 参数非法 / 缓冲满）
 */
NL_API int nl_web_ws_send(void* conn, const void* data, size_t len, int opcode);

/**
 * @brief Add Vue content to web server
 */
NL_API void nl_web_add_vue(nl_web_server_t* server, const char* path, const char* vue_code);

/**
 * @brief Add JSON content to web server
 */
NL_API void nl_web_add_json(nl_web_server_t* server, const char* path, const char* json);

/**
 * @brief Add HTML content from external file (hot reload)
 * @param server Web server handle
 * @param path URL path (e.g. "/index")
 * @param file_path Path to HTML file
 * @return NL_OK on success, NL_EINVAL/NL_EFILE/NL_ENOMEM on error
 */
NL_API int nl_web_add_html_file(nl_web_server_t* server, const char* path, const char* file_path);

/**
 * @brief Add a data-driven reverse proxy route (http/https/tcp upstream) — **Beta**
 * @note 反向代理引擎目前处于 Beta 阶段，API 与行为可能在后续版本调整。
 *       三平台实现：Linux epoll / macOS kqueue / Windows IOCP（完成端口）。
 *       Windows 采用 IOCP 内核完成端口，**不受 FD_SETSIZE 限制**。
 * @details New short-interface API; upstream may carry an optional scheme
 *          (e.g. "http://host:8080", "https://api.example.com", "tcp://host:6379")
 *          and an optional URI (e.g. "http://backend/v1/"). The matched path is
 *          transparently forwarded to the upstream; when upstream carries a URI,
 *          the matched path is replaced by it (nginx proxy_pass semantics).
 *          Mixed routes supported since v2.4.2：同一 server 内 proxy + static +
 *          content + redirect + file 路由可共存，引擎内部统一处理。
 * @see nl_web_add_proxy_dir
 */
NL_API int nl_web_add_proxy(nl_web_server_t* server, const char* path, const char* upstream);

/* 第205轮 CONNECT：注册允许的隧道目标。host 精确匹配（不区分大小写），
 * port=0 表示任意端口。空名单 = 拒绝所有 CONNECT（默认安全）。
 * 最多 16 条，超出返回 -1。建议 start 前调用。返回 0=ok。 */
NL_API int nl_web_connect_allow(nl_web_server_t* server, const char* host, int port);

/**
 * @brief Add a directory (prefix) reverse proxy route — nginx `location` semantics — **Beta**
 * @note 反向代理引擎目前处于 Beta 阶段，API 与行为可能在后续版本调整。
 *       三平台实现：Linux epoll / macOS kqueue / Windows IOCP。
 * @param server Web server handle
 * @param prefix URL directory prefix，必须以 '/' 开头（e.g. "/api/"）。
 *               前缀边界由尾斜杠控制："/api/" 不匹配 "/apifoo"。
 * @param upstream 上游地址，可选 scheme + 可选 URI
 *                 （e.g. "http://host:8080", "https://api.example.com/v1/",
 *                  "tcp://host:6379"）。
 * @details 目录转发（第195轮）：prefix 下所有请求转发至上游，命中规则为
 *          **精确匹配 > 最长前缀**（nginx location 规则）。
 *          路径改写遵循 nginx proxy_pass 语义：upstream 不带 URI → 完整
 *          原始路径（含 query）原样透传；带 URI（如 ".../v1/"）→ 剥离
 *          命中前缀后拼接 URI，query 原样保留（/api/foo?a=1 → 上游 /v1/foo?a=1）。
 *          与 nl_web_add_proxy 路由可混合共存。
 * @return NL_OK on success, NL_EINVAL（prefix 不以 '/' 开头或 upstream 非法）/
 *         NL_ENOMEM on error
 * @see nl_web_add_proxy
 */
NL_API int nl_web_add_proxy_dir(nl_web_server_t* server, const char* prefix, const char* upstream);

/**
 * @brief Add a directory/file endpoint — 端点即根（第203轮）
 * @param server Web server handle
 * @param prefix URL 端点前缀，必须以 '/' 开头且不能为根 "/"（e.g. "/web"）；
 *               尾部 '/' 会被去掉（"/web/" 与 "/web" 等价）。
 * @param target 磁盘目录或文件的绝对/相对路径。
 * @details 端点下任意路径映射到 target，**target 在端点看来就是根目录**：
 *          - target 为目录：端点 /web 指向 ~/net/web 后，对 /web 而言
 *            ~/net/web 即 / 根，`../` 相对端点根解释并被 clamp ——
 *            `/web/../../x` 等价于端点内 `/x`，既不逃逸出端点目录，
 *            也不允许通过 `../` 跳出端点前缀到达全局路径；
 *          - target 为文件：端点下任意请求都服务该文件（文件即根）。
 *          目录请求无文件时按扩展名猜 Content-Type，目录以 '/' 结尾时
 *          查找 index.html。命中规则：精确匹配 > DIR 端点前缀 > 其它前缀。
 *          与 nl_web_add_html_file（整条 URL 精确匹配的 FILE 路由）不同，
 *          本 API 按前缀接管端点下所有子路径。
 * @return NL_OK on success, NL_EINVAL（prefix/target 非法或为根 "/"）/
 *         NL_ENOMEM on error
 * @see nl_web_add_html_file
 */
NL_API int nl_web_add_dir(nl_web_server_t* server, const char* prefix, const char* target);

/**
 * @brief Enable or disable automatic encoding handling
 */
NL_API void nl_web_enable_auto_encoding(nl_web_server_t* server, int enable);

/**
 * @brief Set the fallback encoding for the web server
 */
NL_API void nl_web_set_fallback_encoding(nl_web_server_t* server, const char* encoding);

/**
 * @brief List registered route paths into the caller-provided array
 */
NL_API int nl_web_list_routes(nl_web_server_t* server, char** paths, int max_paths);

/**
 * @brief Update the content and content type of an existing route
 */
NL_API int nl_web_update_route(nl_web_server_t* server, const char* path, const char* content, const char* content_type);

/**
 * @brief Set the default redirect type (301/302)
 */
NL_API void nl_web_set_redirect_type(nl_web_server_t* server, nl_redirect_type_t type);

/**
 * @brief Get the default redirect type
 */
NL_API nl_redirect_type_t nl_web_get_redirect_type(nl_web_server_t* server);

/**
 * @brief Create error page
 */
NL_API char* nl_render_error_page(const char* template_content, nl_error_page_vars_t* vars);

/**
 * @brief Make error response
 */
NL_API char* nl_make_error_response(int status_code, const char* error_message, const char* requested_path, const char* suggestion);

/**
 * @brief 模板变量替换：把 {{<var>name</var>}} 占位符替换为对应值
 *        （两遍扫描精确容量；调用方 free；template 为 NULL 时返回空串）
 */
NL_API char* nl_substitute_variables(const char* template, const char** vars, const char** values, int count);

// =========================================
// File Server API
// =========================================

NL_API nl_file_server_t* nl_file_server_create(const char* directory, int port);
NL_API void nl_file_server_destroy(nl_file_server_t* server);
NL_API void nl_file_server_stop(nl_file_server_t* server);
NL_API int nl_file_server_start(nl_file_server_t* server);
NL_API void nl_file_server_set_index(nl_file_server_t* server, const char* index_file);
NL_API void nl_file_server_set_easter_egg(nl_file_server_t* server, int enable);

// =========================================
// Router API
// =========================================

NL_API nl_router_t* nl_router_create(void);
NL_API void nl_router_destroy(nl_router_t* router);
NL_API void nl_router_add_route(nl_router_t* router, const char* path, nl_http_method_t method, nl_http_handler_t handler, void* user_data);
NL_API int nl_router_remove_route(nl_router_t* router, const char* path, nl_http_method_t method);
NL_API int nl_router_handle_request(nl_router_t* router, const char* path, nl_http_method_t method, const char* body, size_t body_size, char** response, size_t* response_size);
NL_API void nl_router_set_static_dir(nl_router_t* router, const char* dir);

// =========================================
// Module API
// =========================================

/**
 * @brief Initialize all modules
 */
NL_API int nl_modules_init(void);

/**
 * @brief Shutdown all modules
 */
NL_API int nl_modules_shutdown(void);

/**
 * @brief Get module count
 */
NL_API int nl_get_module_count(void);

/**
 * @brief Get module by type
 */
NL_API nl_module_info_t* nl_get_module(nl_module_type_t type);

// =========================================
// Encoding API
// =========================================

/**
 * @brief Convert encoding
 */
NL_API char* nl_encoding_convert(const char* input, size_t input_len, const char* from_encoding, const char* to_encoding);

/**
 * @brief Get system default encoding
 */
NL_API const char* nl_encoding_get_system_default(void);

/**
 * @brief Detect encoding of input data
 */
NL_API const char* nl_encoding_detect(const char* input, size_t input_len);

/**
 * @brief Output text to console using the given encoding
 */
NL_API void nl_encoding_console_output(const char* text, const char* encoding);

/**
 * @brief Convert HTML buffer to the target encoding (caller frees)
 */
NL_API char* nl_encoding_html_convert(const char* html, size_t html_len, const char* target_encoding);

/**
 * @brief Check whether the input contains simplified Chinese characters
 */
NL_API int nl_encoding_is_simplified_chinese(const char* input, size_t input_len);

/**
 * @brief Check whether the input contains traditional Chinese characters
 */
NL_API int nl_encoding_is_traditional_chinese(const char* input, size_t input_len);

// =========================================
// System Info API
// =========================================

/**
 * @brief Invalidate the system info cache; the next query refreshes it.
 * @details System info strings below are borrowed from the calling thread.
 * They remain valid until that thread refreshes its snapshot or exits.
 * Copy the string before passing it to another thread or retaining it longer.
 */
NL_API void nl_sys_info_clear_cache(void);

/**
 * @brief Get OS name
 */
NL_API const char* nl_sys_info_get_os_name(void);

/**
 * @brief Get system architecture
 */
NL_API const char* nl_sys_info_get_architecture(void);

/**
 * @brief Get CPU model
 */
NL_API const char* nl_sys_info_get_cpu_model(void);

/**
 * @brief Get total RAM in bytes
 */
NL_API int64_t nl_sys_info_get_total_ram(void);

/**
 * @brief Get runtime version
 */
NL_API const char* nl_sys_info_get_runtime_version(void);

/**
 * @brief Check whether the system info module is loaded
 */
NL_API int nl_sys_info_is_loaded(void);

// =========================================
// Logging API
// =========================================

/**
 * @brief Check if a module is available
 * @param module_name Module name (e.g., "autoroute", "autocomplete", "errorpage", "lang", "vue", "mqtt")
 * @return 1 if available, 0 if not
 */
NL_API int nl_module_available(const char* module_name);

/**
 * @brief Get all available modules
 * @param modules Output array of module names
 * @param max_count Maximum number of modules to retrieve
 * @return Number of available modules
 */
NL_API int nl_get_modules(const char** modules, int max_count);

// =========================================
// Lazy Loading API
// =========================================

/**
 * @brief Enable or disable the lazy loading subsystem
 */
NL_API void nl_lazy_enable(int enable);

/**
 * @brief Enable lazy loading for a specific module
 */
NL_API void nl_lazy_enable_module(nl_lazy_module_t module);

/**
 * @brief Disable lazy loading for a specific module
 */
NL_API void nl_lazy_disable_module(nl_lazy_module_t module);

/**
 * @brief Check whether lazy loading is enabled for a module
 */
NL_API int nl_lazy_is_enabled(nl_lazy_module_t module);

/**
 * @brief Clear all cached lazy-loaded data
 */
NL_API void nl_lazy_clear_all_cache(void);

/**
 * @brief Preload a module
 */
NL_API void nl_lazy_preload_module(nl_lazy_module_t module);

/** Mark selected modules stopped and invalidate the system cache if selected. */
NL_API void nl_lazy_stop_module(nl_lazy_module_t module);

/**
 * @brief Get the load status of a module
 */
NL_API nl_lazy_status_t nl_lazy_get_module_status(nl_lazy_module_t module);

/**
 * @brief Check whether a module is loaded
 */
NL_API int nl_lazy_is_module_loaded(nl_lazy_module_t module);

/**
 * @brief Set the lazy loader thread count
 */
NL_API int nl_lazy_set_thread_count(int count);

/**
 * @brief Get the lazy loader thread count
 */
NL_API int nl_lazy_get_thread_count(void);

// =========================================
// Compatibility Macros (v2.2.x series)
// =========================================

// Legacy websocket aliases (use netleaf_websocket.h for full API)
// Note: nl_ws_server_create and nl_ws_client_create are in include/optimize/netleaf_websocket.h

// Legacy http aliases (use netleaf_http.h for full API)
// Note: nl_http_server_create is in include/optimize/netleaf_http.h

#endif // NETLEAF_H
