/*
 * nl_ws_tls.h - 第205轮 WSS：WebSocket over TLS 的运行时后端（平台无关）
 *
 * 设计说明：core 只持有 WS 协议；"把 core WS 变成 WSS"的 TLS 传输由
 * netleaf_https 扩展（辅助 tls2/tls3）提供。core 不直接链接 TLS 扩展库
 * （避免与 tls2/tls3 的循环依赖），而是在运行时经扩展系统查找 https
 * 扩展导出的 TLS 会话函数（nlh_tls_conn_accept/read/write/free）。
 * https 扩展未加载时 nl_ws_tls_load() 返回 -1，WS 保持明文。
 *
 * 证书 / 私钥路径一律由调用方传入（PEM 文件路径），本模块不硬编码任何
 * 密钥材料。未启用 TLS（conn == NULL）时 IO 走明文 socket，行为与明文
 * 完全一致。
 */
#ifndef NL_WS_TLS_H
#define NL_WS_TLS_H

#include <stdint.h>

/* 每连接一个 TLS 上下文（不透明句柄） */
typedef struct nl_ws_tls_conn nl_ws_tls_conn_t;

/* TLS 服务端握手超时（毫秒），与 nlh_tls_server_* 的 10s 口径一致 */
#define NL_WS_TLS_HS_TIMEOUT_MS 10000

/*
 * 进程内一次性加载 TLS 后端（幂等，线程安全）。
 * 返回 0=可用，-1=不可用（后端库缺失 / 符号缺失）。
 * 需在 nl_ws_server_enable_tls() 内部调用，通常无需直接使用。
 */
int nl_ws_tls_load(void);

/*
 * 每连接一次：创建 TLS 服务端 ctx → configure(is_server=1, cert/key) →
 * 阻塞式 TLS 握手（与现有 ws 客户端线程模型一致）。
 * 成功返回连接句柄；失败返回 NULL（不关闭 sock，由调用方关闭）。
 * 前置条件：nl_ws_tls_load() 已返回 0。
 */
nl_ws_tls_conn_t* nl_ws_tls_accept(uintptr_t sock,
                                   const char* cert_file,
                                   const char* key_file);

/* 释放 TLS ctx 与句柄（不关闭 socket）。NULL 安全。 */
void nl_ws_tls_release(nl_ws_tls_conn_t* conn);

/*
 * 统一读 / 写：conn == NULL 时走明文 socket（与未 enable TLS 完全一致），
 * 非空时走 TLS。返回 >0 字节数；<=0 表示失败 / 对端关闭。
 * TLS 发送内部循环处理部分写（mbedTLS 单次写约 16KB 上限）。
 * sock 为平台 socket 句柄（POSIX 为 fd，Windows 为 SOCKET）。
 */
int nl_ws_io_recv(nl_ws_tls_conn_t* conn, uintptr_t sock, void* buf, int len);
int nl_ws_io_send(nl_ws_tls_conn_t* conn, uintptr_t sock, const void* buf, int len);

#endif /* NL_WS_TLS_H */
