#ifndef NL_HTTP_TLS_BACKEND_H
#define NL_HTTP_TLS_BACKEND_H

/*
 * TLS 后端抽象宏（第207轮抽取：三平台 netleaf_http_tls_*.c 中
 * 完全相同的宏块，此前各复制一份）。
 *
 * 底层 TLS 后端由 NL_HTTPS_USE_TLS3 切换（CMake 编译定义驱动）：
 *   - 未定义：tls2（mbedTLS 2.28.x，TLS 1.0-1.3）
 *   - 定义：  tls3（mbedTLS 3.x，TLS 1.2/1.3）
 * 类型与函数经 NL_HTTPS_TLS_* 统一别名，公共实现只认别名。
 */
#if defined(NL_HTTPS_USE_TLS3)
#define NL_HTTPS_TLS_CTX       nl_tls3_ctx_t
#define NL_HTTPS_TLS_CONFIG    nl_tls3_config_t
#define NL_HTTPS_TLS_OK        NL_TLS3_OK
#define NL_HTTPS_TLS_create    nl_tls3_create
#define NL_HTTPS_TLS_destroy   nl_tls3_destroy
#define NL_HTTPS_TLS_configure nl_tls3_configure
#define NL_HTTPS_TLS_set_hostname nl_tls3_set_hostname
#define NL_HTTPS_TLS_handshake_ex nl_tls3_handshake_ex
#define NL_HTTPS_TLS_send      nl_tls3_send
#define NL_HTTPS_TLS_recv      nl_tls3_recv
#define NL_HTTPS_TLS_is_available nl_tls3_is_available
#define NL_HTTPS_TLS_get_alpn  nl_tls3_get_alpn
#define NL_HTTPS_TLS_set_nonblocking nl_tls3_set_nonblocking
#define NL_HTTPS_TLS_WANT_READ  NL_TLS3_WANT_READ
#define NL_HTTPS_TLS_WANT_WRITE NL_TLS3_WANT_WRITE
#else
#define NL_HTTPS_TLS_CTX       nl_tls2_ctx_t
#define NL_HTTPS_TLS_CONFIG    nl_tls2_config_t
#define NL_HTTPS_TLS_OK        NL_TLS2_OK
#define NL_HTTPS_TLS_create    nl_tls2_create
#define NL_HTTPS_TLS_destroy   nl_tls2_destroy
#define NL_HTTPS_TLS_configure nl_tls2_configure
#define NL_HTTPS_TLS_set_hostname nl_tls2_set_hostname
#define NL_HTTPS_TLS_handshake_ex nl_tls2_handshake_ex
#define NL_HTTPS_TLS_send      nl_tls2_send
#define NL_HTTPS_TLS_recv      nl_tls2_recv
#define NL_HTTPS_TLS_is_available nl_tls2_is_available
#define NL_HTTPS_TLS_get_alpn  nl_tls2_get_alpn
#define NL_HTTPS_TLS_set_nonblocking nl_tls2_set_nonblocking
#define NL_HTTPS_TLS_WANT_READ  NL_TLS2_WANT_READ
#define NL_HTTPS_TLS_WANT_WRITE NL_TLS2_WANT_WRITE
#endif

#endif /* NL_HTTP_TLS_BACKEND_H */
