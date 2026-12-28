/*
 * netleaf_https_session.h - https 扩展 TLS 会话对象（反代上游契约）
 *
 * 宿主通过 nl_extension_get_func_by_id("https", "nlh_tls_conn_wrap") 动态查找，
 * 因此这些符号必须显式导出（NL_API：Windows 下为 dllexport）。
 */
#ifndef NL_HTTPS_SESSION_H
#define NL_HTTPS_SESSION_H

#include "netleaf_http.h"   /* NL_API 导出宏 */

#ifdef __cplusplus
extern "C" {
#endif

/* 在既有 TCP 连接上建立客户端 TLS 会话；失败返回 NULL（绝不降级明文）。
 * 成功后底层 socket 被置为非阻塞，并返回会话句柄。 */
NL_API void* nlh_tls_conn_wrap(int sock, const char* host, const char** out_alpn);

/* 非阻塞握手接口（事件循环驱动）：
 * wrap_nb 只创建会话并置非阻塞；handshake 每次推进一小步，
 * 返回 1=完成，0=需等待（*want: 1=可读 2=可写），-1=失败。
 * 完成后 nlh_tls_conn_alpn() 取出协商结果。 */
NL_API void* nlh_tls_conn_wrap_nb(int sock, const char* host, const char** out_alpn);
NL_API int nlh_tls_conn_handshake(void* conn, int sock, int* want);
NL_API const char* nlh_tls_conn_alpn(void* conn);

/* 在已 accept 的 TCP 连接上完成服务端 TLS 握手；失败返回 NULL（不关闭 socket）。
 * 供 core 的 WS 等协议经 https 扩展契约把明文连接升级为 TLS（WSS）。 */
NL_API void* nlh_tls_conn_accept(int sock, const char* cert_file,
                                 const char* key_file, const char** out_alpn);

/* >0 字节数；0 暂时不可读/写（WANT_*）；<0 EOF/错误。 */
NL_API int nlh_tls_conn_read(void* conn, void* buf, int len);
NL_API int nlh_tls_conn_write(void* conn, const void* buf, int len);

/* 释放会话（不关闭 socket）。 */
NL_API void nlh_tls_conn_free(void* conn);

#ifdef __cplusplus
}
#endif

#endif /* NL_HTTPS_SESSION_H */
