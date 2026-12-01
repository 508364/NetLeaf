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
 * 符号不加 NL_API：仅供 netleaf_core 目标内部（三平台 websocket 文件）调用，
 * 与 nl_ws_tls.h 同为 internal 约定，同目标内调用无需导出。
 */
#ifndef NL_WS_FRAME_H
#define NL_WS_FRAME_H

#include <stddef.h>

#include "netleaf_websocket.h"   /* nl_ws_opcode_t（纯枚举，无平台依赖） */

/* 101 响应缓冲容量（与原三平台实现的 response[512] 一致） */
#define NL_WS_101_RESP_MAX 512

/*
 * 第206轮去重：计算 Sec-WebSocket-Accept = Base64(SHA1(key + magic))。
 * key 为 NUL 结尾的 Sec-WebSocket-Key 值；out 由调用方提供且至少 64 字节，
 * 输出 NUL 结尾的 Accept 值。
 */
void nl_ws_sec_accept(const char* key, char* out);

/*
 * 第206轮去重：由已读入的 HTTP 升级请求（NUL 结尾）构造 101 响应头（纯内存）。
 * 成功返回 0：out 写入 NUL 结尾的完整响应串，*out_len = strlen(out)；
 * 请求缺少 "Upgrade:" 或 "Sec-WebSocket-Key:"、或参数非法返回 -1。
 */
int nl_ws_build_101_response(const char* request, char* out,
                             size_t out_cap, size_t* out_len);

/*
 * 第206轮去重：解析客户端帧（掩码还原 + 125/126/127 变长 payload）。
 * out_cap 为输出缓冲容量（解码循环上限 out_cap-1，与原 BUFFER_SIZE 口径一致）。
 * 数据不足返回 -1；成功返回 0，产出 *out_len（payload 长度）与 *out_opcode。
 */
int nl_ws_parse_frame(const char* data, size_t len,
                      char* out_data, size_t out_cap,
                      size_t* out_len, nl_ws_opcode_t* out_opcode);

/*
 * 第206轮去重：构造服务端帧（FIN=1 + opcode，payload 长度 7/16/64 位三段式）。
 * out_frame 由调用方提供，*out_len 输出帧总字节数。
 */
void nl_ws_build_frame(const char* data, size_t len,
                       nl_ws_opcode_t opcode,
                       char* out_frame, size_t* out_len);

#endif /* NL_WS_FRAME_H */
