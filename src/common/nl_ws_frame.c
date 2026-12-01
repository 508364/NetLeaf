/*
 * nl_ws_frame.c - 第206轮去重：WebSocket 握手与帧逻辑的公共实现（平台无关）
 *
 * 算法逐行取自原三平台 netleaf_websocket_<plat>.c 中完全相同的实现
 * （以 Linux 版为准），仅把调用方缓冲尺寸（原 BUFFER_SIZE）参数化，
 * 保证 101 响应头与帧字节与去重前完全一致。
 */
#include <stdio.h>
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
