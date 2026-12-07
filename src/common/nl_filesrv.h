/*
 * nl_filesrv.h - 文件服务辅助（平台无关，一份实现）
 *
 * 第192轮去重：三平台 netleaf_*.c 中各有一份几乎相同的
 * get_file_extension / get_mime_type / read_file / send_http_response /
 * send_http_error / send_418_response / is_april_fools_day，
 * 现收敛为本模块。三平台通过 #define 别名映射旧名，调用点零改动。
 *
 * fd 统一为 intptr_t（Windows 内部转 SOCKET，POSIX 转 int）；
 * 统一返回 0（历史实现的返回值无任何调用方使用）。
 */
#ifndef NL_FILESRV_H
#define NL_FILESRV_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 从文件名中提取扩展名（不含 '.'，写入 ext 且 NUL 结尾） */
void nl_filesrv_ext(const char* filename, char* ext, size_t cap);

/* 扩展名 → MIME 类型（未知时回退 application/octet-stream） */
const char* nl_filesrv_mime(const char* ext);

/*
 * 读取整个文件到内存（size+1 字节，末字节置 0，便于当 C 字符串用）。
 * 成功返回堆指针（调用方 free），失败返回 NULL。
 */
char* nl_filesrv_read(const char* path, size_t* out_size);

/* 发送 200 + Content-Type + 正文（Connection: close）。恒返回 0。 */
int nl_filesrv_send_response(intptr_t fd, const char* content_type,
                             const char* content, size_t len);

/*
 * 同上，但 Connection 头按 keepalive 条件生成（keep-alive / close）。
 * legacy worker 池 keep-alive 复用连接时用：声明 keep-alive 的响应
 * 不得带 close 头，否则客户端下一次请求前即关闭。
 */
int nl_filesrv_send_response_ka(intptr_t fd, const char* content_type,
                                const char* content, size_t len,
                                int keepalive);

/* 发送错误页（HTML，Content-Length 与三平台旧实现保持一致）。恒返回 0。 */
int nl_filesrv_send_error(intptr_t fd, int status_code, const char* message);

/*
 * 对端地址格式化为 "ip:port" 写入 buf（日志上下文用）。
 * 对端不可用时写 "?"。返回 buf（绝不为 NULL）。
 */
const char* nl_filesrv_peer_str(intptr_t fd, char* buf, size_t cap);

/* 418 彩蛋页。恒返回 0。 */
int nl_filesrv_send_teapot(intptr_t fd);

/* 4 月 1 日（本地时区）返回 1，否则 0 */
int nl_filesrv_is_teapot_day(void);

/* ---- 三平台同构访问日志/连接警报的统一出口（调用点一行，文案单点维护） ---- */

/* 正常请求 INFO：方法 路径 -> 状态码, 响应字节 <- 对端
 * （状态码取响应首行 "HTTP/1.1 NNN"，非 HTTP 响应记 0；method 为 NL_METHOD_* 枚举） */
void nl_filesrv_log_request(intptr_t fd, int method, const char* path,
                            const char* resp, size_t resp_len);

/* 垃圾请求 WARN：400 + 首行预览（64B，控制字符转 '.'）+ 对端 */
void nl_filesrv_log_bad_request(intptr_t fd, const char* buf, size_t len);

/* 半开连接 WARN：请求未收齐字节数 + 对端 */
void nl_filesrv_log_half_open(intptr_t fd, size_t bytes);

/* 空连接 WARN：连上即断（未收到任何请求） */
void nl_filesrv_log_empty(intptr_t fd);

/* 引擎路由分发 INFO：方法 路径 <- 对端 (route N)（method 为请求行原文字符串） */
void nl_filesrv_log_dispatch(intptr_t fd, const char* method, const char* path,
                             int route_type);

#ifdef __cplusplus
}
#endif

#endif /* NL_FILESRV_H */
