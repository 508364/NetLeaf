/*
 * nl_http_tls_ws.h — TLS 服务端 WSS 帧阶段公共实现（第206轮抽取）
 *
 * netleaf_http_tls_{linux,macos,windows}.c 三份 97% 重复，本文件把
 * WSS 部分（升级判定 + 帧会话 + 回调内发送）抽为单份，避免协议语义
 * 改动时三处同步。依赖 NL_HTTPS_USE_TLS3 编译定义与 NL_HTTPS_TLS_CTX
 * 类型（由 netleaf_https 目标统一提供，本文件与三平台文件同目标）。
 */
#ifndef NL_HTTP_TLS_WS_H
#define NL_HTTP_TLS_WS_H

#include "netleaf_http.h"

#ifdef NL_HTTPS_ENABLE

/* 合法 WS 升级判定：Upgrade: websocket + Connection 含 upgrade + Key 非空。
 * req 为 parse 成功的请求；供 h1_session 升级分支调用。 */
int nlh_is_ws_upgrade(const nl_http_request_t* req);

/*
 * 101 之后的帧阶段（阻塞 TLS 收发，与 h1 会话同线程模型）。
 * 累积缓冲解析完整帧：PING 自动回 PONG 后派发、CLOSE 回帧后结束、
 * TEXT/BINARY 派发 on_message（conn = TLS 会话句柄，推送用 nlh_tls_ws_send）。
 * 会话结束（EOF/错误/协议违规/CLOSE）统一回调 on_close 恰好一次。
 * 返回 0=会话结束（连接由调用方销毁），-1=参数非法。
 */
int nlh_tls_ws_run(NL_HTTPS_TLS_CTX* tls,
                   nlh_ws_on_message on_message,
                   nlh_ws_on_close on_close,
                   void* user_data);

#endif /* NL_HTTPS_ENABLE */
#endif /* NL_HTTP_TLS_WS_H */
