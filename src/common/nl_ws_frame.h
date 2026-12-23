/*
 * nl_ws_frame.h - 第206轮去重：WebSocket 升级握手与帧解析/构造的纯逻辑（平台无关）
 *
 * 本模块从三份 src/<plat>/optimize/netleaf_websocket_<plat>.c 中抽出其中
 * 完全相同的纯计算部分，供 Linux / Windows / macOS 共用：
 *   - Sec-WebSocket-Accept 计算（复用公共层 nl_sha1 / nl_base64_encode_into，
 *     三份原实现只是对这二者的转发包装，无独立 sha1/base64 代码）
 *   - 101 Switching Protocols 响应头构造（输入升级请求缓冲，输出响应串）
 *   - 客户端帧解析（掩码还原 + 125/126/127 变长 payload）
 *   - 服务端帧构造（FIN + opcode + 三段式长度编码）
 *
 * 设计约束：签名不含 fd / socket / winsock / pthread 等平台类型，输入输出
 * 全部为调用方提供的 buffer + 长度；recv/send IO 与 TLS 接线（nl_ws_io_*）
 * 仍留在各平台文件。算法以 Linux 版为准逐行搬运，保证行为与去重前字节级
 * 一致（101 响应头与帧字节完全相同）。
 *
 * 符号经 NL_WS_API 导出：供 netleaf_core 内部（三平台 websocket 文件）与
 * netleaf_https 扩展（WSS TLS 适配）共用，避免 https 目标再编译一份副本。
 */
#ifndef NL_WS_FRAME_H
#define NL_WS_FRAME_H

#include <stddef.h>

#include "netleaf_websocket.h"   /* nl_ws_opcode_t（纯枚举，无平台依赖） */

/* 跨 DLL 导出控制（同 HTTP internal）：https 扩展复用 core 的 WS 协议实现 */
#if defined(_WIN32)
    #if defined(NL_HTTPS_ENABLE)
        #define NL_WS_API __declspec(dllimport)
    #elif defined(NL_EXPORTS)
        #define NL_WS_API __declspec(dllexport)
    #else
        #define NL_WS_API
    #endif
#else
    #define NL_WS_API
#endif

/* 101 响应缓冲容量（与原三平台实现的 response[512] 一致） */
#define NL_WS_101_RESP_MAX 512

/*
 * 第206轮去重：计算 Sec-WebSocket-Accept = Base64(SHA1(key + magic))。
 * key 为 NUL 结尾的 Sec-WebSocket-Key 值；out 由调用方提供且至少 64 字节，
 * 输出 NUL 结尾的 Accept 值。
 */
NL_WS_API void nl_ws_sec_accept(const char* key, char* out);

/*
 * 第206轮去重：由已读入的 HTTP 升级请求（NUL 结尾）构造 101 响应头（纯内存）。
 * 成功返回 0：out 写入 NUL 结尾的完整响应串，*out_len = strlen(out)；
 * 请求缺少 "Upgrade:" 或 "Sec-WebSocket-Key:"、或参数非法返回 -1。
 */
NL_WS_API int nl_ws_build_101_response(const char* request, char* out,
                                       size_t out_cap, size_t* out_len);

/*
 * 第206轮去重：解析客户端帧（掩码还原 + 125/126/127 变长 payload）。
 * out_cap 为输出缓冲容量（解码循环上限 out_cap-1，与原 BUFFER_SIZE 口径一致）。
 * 数据不足返回 -1；成功返回 0，产出 *out_len（payload 长度）与 *out_opcode。
 */
NL_WS_API int nl_ws_parse_frame(const char* data, size_t len,
                                char* out_data, size_t out_cap,
                                size_t* out_len, nl_ws_opcode_t* out_opcode);

/*
 * 第206轮去重：构造服务端帧（FIN=1 + opcode，payload 长度 7/16/64 位三段式）。
 * out_frame 由调用方提供，*out_len 输出帧总字节数。
 */
NL_WS_API void nl_ws_build_frame(const char* data, size_t len,
                                 nl_ws_opcode_t opcode,
                                 char* out_frame, size_t* out_len);

/* ------------------------------------------------------------------
 * 传输无关的 WS 服务端帧会话（core WS 协议层，HTTP/1.1 WS、HTTPS/WSS、
 * HTTP/2 WebSocket（RFC 8441 Extended CONNECT）共用）
 *
 * netleaf_https 只提供 TLS 传输回调（recv/send，经 tls2/3 实现），帧缓冲、
 * 掩码/长度解析、PING/PONG/CLOSE 处理与 TEXT/BINARY 派发全部在 core 完成。
 * H2 场景由 h2 DATA 帧载荷驱动 nl_ws_session_feed()，发送经 DATA 帧回调。
 * ------------------------------------------------------------------ */
typedef struct nl_ws_stream {
    void* ctx;
    long (*recv)(void* ctx, char* buf, size_t len);   /* >0 字节数；<=0 关闭/错误 */
    int  (*send)(void* ctx, const char* data, size_t len); /* 0 成功；<0 失败 */
} nl_ws_stream_t;

typedef void (*nl_ws_session_on_message)(void* conn, const void* data, size_t len,
                                         int opcode, void* user_data);
typedef void (*nl_ws_session_on_close)(void* conn, void* user_data);

/* 单帧入站上限（与引擎 WS 一致） */
#define NL_WS_SESSION_MAX_FRAME (1024 * 1024)

/* 已建立的 WS 会话（push 模型：H2 DATA 帧或 H1 socket 读入后喂给 feed） */
typedef struct nl_ws_session nl_ws_session_t;
struct nl_ws_session {
    /* 发送一帧（已含 RFC6455 帧头的完整字节）：0 成功，<0 失败。
     * H1 为 stream.send；H2 WS 为写入对应流的 DATA 帧。 */
    int (*send_frame)(void* ctx, const void* frame, size_t len);
    void* send_ctx;
    nl_ws_session_on_message on_message;
    nl_ws_session_on_close   on_close;
    void* user_data;
    char* acc;          /* 拆帧累积缓冲 */
    size_t acc_len;
    size_t acc_cap;
    int closed;         /* finish 已调用（on_close 幂等） */
};

/* 初始化会话（acc 由 feed 按需增长，finish 释放）。返回 0 成功。 */
NL_WS_API int nl_ws_session_init(nl_ws_session_t* s,
                                 int (*send_frame)(void* ctx, const void* frame, size_t len),
                                 void* send_ctx,
                                 nl_ws_session_on_message on_message,
                                 nl_ws_session_on_close on_close, void* user_data);

/* 喂入新收到的字节（可能含半帧/多帧），派发完整帧。
 * 返回 0=会话继续；1=会话结束（收到 CLOSE 或协议违规）；<0=参数/内存错误。
 * 回调中的 conn 即 s；回调内推送用 nl_ws_session_send(s, ...)。 */
NL_WS_API int nl_ws_session_feed(nl_ws_session_t* s, const char* data, size_t len);

/* 结束会话：未结束过则回调 on_close 恰好一次，释放累积缓冲。 */
NL_WS_API void nl_ws_session_finish(nl_ws_session_t* s);

/* 在传输流上运行 WS 服务端帧会话（101 之后）：累积拼帧、掩码校验、
 * PING 自动 PONG 后照常派发、CLOSE 回帧后结束；连接结束回调恰好一次。
 * conn 为会话句柄（回调期间有效），推送帧用 nl_ws_session_send。
 * 返回 0；参数非法返回 -1。 */
NL_WS_API int nl_ws_session_run(nl_ws_stream_t* st,
                                nl_ws_session_on_message on_message,
                                nl_ws_session_on_close on_close, void* user_data);

/* 回调内推送一帧（服务端帧，不掩码；len 上限 64KB）。
 * 返回 0=已发出；-1=失败。conn 为回调收到的会话句柄。 */
NL_WS_API int nl_ws_session_send(void* conn, const void* data, size_t len, int opcode);

#endif /* NL_WS_FRAME_H */
