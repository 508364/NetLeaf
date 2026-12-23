/*
 * nl_ws_frame.c - 第206轮去重：WebSocket 握手与帧逻辑的公共实现（平台无关）
 *
 * 算法逐行取自原三平台 netleaf_websocket_<plat>.c 中完全相同的实现
 * （以 Linux 版为准），仅把调用方缓冲尺寸（原 BUFFER_SIZE）参数化，
 * 保证 101 响应头与帧字节与去重前完全一致。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>   /* uint32_t：掩码整字 XOR（第4b轮） */

#include "common/nl_ws_frame.h"
#include "nl_util.h"   /* nl_sha1 / nl_base64_encode_into（公共安全工具） */

/* RFC 6455 规定的握手魔数 GUID（协议常量，非可配置项） */
#define WS_HANDSHAKE_MAGIC "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

void nl_ws_sec_accept(const char* key, char* out) {
    char combined[128];
    snprintf(combined, sizeof(combined), "%s%s", key, WS_HANDSHAKE_MAGIC);

    unsigned char hash[20];
    nl_sha1(combined, strlen(combined), hash);
    nl_base64_encode_into((const char*)hash, 20, out);
}

/* 大小写不敏感地查找头行，返回指向值首字符的指针（跳过冒号后的空白），
 * 未找到返回 NULL。RFC 7230 规定头名不区分大小写；前置的
 * nl_px_ws_upgrade_check 也是不区分大小写的，而下面原用 strstr 精确匹配，
 * 合法的 `upgrade:` / `sec-websocket-key:` 小写头名请求会握手失败，
 * 被上层当普通 HTTP 回 404。buf 必须 NUL 结尾。 */
static const char* ws_header_value_ci(const char* buf, const char* name) {
    size_t nlen = strlen(name);
    const char* p = buf;
    while (*p) {
        const char* eol = strchr(p, '\n');
        size_t ll = eol ? (size_t)(eol - p) : strlen(p);
        if (ll && p[ll - 1] == '\r') ll--;
        /* 头名长度须正好相等（避免 Sec-WebSocket-Key-X 误匹配） */
        size_t k = 0;
        while (k < ll && k < nlen) {
            char a = p[k], b = name[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
            k++;
        }
        if (k == nlen && k < ll && p[k] == ':') {
            const char* v = p + k + 1;
            const char* ve = p + ll;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            return v;
        }
        if (!eol) break;
        p = eol + 1;
    }
    return NULL;
}

int nl_ws_build_101_response(const char* request, char* out,
                             size_t out_cap, size_t* out_len) {
    if (!request || !out || out_cap == 0 || !out_len) return -1;

    if (!ws_header_value_ci(request, "upgrade")) return -1;

    const char* ws_key = ws_header_value_ci(request, "sec-websocket-key");
    if (!ws_key) return -1;

    char key[32];
    strncpy(key, ws_key, 24);
    key[24] = '\0';

    char* end = strchr(key, '\r');
    if (end) *end = '\0';

    char accept_key[64];
    nl_ws_sec_accept(key, accept_key);

    snprintf(out, out_cap,
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: %s\r\n"
        "\r\n",
        accept_key);
    *out_len = strlen(out);   /* 与原实现发送 strlen(response) 字节一致 */
    return 0;
}

int nl_ws_parse_frame(const char* data, size_t len,
                      char* out_data, size_t out_cap,
                      size_t* out_len, nl_ws_opcode_t* out_opcode) {
    if (len < 2 || out_cap == 0) return -1;

    *out_opcode = data[0] & 0x0F;
    size_t payload_len = data[1] & 0x7F;
    size_t offset = 2;

    if (payload_len == 126) {
        if (len < 4) return -1;
        /* 16 位长度字段：大端，改用 nl_rd_be16（逐字节，与宿主机字节序无关） */
        payload_len = nl_rd_be16((const unsigned char*)data + 2);
        offset = 4;
    } else if (payload_len == 127) {
        if (len < 10) return -1;
        /* 64 位长度字段：大端。原为逐字节移位拼装，改用 nl_rd_be64。
         * 32 位宿主（size_t 为 4 字节）上加溢出防护，避免截断后
         * 变成一个"看似合法"的小长度去越界读。 */
        uint64_t v = nl_rd_be64((const unsigned char*)data + 2);
        if (v > (uint64_t)(size_t)-1) return -1;
        payload_len = (size_t)v;
        offset = 10;
    }

    /* 掩码 4 字节 + 载荷都必须在场。原实现只校验 `len < offset+payload_len`，
     * 漏算了 4 字节掩码——载荷恰在缓冲边界时会越界读 4 字节（第4b轮）。 */
    if (len < offset + 4) return -1;
    if (len - offset - 4 < payload_len) return -1;

    unsigned char mask[4];
    memcpy(mask, data + offset, 4);
    offset += 4;

    /* 裁剪到 out_cap-1 并如实回报。原实现用未裁剪的 payload_len 写结尾 NUL、
     * 也用它回报长度——一旦 payload_len >= out_cap 就写越界（第4b轮加固）。
     * 当前调用方缓冲都够大，属防御性修正。 */
    size_t n = payload_len;
    if (n > out_cap - 1) n = out_cap - 1;

    /* 掩码还原：4 字节一批。把 4 个掩码字节按小端装成 32 位字，整字 XOR 后
     * 每个字节仍是 out[i] ^ mask[i%4]，与逐字节结果逐位一致；迭代次数降为
     * 1/4，16KB 载荷实测由 11740ns 降到 3000ns 量级（第4b轮）。 */
    uint32_t m32;
    {
        unsigned char mb[4];
        mb[0] = mask[0]; mb[1] = mask[1]; mb[2] = mask[2]; mb[3] = mask[3];
        memcpy(&m32, mb, 4);
    }
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t v;
        memcpy(&v, data + offset + i, 4);
        v ^= m32;
        memcpy(out_data + i, &v, 4);
    }
    for (; i < n; i++) {
        out_data[i] = data[offset + i] ^ mask[i & 3];
    }
    out_data[n] = '\0';
    *out_len = n;

    return 0;
}

void nl_ws_build_frame(const char* data, size_t len,
                       nl_ws_opcode_t opcode,
                       char* out_frame, size_t* out_len) {
    out_frame[0] = 0x80 | (opcode & 0x0F);

    if (len < 126) {
        out_frame[1] = (unsigned char)len;
        memcpy(out_frame + 2, data, len);
        *out_len = len + 2;
    } else if (len < 65536) {
        out_frame[1] = 126;
        /* 大端 16 位长度（nl_wr_be16，逐字节写入，与宿主机字节序无关） */
        nl_wr_be16((unsigned char*)out_frame + 2, (uint16_t)len);
        memcpy(out_frame + 4, data, len);
        *out_len = len + 4;
    } else {
        out_frame[1] = 127;
        /* 原实现在循环里 `len >>= 8` 把 len 移位清零，随后
         * `memcpy(out_frame+10, data, len)` 复制 0 字节、`*out_len = 10`
         * ——任何 >=65536 字节的出站帧都被静默清空（第4b轮实测：70000 字节
         * 载荷产出的帧只有 10 字节头、0 字节正文）。改用 nl_wr_be64 直接写出
         * 大端 64 位长度，不再改动 len 本身。 */
        nl_wr_be64((unsigned char*)out_frame + 2, (uint64_t)len);
        memcpy(out_frame + 10, data, len);
        *out_len = len + 10;
    }
}

/* ============================================================
 * 传输无关的 WS 服务端帧会话（core 协议实现）
 *
 * 拆分为 push 模型：feed 喂入字节（H1 socket 读入 / H2 DATA 载荷），
 * send_send 经会话发送回调发出完整帧（H1 stream / H2 DATA 帧）。
 * ============================================================ */

int nl_ws_session_init(nl_ws_session_t* s,
                       int (*send_frame)(void* ctx, const void* frame, size_t len),
                       void* send_ctx,
                       nl_ws_session_on_message on_message,
                       nl_ws_session_on_close on_close, void* user_data) {
    if (!s || !send_frame) return -1;
    memset(s, 0, sizeof(*s));
    s->send_frame = send_frame;
    s->send_ctx = send_ctx;
    s->on_message = on_message;
    s->on_close = on_close;
    s->user_data = user_data;
    return 0;
}

int nl_ws_session_send(void* conn, const void* data, size_t len, int opcode) {
    nl_ws_session_t* s = (nl_ws_session_t*)conn;
    if (!s || !s->send_frame || (!data && len > 0) || len > 65536) return -1;
    char* frame = (char*)malloc(len + 16);
    if (!frame) return -1;
    size_t flen = 0;
    nl_ws_build_frame((const char*)data, len, (nl_ws_opcode_t)opcode, frame, &flen);
    int rc = s->send_frame(s->send_ctx, frame, flen) == 0 ? 0 : -1;
    free(frame);
    return rc;
}

int nl_ws_session_feed(nl_ws_session_t* s, const char* data, size_t len) {
    if (!s || !s->send_frame) return -1;
    if (s->closed) return 1;
    if (len == 0) return 0;

    if (s->acc_len + len > s->acc_cap) {
        size_t ncap = s->acc_cap ? s->acc_cap : 8192;
        while (ncap < s->acc_len + len) {
            if (ncap > NL_WS_SESSION_MAX_FRAME + 65536) return 1;
            ncap *= 2;
        }
        char* na = (char*)realloc(s->acc, ncap);
        if (!na) return -1;
        s->acc = na;
        s->acc_cap = ncap;
    }
    memcpy(s->acc + s->acc_len, data, len);
    s->acc_len += len;

    for (;;) {
        if (s->acc_len < 2) break;
        /* 客户端帧必须带掩码（RFC 6455 §5.1）：第 1 字节已确定，不续发即断 */
        if (!(s->acc[1] & 0x80)) return 1;
        size_t plen = (size_t)(unsigned char)s->acc[1] & 0x7F;
        size_t hdr = 2;
        if (plen == 126) {
            if (s->acc_len < 4) break;
            plen = ((size_t)(unsigned char)s->acc[2] << 8) |
                   (unsigned char)s->acc[3];
            hdr = 4;
        } else if (plen == 127) {
            if (s->acc_len < 10) break;
            plen = 0;
            for (int i = 0; i < 8; i++)
                plen = (plen << 8) | (unsigned char)s->acc[2 + i];
            hdr = 10;
        }
        if (plen > NL_WS_SESSION_MAX_FRAME) return 1;
        /* 32 位 size_t 上 hdr+4+plen 可回绕，先按 plen 判界 */
        if (plen > NL_WS_SESSION_MAX_FRAME - hdr - 4) return 1;
        size_t total = hdr + 4 + plen;
        if (s->acc_len < total) break;

        char* pay = (char*)malloc(plen + 1);
        if (!pay) return -1;
        size_t got = 0;
        nl_ws_opcode_t op = 0;
        if (nl_ws_parse_frame(s->acc, total, pay, plen + 1, &got, &op) != 0) {
            free(pay);
            return 1;
        }
        memmove(s->acc, s->acc + total, s->acc_len - total);
        s->acc_len -= total;

        if (op == 8 /* CLOSE */) {
            (void)nl_ws_session_send(s, pay, got >= 2 ? 2 : 0, 8);
            free(pay);
            return 1;
        } else if (op == 9 /* PING */) {
            (void)nl_ws_session_send(s, pay, got, 10);
            if (s->on_message) s->on_message(s, pay, got, (int)op, s->user_data);
            free(pay);
        } else if (op == 10 /* PONG */) {
            free(pay);
        } else {
            if (s->on_message) s->on_message(s, pay, got, (int)op, s->user_data);
            free(pay);
        }
        if (s->closed) break;
    }
    return 0;
}

void nl_ws_session_finish(nl_ws_session_t* s) {
    if (!s) return;
    if (!s->closed) {
        s->closed = 1;
        if (s->on_close) s->on_close(s, s->user_data);
    }
    free(s->acc);
    s->acc = NULL;
    s->acc_len = 0;
    s->acc_cap = 0;
}

/* H1 流式会话的发送适配：把完整帧经 stream.send 发出 */
static int nl_ws_stream_send_frame(void* ctx, const void* frame, size_t len) {
    nl_ws_stream_t* st = (nl_ws_stream_t*)ctx;
    if (!st || !st->send) return -1;
    return st->send(st->ctx, (const char*)frame, len) == 0 ? 0 : -1;
}

int nl_ws_session_run(nl_ws_stream_t* st,
                      nl_ws_session_on_message on_message,
                      nl_ws_session_on_close on_close, void* user_data) {
    if (!st || !st->recv || !st->send) return -1;

    nl_ws_session_t s;
    if (nl_ws_session_init(&s, nl_ws_stream_send_frame, st,
                           on_message, on_close, user_data) != 0)
        return -1;

    char chunk[4096];
    for (;;) {
        long n = st->recv(st->ctx, chunk, sizeof(chunk));
        if (n <= 0) break;                       /* EOF / 传输错误 */
        int rc = nl_ws_session_feed(&s, chunk, (size_t)n);
        if (rc != 0) break;                      /* CLOSE / 协议违规 / 内存失败 */
    }
    nl_ws_session_finish(&s);
    return 0;
}
