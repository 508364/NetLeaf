/*
 * test_http_frames.c - HTTP/2 帧编解码回环（端对端联调）回归测试
 *
 * 本测试不依赖任何真实网络与 socket：直接包含 src/http/netleaf_http_common.c
 * （平台无关纯逻辑，仅依赖 stdio/stdlib/string）及其内部头
 * netleaf_http_internal.h，校验 H2 帧头编解码回环。
 *
 * 覆盖点：
 *   - H2 帧：DATA/SETTINGS/PING 等帧头 9 字节编码再解码，字段一一对应；
 *   - H2 帧：length 与 payload 自洽性、payload 内容不损坏；
 *   - H2 帧：边界（payload 超 H2_MAX_FRAME_SIZE / 容量不足）返回 0；
 *   - 短名转接层：nlh_* 访问器转发到原长名实现，结果一致（不触网）；
 *   - Huffman：RFC 7541 Appendix C 向量编解码回环；
 *   - HPACK：编码→解码回环（独立编/解码表，验证双表方向独立）；
 *   - 连接：h2_connection_init 默认值 / cleanup 释放；
 *   - 状态机：HEADERS/DATA/RST_STREAM/GOAWAY/PRIORITY 帧喂入后流状态与连接标志；
 *   - 发送：h2_send_rst_stream / h2_send_goaway / SETTINGS ACK 帧字节布局（mock io 捕获）。
 *
 * 构建：随顶层 CMakeLists.txt 的测试段（BUILD_TESTS=ON）自动注册。
 */

/* 直接包含实现以访问内部纯逻辑函数（h2_frame_roundtrip）。 */
#include "netleaf_http_common.c"
#ifndef _WIN32
#include "../src/common/nl_proxy_core.h"
#endif

#include <stdio.h>
#include <string.h>

static int g_total = 0;
static int g_fail  = 0;

static void expect(const char* what, int got, int want) {
    g_total++;
    if (got == want) {
        printf("  [PASS] %-32s = %d\n", what, got);
    } else {
        g_fail++;
        printf("  [FAIL] %-32s = %d (期望 %d)\n", what, got, want);
    }
}

/* 校验 H2 帧头编码回环（含 payload 自洽与内容校验）。 */
static void test_h2_frame_roundtrip(void) {
    printf("\n[用例] H2 帧头编解码回环\n");

    uint8_t buf[H2_MAX_FRAME_SIZE + 9];
    uint8_t payload[16];
    memset(payload, 0xAB, sizeof(payload));

    struct nl_h2_frame_header h;

    /* DATA 帧：256 字节负载（256 > H2 默认 16384？否，256 < 16384）*/
    h.type = NL_H2_FRAME_DATA;
    h.flags = 0x01;            /* END_STREAM */
    h.stream_id = 1;
    h.length = sizeof(payload);
    expect("DATA 帧回环", h2_frame_roundtrip(buf, sizeof(buf), &h, payload, sizeof(payload)), 1);

    /* SETTINGS 帧：stream_id 必须为 0，无负载 */
    h.type = NL_H2_FRAME_SETTINGS;
    h.flags = 0x00;
    h.stream_id = 0;
    h.length = 0;
    expect("SETTINGS 帧回环（无负载）", h2_frame_roundtrip(buf, sizeof(buf), &h, NULL, 0), 1);

    /* PING 帧：8 字节负载 */
    uint8_t ping[8] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08 };
    h.type = NL_H2_FRAME_PING;
    h.flags = 0x01;          /* ACK */
    h.stream_id = 0;
    h.length = sizeof(ping);
    expect("PING 帧回环", h2_frame_roundtrip(buf, sizeof(buf), &h, ping, sizeof(ping)), 1);

    /* 边界：payload 超过 H2_MAX_FRAME_SIZE 应失败 */
    h.type = NL_H2_FRAME_DATA;
    h.stream_id = 3;
    h.length = H2_MAX_FRAME_SIZE + 1;
    expect("超上限负载回环(应失败)", h2_frame_roundtrip(buf, sizeof(buf), &h, buf, H2_MAX_FRAME_SIZE + 1), 0);

    /* 边界：缓冲区容量不足应失败 */
    h.type = NL_H2_FRAME_DATA;
    h.stream_id = 5;
    h.length = 4;
    expect("容量不足回环(应失败)", h2_frame_roundtrip(buf, 5, &h, payload, 4), 0);
}

/* 校验短名转接层访问器与原长名实现结果一致（不触网）。 */
static void test_shortname_accessors(void) {
    printf("\n[用例] 短名访问器转发一致性\n");

    struct nl_http_request req;
    memset(&req, 0, sizeof(req));
    req.method = NL_HTTP_POST;
    req.version = NL_HTTP_VERSION_2;
    snprintf(req.path, sizeof(req.path), "/test");
    req.body = (char*)"hello";
    req.body_size = 5;

    expect("nlh_req_method 一致", (int)nlh_req_method(&req), (int)NL_HTTP_POST);
    expect("nlh_req_version 一致", (int)nlh_req_version(&req), (int)NL_HTTP_VERSION_2);

    g_total++;
    if (nlh_req_path(&req) && strcmp(nlh_req_path(&req), "/test") == 0) {
        printf("  [PASS] %-32s nlh_req_path=/test\n", "路径一致");
    } else {
        g_fail++;
        printf("  [FAIL] %-32s 路径不一致\n", "nlh_req_path 一致");
    }

    g_total++;
    if (nlh_req_body(&req) && memcmp(nlh_req_body(&req), "hello", 5) == 0 &&
        nlh_req_body_size(&req) == 5) {
        printf("  [PASS] %-32s body 一致\n", "nlh_req_body/size");
    } else {
        g_fail++;
        printf("  [FAIL] nlh_req_body/size 不一致\n");
    }

    struct nl_http_response resp;
    memset(&resp, 0, sizeof(resp));
    nlh_resp_status(&resp, 200);
    nlh_resp_header(&resp, "Content-Type", "text/plain");
    nlh_resp_body(&resp, "ok", 2);
    expect("nlh_resp_status", resp.status, 200);
    expect("nlh_resp_body_size", (int)resp.body_size, 2);
}

/* ============================================================
 * mock io：捕获最后一次写入的帧（不触网）
 * 第110轮：64 → 64KB —— h2_send_headers 超长头块分帧回归需要
 * 捕获 >16KB 的整批写出（原 64B 会截断）。
 * ============================================================ */
static uint8_t g_captured[65536];
static size_t  g_captured_len;

static int mock_write(struct nl_http_io* io, nl_http_handle_t handle,
                      const uint8_t* data, size_t len) {
    (void)io; (void)handle;
    if (len > sizeof(g_captured)) len = sizeof(g_captured);
    memcpy(g_captured, data, len);
    g_captured_len = len;
    return (int)len;
}

static struct nl_http_io g_mock_io = { .write_h2_frame = mock_write };

/* Huffman：RFC 7541 Appendix C 向量（v1/v2/v3 文本与对应码流）。 */
static void test_huffman_vectors(void) {
    printf("\n[用例] Huffman RFC 7541 Appendix C 向量\n");

    /* v1: "www.example.com" → f1e3c2e5f23a6ba0ab90f4ff */
    const uint8_t v1_enc[] = { 0xf1, 0xe3, 0xc2, 0xe5, 0xf2, 0x3a, 0x6b, 0xa0, 0xab, 0x90, 0xf4, 0xff };
    uint8_t out[64];
    size_t out_len = 0;
    expect("v1 解码", hpack_huffman_decode(v1_enc, sizeof(v1_enc), out, sizeof(out) - 1, &out_len), 0);
    out[out_len] = '\0';
    g_total++;
    if (strcmp((char*)out, "www.example.com") == 0) {
        printf("  [PASS] %-32s %s\n", "v1 文本", (char*)out);
    } else {
        g_fail++;
        printf("  [FAIL] %-32s %s\n", "v1 文本", (char*)out);
    }

    /* v2: "no-cache" → a8eb10649cbf */
    const uint8_t v2_enc[] = { 0xa8, 0xeb, 0x10, 0x64, 0x9c, 0xbf };
    expect("v2 解码", hpack_huffman_decode(v2_enc, sizeof(v2_enc), out, sizeof(out) - 1, &out_len), 0);
    out[out_len] = '\0';
    g_total++;
    if (strcmp((char*)out, "no-cache") == 0) {
        printf("  [PASS] %-32s %s\n", "v2 文本", (char*)out);
    } else {
        g_fail++;
        printf("  [FAIL] %-32s %s\n", "v2 文本", (char*)out);
    }

    /* 编码回环：v1 编码结果应与 RFC 向量一致 */
    uint8_t enc[64];
    size_t elen = 0;
    expect("v1 编码", hpack_huffman_encode((const uint8_t*)"www.example.com", 15, enc, sizeof(enc), &elen), 0);
    g_total++;
    if (elen == sizeof(v1_enc) && memcmp(enc, v1_enc, elen) == 0) {
        printf("  [PASS] %-32s = RFC 向量一致\n", "v1 编码");
    } else {
        g_fail++;
        printf("  [FAIL] %-32s len=%zu\n", "v1 编码", elen);
    }
}

/* HPACK 编解码回环：编码表与解码表相互独立（模拟双端）。 */
static void test_hpack_roundtrip(void) {
    printf("\n[用例] HPACK 编码→解码回环（双表方向独立）\n");

    struct hpack_context enc, dec;
    hpack_init(&enc);
    hpack_init(&dec);

    uint8_t block[256];
    size_t off = 0;

    /* 三条头：静态索引(:method GET / :path /)、新字面量、重复字面量（第二次编码应走动态索引更短） */
    off += (size_t)hpack_encode_header(&enc, block + off, sizeof(block) - off, ":method", "GET");
    off += (size_t)hpack_encode_header(&enc, block + off, sizeof(block) - off, ":path", "/");
    size_t first_lit = hpack_encode_header(&enc, block + off, sizeof(block) - off, "x-custom", "value1");
    off += first_lit;
    size_t second_lit = hpack_encode_header(&enc, block + off, sizeof(block) - off, "x-custom", "value1");
    off += second_lit;

    g_total++;
    if (second_lit < first_lit) {
        printf("  [PASS] %-32s %zu < %zu\n", "重复头走动态索引", second_lit, first_lit);
    } else {
        g_fail++;
        printf("  [FAIL] %-32s %zu >= %zu\n", "重复头走动态索引", second_lit, first_lit);
    }

    /* 解码端逐条还原 */
    char name[MAX_HEADER_NAME], value[MAX_HEADER_VALUE];
    size_t pos = 0, consumed = 0;

    expect("解码 :method", hpack_decode_header(&dec, block + pos, off - pos, name, value, &consumed), 0);
    pos += consumed;
    g_total++;
    if (strcmp(name, ":method") == 0 && strcmp(value, "GET") == 0) {
        printf("  [PASS] %-32s %s=%s\n", "头1", name, value);
    } else {
        g_fail++;
        printf("  [FAIL] %-32s %s=%s\n", "头1", name, value);
    }

    expect("解码 :path", hpack_decode_header(&dec, block + pos, off - pos, name, value, &consumed), 0);
    pos += consumed;
    g_total++;
    if (strcmp(name, ":path") == 0 && strcmp(value, "/") == 0) {
        printf("  [PASS] %-32s %s=%s\n", "头2", name, value);
    } else {
        g_fail++;
        printf("  [FAIL] %-32s %s=%s\n", "头2", name, value);
    }

    expect("解码 x-custom(字面量)", hpack_decode_header(&dec, block + pos, off - pos, name, value, &consumed), 0);
    pos += consumed;
    g_total++;
    if (strcmp(name, "x-custom") == 0 && strcmp(value, "value1") == 0) {
        printf("  [PASS] %-32s %s=%s\n", "头3", name, value);
    } else {
        g_fail++;
        printf("  [FAIL] %-32s %s=%s\n", "头3", name, value);
    }

    expect("解码 x-custom(动态索引)", hpack_decode_header(&dec, block + pos, off - pos, name, value, &consumed), 0);
    pos += consumed;
    g_total++;
    if (strcmp(name, "x-custom") == 0 && strcmp(value, "value1") == 0 && pos == off) {
        printf("  [PASS] %-32s %s=%s（块完整消费）\n", "头4", name, value);
    } else {
        g_fail++;
        printf("  [FAIL] %-32s %s=%s pos=%zu off=%zu\n", "头4", name, value, pos, off);
    }

    hpack_free(&enc);
    hpack_free(&dec);
}

/* 连接初始化默认值与 cleanup。 */
static void test_connection_init(void) {
    printf("\n[用例] h2_connection_init 默认值 / cleanup\n");

    struct nl_http2_connection conn;
    h2_connection_init(&conn, 0);

    expect("远端 header_table_size 默认 4096", conn.remote_settings.header_table_size, 4096);
    expect("远端 enable_push 默认 1", conn.remote_settings.enable_push, 1);
    expect("远端 max_frame_size 默认 16384", conn.remote_settings.max_frame_size, H2_MAX_FRAME_SIZE);
    expect("远端 initial_window 默认 65535", conn.remote_settings.initial_window_size, H2_DEFAULT_WINDOW_SIZE);
    expect("远端 max_concurrent 无限制", (int)conn.remote_settings.max_concurrent_streams, -1); /* 0xFFFFFFFF */
    expect("编码表上限 4096", conn.hpack_enc.max_dynamic_table_size, 4096);
    expect("draining 初始 0", conn.draining, 0);

    h2_connection_cleanup(&conn);
    expect("cleanup 后流链为空", conn.streams == NULL, 1);
    expect("cleanup 后编码表空", conn.hpack_enc.dynamic_table == NULL, 1);
}

/* 帧喂入状态机：HEADERS→建流并响应、响应完成立即释放（防长连接 OOM）、
 * 有正文响应停留 HALF_CLOSED_LOCAL、DATA END_STREAM→释放、RST→释放、
 * GOAWAY→draining、PRIORITY 忽略。 */
static char g_seen_path[NL_HTTP_MAX_PATH];
static int  g_seen_method = -1;
static int  g_resp_body_on = 0;

static void test_dummy_handler(const nl_http_request_t* req, nl_http_response_t* resp, void* ud) {
    (void)ud;
    resp->status = 200;
    if (req) {
        g_seen_method = (int)req->method;
        snprintf(g_seen_path, sizeof(g_seen_path), "%s", req->path);
    }
    if (g_resp_body_on) {
        /* process_frame 会 free(resp.body)，必须堆分配 */
        resp->body = (char*)malloc(4);
        if (resp->body) { memcpy(resp->body, "pong", 4); resp->body_size = 4; }
    }
}

static void test_frame_state_machine(void) {
    printf("\n[用例] 帧喂入流状态机\n");

    struct nl_http2_connection conn;
    h2_connection_init(&conn, 0);

    /* 组一个 HEADERS 帧：END_HEADERS|END_STREAM(0x05)，头块=两个静态索引
     * 0x82(:method GET) 0x84(:path /) */
    uint8_t frame[9 + 2];
    struct nl_h2_frame_header h = {0};
    h.length = 2;
    h.type = NL_H2_FRAME_HEADERS;
    h.flags = 0x05;
    h.stream_id = 1;
    h2_frame_header_write(frame, &h);
    frame[9] = 0x82;
    frame[10] = 0x84;

    expect("喂入 HEADERS", h2_process_frame(&g_mock_io, 0, &conn, frame, sizeof(frame), test_dummy_handler, NULL), 0);

    /* 无正文响应 + 客户端已 END_STREAM → 双向关闭后立即摘链释放，
     * 长连接累计请求不再堆积流结构（防 OOM 回归点） */
    expect("响应完成流已释放", conn.streams == NULL, 1);

    g_total++;
    if (g_seen_method == NL_HTTP_GET && strcmp(g_seen_path, "/") == 0) {
        printf("  [PASS] %-32s GET /\n", "头块解析");
    } else {
        g_fail++;
        printf("  [FAIL] %-32s method=%d path=%s\n", "头块解析", g_seen_method, g_seen_path);
    }

    /* 有正文响应：HEADERS 不带 END_STREAM → 流保持 HALF_CLOSED_LOCAL（不释放） */
    g_resp_body_on = 1;
    h.flags = 0x04;
    h.stream_id = 3;
    h2_frame_header_write(frame, &h);
    frame[9] = 0x82;
    frame[10] = 0x84;
    expect("喂入 HEADERS(无END_STREAM)", h2_process_frame(&g_mock_io, 0, &conn, frame, sizeof(frame), test_dummy_handler, NULL), 0);

    struct nl_http2_stream* s = conn.streams;
    g_total++;
    if (s && s->id == 3 && s->state == NL_H2_ST_HALF_CLOSED_LOCAL) {
        printf("  [PASS] %-32s state=%d\n", "响应后 HALF_CLOSED_LOCAL", s->state);
    } else {
        g_fail++;
        printf("  [FAIL] %-32s id=%u state=%d\n", "响应后 HALF_CLOSED_LOCAL",
               s ? s->id : 0, s ? s->state : -1);
    }

    /* 对端 DATA + END_STREAM → 双向关闭 → 立即释放 */
    uint8_t data[9 + 2] = {0};
    h.length = 2;
    h.type = NL_H2_FRAME_DATA;
    h.flags = 0x01;   /* END_STREAM */
    h.stream_id = 3;
    h2_frame_header_write(data, &h);
    data[9] = 'h';
    data[10] = 'i';
    expect("喂入 DATA END_STREAM", h2_process_frame(&g_mock_io, 0, &conn, data, sizeof(data), NULL, NULL), 0);
    expect("DATA END_STREAM 后释放", conn.streams == NULL, 1);
    g_resp_body_on = 0;

    /* PRIORITY：合法忽略（RFC 7540 §6.3）——5 字节负载 */
    uint8_t prio[9 + 5] = {0};
    h.length = 5;
    h.type = NL_H2_FRAME_PRIORITY;
    h.flags = 0;
    h.stream_id = 7;
    h2_frame_header_write(prio, &h);
    expect("喂入 PRIORITY(应忽略)", h2_process_frame(&g_mock_io, 0, &conn, prio, sizeof(prio), NULL, NULL), 0);

    /* RST_STREAM：流存在时收到 RST → 立即摘链释放 */
    g_resp_body_on = 1;
    h.length = 2;
    h.type = NL_H2_FRAME_HEADERS;
    h.flags = 0x04;
    h.stream_id = 5;
    h2_frame_header_write(frame, &h);
    frame[9] = 0x82;
    frame[10] = 0x84;
    expect("喂入 HEADERS(RST用)", h2_process_frame(&g_mock_io, 0, &conn, frame, sizeof(frame), test_dummy_handler, NULL), 0);
    g_total++;
    if (conn.streams && conn.streams->id == 5) {
        printf("  [PASS] %-32s id=%u\n", "RST 前流存在", conn.streams->id);
    } else {
        g_fail++;
        printf("  [FAIL] %-32s\n", "RST 前流存在");
    }

    uint8_t rst[9 + 4] = {0};
    h.length = 4;
    h.type = NL_H2_FRAME_RST_STREAM;
    h.flags = 0;
    h.stream_id = 5;
    h2_frame_header_write(rst, &h);
    rst[12] = 8;  /* CANCEL */
    expect("喂入 RST_STREAM", h2_process_frame(&g_mock_io, 0, &conn, rst, sizeof(rst), NULL, NULL), 0);
    expect("RST 后流已释放", conn.streams == NULL, 1);
    g_resp_body_on = 0;

    /* GOAWAY：last_stream=1 → draining */
    uint8_t goaway[9 + 8] = {0};
    h.length = 8;
    h.type = NL_H2_FRAME_GOAWAY;
    h.flags = 0;
    h.stream_id = 0;
    h2_frame_header_write(goaway, &h);
    goaway[12] = 1;  /* last_stream_id = 1（BE 首字节） */
    expect("喂入 GOAWAY", h2_process_frame(&g_mock_io, 0, &conn, goaway, sizeof(goaway), NULL, NULL), 0);
    expect("GOAWAY→draining", conn.draining, 1);
    expect("GOAWAY last_stream 解析", (int)conn.goaway_last_stream, 1);

    h2_connection_cleanup(&conn);
}

/* 发送函数帧字节布局：mock io 捕获后逐字节校验。 */
static void test_send_frames(void) {
    printf("\n[用例] RST_STREAM / GOAWAY 帧字节布局\n");

    struct nl_http2_connection conn;
    h2_connection_init(&conn, 0);

    /* RST_STREAM：13 字节，type=0x3，stream=5，error=8 */
    g_captured_len = 0;
    h2_send_rst_stream(&g_mock_io, 0, &conn, 5, 8);
    g_total++;
    if (g_captured_len == 13 && g_captured[3] == NL_H2_FRAME_RST_STREAM &&
        g_captured[8] == 5 && g_captured[12] == 8) {
        printf("  [PASS] %-32s len=13 type=3 id=5 err=8\n", "RST_STREAM 帧");
    } else {
        g_fail++;
        printf("  [FAIL] %-32s len=%zu type=%u id=%u err=%u\n", "RST_STREAM 帧",
               g_captured_len, g_captured[3], g_captured[8], g_captured[12]);
    }

    /* GOAWAY：17 字节，type=0x7，stream=0，last=7，err=1(NO_ERROR) */
    g_captured_len = 0;
    h2_send_goaway(&g_mock_io, 0, &conn, 7, 1);
    g_total++;
    if (g_captured_len == 17 && g_captured[3] == NL_H2_FRAME_GOAWAY &&
        g_captured[8] == 0 && g_captured[16] == 1 && g_captured[15] == 0) {
        printf("  [PASS] %-32s len=17 type=7 id=0 last=7 err=1\n", "GOAWAY 帧");
    } else {
        g_fail++;
        printf("  [FAIL] %-32s len=%zu type=%u\n", "GOAWAY 帧", g_captured_len, g_captured[3]);
    }

    h2_connection_cleanup(&conn);
}

/* ============================================================
 * v3.1.0 HTTP/1 边界回归（纯内存，不触网）
 *  - 100 Continue：带 Expect 的请求先回 100 再收 body；
 *  - 413：请求体超上限时判定为不完整（上层据此回 413）；
 *  - 431：头值超 1023B / 头条目 >64 时 parse 返回 -2 而非静默截断；
 *  - nlh_resp_file：文件不存在 → 404（不再 200 挂死）；
 *  - nlh_resp_body_offset：原始响应切割辅助。
 * ============================================================ */

struct fake_src { const char* data; size_t len; size_t off; size_t chunk; };

/* 假 recv：每次最多吐 chunk 字节（模拟"先头后 body"的到达顺序），
 * 数据吐完返回 -1（对端关闭）。 */
static long fake_recv(void* ctx, char* buf, size_t len) {
    struct fake_src* s = (struct fake_src*)ctx;
    if (s->off >= s->len) return -1;
    size_t n = s->len - s->off;
    if (n > len) n = len;
    if (s->chunk && n > s->chunk) n = s->chunk;
    memcpy(buf, s->data + s->off, n);
    s->off += n;
    return (long)n;
}

/* 假 write：把服务端写出的字节捕获到 buf（验证 100 Continue）。 */
struct wcap { char buf[256]; size_t len; };
static int fake_write(void* ctx, const char* data, size_t len) {
    struct wcap* w = (struct wcap*)ctx;
    if (len > sizeof(w->buf) - 1 - w->len) len = sizeof(w->buf) - 1 - w->len;
    memcpy(w->buf + w->len, data, len);
    w->len += len;
    w->buf[w->len] = '\0';
    return 0;
}

static void test_http1_boundaries(void) {
    printf("\n[用例] HTTP/1 v3.1.0 边界（100-continue / 413 / 431 / 404）\n");

    static const char upload[] = "POST /u HTTP/1.1\r\nTransfer-Encoding: ChUnKeD\r\n"
        "Expect: 100-continue\r\n\r\n3\r\na\0b\r\n2\r\ncd\r\n0\r\n\r\n";
    static const char normalized[] = "POST /u HTTP/1.1\r\nContent-Length: 5\r\n"
        "Expect: 100-continue\r\n\r\na\0bcd";
    struct fake_src u = {upload, sizeof(upload)-1, 0, 1};
    struct wcap cap = {{0}, 0};
    size_t length = 0;
    int bc_upload = 0;
    char *result = nl_http_read_request_full(fake_recv, &u, fake_write, &cap,
                                             1024, 4096, &length, &bc_upload);
    expect("chunked binary, one-byte reads", result && bc_upload == 1 &&
           length == sizeof(normalized)-1 && !memcmp(result, normalized, sizeof(normalized)), 1);
    expect("chunked 100 Continue once", (int)cap.len, 25);
    free(result);
    const char *big = "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n800\r\n";
    char large[2300];
    size_t head = strlen(big);
    memcpy(large, big, head);
    memset(large + head, 'A', 2048);
    memcpy(large + head + 2048, "\r\n0\r\n\r\n", 7);
    struct fake_src big_src = {large, head + 2048 + 7, 0, 37};
    result = nl_http_read_request_full(fake_recv, &big_src, NULL, NULL, 1024, 4096, &length, &bc_upload);
    expect("chunked across realloc", result && bc_upload == 1 && length > 2048 &&
           strstr(result, "Content-Length: 2048\r\n\r\n") && !memcmp(result+length-2048, large+head, 2048), 1);
    free(result);
    big_src.off = 0;
    result = nl_http_read_request_full(fake_recv, &big_src, NULL, NULL, 1024, 1024, NULL, &bc_upload);
    expect("chunked wire limit -> 413", bc_upload, 0);
    free(result);
#ifndef _WIN32
    char raw[512], path[64];
    const char *body = NULL;
    size_t body_size = 0;
    nl_http_method_t method;
    memcpy(raw, upload, sizeof(upload));
    length = sizeof(upload)-2;
    expect("legacy waits for final LF", nl_px_parse_request_full(raw, &length, sizeof(raw),
           path, sizeof(path), &method, &body, &body_size), NL_PARSE_INCOMPLETE_BODY);
    expect("legacy partial unchanged", !memcmp(raw, upload, sizeof(upload)), 1);
    ++length;
    expect("legacy complete", nl_px_parse_request_full(raw, &length, sizeof(raw),
           path, sizeof(path), &method, &body, &body_size), 0);
    expect("legacy binary body", body && body_size == 5 && !memcmp(body, "a\0bcd", 5) &&
           length == sizeof(normalized)-1 && !memcmp(raw, normalized, sizeof(normalized)), 1);
#endif
    const char *invalid[] = {
        "Content-Length: 0\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
        "Transfer-Encoding: identity\r\nContent-Length: 3\r\n\r\nabc",
        "transfer-encoding: gzip\r\ncontent-length: 0\r\n\r\n",
        "Transfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
        "Transfer-Encoding: gzip, chunked\r\n\r\n0\r\n\r\n",
        "Transfer-Encoding: chunked\r\n\r\n1;x=y\r\na\r\n0\r\n\r\n",
        "Transfer-Encoding: chunked\r\n\r\n0\r\nX: y\r\n\r\n",
        "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\ntail",
        "Transfer-Encoding: chunked\r\n\r\n1\r\nxyz",
        "Transfer-Encoding: chunked\r\n\r\n10000000000000000\r\n"
    };
    for (size_t i = 0; i < sizeof(invalid)/sizeof(*invalid); ++i) {
        char wire[512];
        length = (size_t)snprintf(wire, sizeof(wire), "POST / HTTP/1.1\r\n%s", invalid[i]);
        struct fake_src src = {wire, length, 0, 0};
        result = nl_http_read_request_full(fake_recv, &src, NULL, NULL, 1024, 4096, NULL, &bc_upload);
        expect("HTTP invalid upload -> 400", bc_upload, -1);
        free(result);
#ifndef _WIN32
        expect("legacy invalid upload -> 400", nl_px_parse_request_full(wire, &length, sizeof(wire),
               path, sizeof(path), &method, &body, &body_size), NL_PARSE_BAD);
#endif
    }

    /* --- 1. 带 Expect: 100-continue：先回 100 再收 body --- */
    {
        const char* req =
            "POST /u HTTP/1.1\r\nHost: a\r\nExpect: 100-continue\r\n"
            "Content-Length: 4\r\n\r\nABCD";
        struct fake_src src = { req, strlen(req), 0, 0 };
        /* 第一次只吐头部（模拟 curl 等 100 才发 body） */
        src.chunk = (size_t)(strstr(req, "\r\n\r\n") + 4 - req);
        struct wcap w; memset(&w, 0, sizeof(w));
        size_t len = 0;
        int bc = 0;
        char* b = nl_http_read_request_full(fake_recv, &src, fake_write, &w,
                                            1024, 1u << 20, &len, &bc);
        expect("Expect 请求读完整", (b && len == strlen(req)) ? 1 : 0, 1);
        expect("回了 100 Continue",
               (w.len == 25 && memcmp(w.buf, "HTTP/1.1 100 Continue\r\n\r\n", 25) == 0) ? 1 : 0, 1);
        expect("body 完整可交付", bc, 1);
        free(b);
    }

    /* --- 2. 不带 Expect：不发任何中间响应 --- */
    {
        const char* req = "GET / HTTP/1.1\r\nHost: a\r\n\r\n";
        struct fake_src src = { req, strlen(req), 0, 0 };
        struct wcap w; memset(&w, 0, sizeof(w));
        size_t len = 0;
        char* b = nl_http_read_request_full(fake_recv, &src, fake_write, &w,
                                            1024, 1u << 20, &len, NULL);
        expect("无 Expect 读完整", (b && len == strlen(req)) ? 1 : 0, 1);
        expect("无 Expect 不回 100", w.len == 0 ? 1 : 0, 1);
        free(b);
    }

    /* --- 3. 请求体超上限：返回头部完整但 body 不全（上层回 413） --- */
    {
        char req[512];
        int hl = snprintf(req, sizeof(req),
                          "POST / HTTP/1.1\r\nContent-Length: 104857600\r\n\r\n");
        memset(req + hl, 'x', 100);            /* 仅到了 100 字节 body */
        struct fake_src src = { req, (size_t)hl + 100, 0, 0 };
        struct wcap w; memset(&w, 0, sizeof(w));
        size_t len = 0;
        int bc = 0;
        char* b = nl_http_read_request_full(fake_recv, &src, fake_write, &w,
                                            1024, 4096, &len, &bc);   /* 上限 4KB */
        expect("超限请求仍返回数据", (b && len > 0) ? 1 : 0, 1);
        expect("超限判为不完整(→413)", b ? (bc == 0 ? 1 : 0) : -1, 1);
        expect("超限不回 100 Continue", w.len == 0 ? 1 : 0, 1);
        free(b);
    }

    /* --- 4. 头值 4200B（>4096 规范上限）：parse 返回 -2，不再截断 --- */
    {
        char req[4600];
        int n = snprintf(req, sizeof(req), "GET / HTTP/1.1\r\nX-Long: ");
        memset(req + n, 'A', 4200);
        snprintf(req + n + 4200, sizeof(req) - n - 4200, "\r\n\r\n");
        nl_http_request_t r;
        expect("4200B 头值返回 -2", nl_http_parse_request(&r, req, strlen(req)), -2);
    }

    /* --- 5. 4096B 头值：仍可正常解析（规范上限的最大值） --- */
    {
        char req[4600];
        int n = snprintf(req, sizeof(req), "GET / HTTP/1.1\r\nX-Long: ");
        memset(req + n, 'A', 4096);
        snprintf(req + n + 4096, sizeof(req) - n - 4096, "\r\n\r\n");
        nl_http_request_t r;
        int rc = nl_http_parse_request(&r, req, strlen(req));
        expect("4096B 头值解析成功", rc, 0);
        expect("4096B 头值不截断", (int)strlen(r.headers[0].value), 4096);
    }

    /* --- 6. 头条目 >64：返回 -2 --- */
    {
        char req[4096];
        int off = snprintf(req, sizeof(req), "GET / HTTP/1.1\r\n");
        for (int i = 0; i < 65; i++)
            off += snprintf(req + off, sizeof(req) - off, "X-H%d: v\r\n", i);
        snprintf(req + off, sizeof(req) - off, "\r\n");
        nl_http_request_t r;
        expect("65 个头返回 -2", nl_http_parse_request(&r, req, strlen(req)), -2);
    }

    /* --- 7. nlh_resp_file：文件不存在 → 404 + 空正文，不挂死 --- */
    {
        nl_http_response_t resp;
        memset(&resp, 0, sizeof(resp));
        resp.status = 200;
        nlh_resp_file(&resp, "Z:/no/such/dir/nl_missing_file.html", 1234);
        expect("缺文件回 404", resp.status, 404);
        expect("缺文件无 file_path", resp.file_path == NULL ? 1 : 0, 1);
        expect("缺文件有空正文", (resp.body != NULL && resp.body_size == 0) ? 1 : 0, 1);
        free(resp.body);

        /* 存在的文件：正常挂 file_path，状态保持 200 */
        memset(&resp, 0, sizeof(resp));
        resp.status = 200;
        const char* tmp = "nl_test_resp_file.tmp";
        FILE* f = fopen(tmp, "wb");
        if (f) { fputs("hello", f); fclose(f); }
        nlh_resp_file(&resp, tmp, 5);
        expect("存在文件挂 file_path", resp.file_path != NULL ? 1 : 0, 1);
        expect("存在文件状态不变", resp.status, 200);
        free(resp.file_path);
        free(resp.body);
        remove(tmp);
    }

    /* --- 8. nlh_resp_body_offset：原始响应切割 --- */
    {
        const char* raw = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nABCD";
        size_t off = nlh_resp_body_offset(raw, strlen(raw));
        expect("body 偏移指向 BODY", off == strlen(raw) - 4 ? 1 : 0, 1);
        expect("无头结束符返回 0", (int)nlh_resp_body_offset("HTTP/1.1 200", 12), 0);
        expect("偏移处内容为 ABCD", memcmp(raw + off, "ABCD", 4) == 0 ? 1 : 0, 1);
    }
}

/* ============================================================
 * 第110轮（外部审计）：dechunk 整数溢出 PoC + 超长头块分帧回归
 * ============================================================ */

/* nl_px_dechunk 位于 src/common/nl_proxy_core.c（netleaf_core 提供），
 * 本测试 include 路径不含 src/common，此处按同签名 extern 声明。 */
extern char* nl_px_dechunk(const char* d, size_t n, size_t* out_len);

static void test_dechunk_safety(void) {
    printf("\n[用例] nl_px_dechunk 整数溢出防护（第110轮高危 PoC）\n");
    size_t out_len = 0;
    char* out;

    /* 正常解块回归 */
    const char* ok = "5\r\nHELLO\r\n0\r\n\r\n";
    out = nl_px_dechunk(ok, strlen(ok), &out_len);
    expect("正常块长度", (int)out_len, 5);
    expect("正常块内容", out && memcmp(out, "HELLO", 5) == 0 ? 1 : 0, 1);
    free(out);

    /* 多块 + 大小写混合十六进制（RFC 7541 无关，纯 chunked 样例） */
    const char* multi = "4\r\nWiki\r\n5\r\npedia\r\nE\r\n in\r\n\r\nchunks.\r\n0\r\n\r\n";
    out = nl_px_dechunk(multi, strlen(multi), &out_len);
    expect("多块长度", (int)out_len, 23);
    expect("多块内容", out && memcmp(out, "Wikipedia in\r\n\r\nchunks.", 23) == 0 ? 1 : 0, 1);
    free(out);

    /* PoC 1：FFFFFFFFFFFFFFFF —— sz*16+v 回绕 + off+sz 回绕绕过检查，
     * 原实现 memcpy 近 SIZE_MAX（ASan negative-size-param 已复现） */
    const char* evil1 = "FFFFFFFFFFFFFFFF\r\nAAAA";
    out = nl_px_dechunk(evil1, strlen(evil1), &out_len);
    expect("PoC FFFF.. 不崩溃", out != NULL ? 1 : 0, 1);
    expect("PoC FFFF.. 长度 0", (int)out_len, 0);
    free(out);

    /* PoC 2：10000000000000000（2^64，17 位十六进制） */
    const char* evil2 = "10000000000000000\r\nAAAA";
    out = nl_px_dechunk(evil2, strlen(evil2), &out_len);
    expect("PoC 2^64 不崩溃", out != NULL ? 1 : 0, 1);
    expect("PoC 2^64 长度 0", (int)out_len, 0);
    free(out);

    /* 声明长度超过剩余数据：减法比较截断，不越界 */
    const char* trunc = "100\r\nABC";
    out = nl_px_dechunk(trunc, strlen(trunc), &out_len);
    expect("声明超量不崩溃", out != NULL ? 1 : 0, 1);
    expect("声明超量长度 0", (int)out_len, 0);
    free(out);

    /* 截断在 chunk 行中间 */
    const char* cut = "ABC";
    out = nl_px_dechunk(cut, strlen(cut), &out_len);
    expect("截断行长度 0", (int)out_len, 0);
    free(out);
}

static void test_h2_send_headers_split(void) {
    printf("\n[用例] h2_send_headers 超长头块分帧（第110轮中危）\n");

    struct nl_http2_connection conn;
    h2_connection_init(&conn, 0);

    static nl_http_response_t resp;
    memset(&resp, 0, sizeof(resp));
    resp.status = 200;
    /* 24 个头 × 1000B value ≈ 24KB > 16384 → 必须拆 HEADERS+CONTINUATION。
     * 原实现容量传 H2_MAX_FRAME_SIZE - offset，offset 达 16384 后 size_t
     * 下溢 → hpack 越界写（ASan 级问题），且截断成残缺 HPACK。 */
    static char vals[MAX_HEADERS][1200];
    resp.header_count = 24;
    for (int i = 0; i < resp.header_count; i++) {
        snprintf(resp.headers[i].name, MAX_HEADER_NAME, "x-custom-%d", i);
        memset(vals[i], 'a' + (i % 26), 1000);
        vals[i][1000] = '\0';
        resp.headers[i].value = vals[i];
    }

    struct nl_http2_stream* stream = h2_find_or_create_stream(&conn, 1);
    expect("建流", stream != NULL ? 1 : 0, 1);

    g_captured_len = 0;
    int rc = h2_send_headers(&g_mock_io, 0, &conn, stream, &resp);
    expect("send_headers 返回 0", rc, 0);
    expect("捕获两帧整批", g_captured_len > H2_MAX_FRAME_SIZE + 9 ? 1 : 0, 1);

    /* 首帧：HEADERS、满帧 16384、无 END_HEADERS、带 END_STREAM（无正文） */
    int f1_len = g_captured[0] | (g_captured[1] << 8) | (g_captured[2] << 16);
    expect("首帧 HEADERS", g_captured[3] == NL_H2_FRAME_HEADERS ? 1 : 0, 1);
    expect("首帧满帧 16384", f1_len == H2_MAX_FRAME_SIZE ? 1 : 0, 1);
    expect("首帧无 END_HEADERS", (g_captured[4] & 0x04) ? 0 : 1, 1);
    expect("首帧带 END_STREAM", (g_captured[4] & 0x01) ? 1 : 0, 1);

    /* 次帧：CONTINUATION、带 END_HEADERS、有长度 */
    size_t o2 = 9 + (size_t)H2_MAX_FRAME_SIZE;
    int f2_len = g_captured[o2] | (g_captured[o2 + 1] << 8) | (g_captured[o2 + 2] << 16);
    expect("次帧 CONTINUATION", g_captured[o2 + 3] == NL_H2_FRAME_CONTINUATION ? 1 : 0, 1);
    expect("次帧带 END_HEADERS", (g_captured[o2 + 4] & 0x04) ? 1 : 0, 1);
    expect("次帧长度>0", f2_len > 0 ? 1 : 0, 1);
    /* 头块完整（两帧 payload 之和 > 单帧上限，未被截断） */
    expect("头块未截断", (f2_len > 0 && f1_len == H2_MAX_FRAME_SIZE) ? 1 : 0, 1);

    h2_connection_cleanup(&conn);
}

/* ============================================================
 * H2 WebSocket（RFC 8441 Extended CONNECT）用例
 * ============================================================ */
static uint8_t g_ws_cap[16384];
static size_t  g_ws_cap_len;

static int ws_mock_write(struct nl_http_io* io, nl_http_handle_t handle,
                         const uint8_t* data, size_t len) {
    (void)io; (void)handle;
    if (len > sizeof(g_ws_cap) - g_ws_cap_len)
        len = sizeof(g_ws_cap) - g_ws_cap_len;
    memcpy(g_ws_cap + g_ws_cap_len, data, len);
    g_ws_cap_len += len;
    return (int)len;
}
static struct nl_http_io g_ws_io = { .write_h2_frame = ws_mock_write };

static int   g_h2_ws_msgs;
static char  g_h2_ws_msg[64];
static int   g_h2_ws_op;
static int   g_h2_ws_closes;
static void* g_h2_ws_conn;

static void h2_ws_on_msg(void* conn, const void* data, size_t len,
                         int opcode, void* ud) {
    (void)ud;
    g_h2_ws_conn = conn;
    g_h2_ws_msgs++;
    g_h2_ws_op = opcode;
    size_t n = len < sizeof(g_h2_ws_msg) - 1 ? len : sizeof(g_h2_ws_msg) - 1;
    memcpy(g_h2_ws_msg, data, n);
    g_h2_ws_msg[n] = '\0';
}
static void h2_ws_on_close(void* conn, void* ud) {
    (void)conn; (void)ud;
    g_h2_ws_closes++;
}

static int build_h2_connect_headers(const char* method, const char* protocol,
                                    const char* path, uint32_t stream_id,
                                    uint8_t* frame, size_t cap) {
    struct hpack_context enc;
    hpack_init(&enc);
    uint8_t blk[512];
    size_t blen = 0;
    int n;
    n = hpack_encode_header(&enc, blk + blen, sizeof(blk) - blen, ":method", method);
    if (n <= 0) { hpack_free(&enc); return -1; }
    blen += (size_t)n;
    if (protocol) {
        n = hpack_encode_header(&enc, blk + blen, sizeof(blk) - blen, ":protocol", protocol);
        if (n <= 0) { hpack_free(&enc); return -1; }
        blen += (size_t)n;
    }
    n = hpack_encode_header(&enc, blk + blen, sizeof(blk) - blen, ":scheme", "https");
    if (n <= 0) { hpack_free(&enc); return -1; }
    blen += (size_t)n;
    n = hpack_encode_header(&enc, blk + blen, sizeof(blk) - blen, ":path", path);
    if (n <= 0) { hpack_free(&enc); return -1; }
    blen += (size_t)n;
    n = hpack_encode_header(&enc, blk + blen, sizeof(blk) - blen, ":authority", "localhost");
    if (n <= 0) { hpack_free(&enc); return -1; }
    blen += (size_t)n;
    hpack_free(&enc);
    if (cap < 9 + blen) return -1;

    struct nl_h2_frame_header h;
    memset(&h, 0, sizeof(h));
    h.length = (uint32_t)blen;
    h.type = NL_H2_FRAME_HEADERS;
    h.flags = 0x04;   /* END_HEADERS；不置 END_STREAM（隧道需双向） */
    h.stream_id = stream_id;
    h2_frame_header_write(frame, &h);
    memcpy(frame + 9, blk, blen);
    return 9 + (int)blen;
}

static void test_h2_websocket(void) {
    printf("\n[用例] H2 WebSocket（RFC 8441 Extended CONNECT）\n");
    struct nl_http2_connection conn;
    h2_connection_init(&conn, 0);

    /* 1) 默认（无 WS 回调）SETTINGS 不含 ENABLE_CONNECT_PROTOCOL */
    g_ws_cap_len = 0;
    h2_send_settings(&g_ws_io, 0, &conn);
    int has_cp = 0;
    for (size_t i = 9; i + 6 <= g_ws_cap_len; i += 6) {
        uint16_t id = ((uint16_t)g_ws_cap[i] << 8) | g_ws_cap[i + 1];
        if (id == NL_H2_SETTINGS_ENABLE_CONNECT_PROTOCOL) has_cp = 1;
    }
    expect("默认 SETTINGS 不含 Extended CONNECT", has_cp ? 0 : 1, 1);

    /* 2) 注册 WS 回调后 SETTINGS 宣告 ENABLE_CONNECT_PROTOCOL=1 */
    conn.ws_on_message = h2_ws_on_msg;
    conn.ws_on_close = h2_ws_on_close;
    conn.local_settings.enable_connect_protocol = 1;
    g_ws_cap_len = 0;
    h2_send_settings(&g_ws_io, 0, &conn);
    int cp_val = -1;
    for (size_t i = 9; i + 6 <= g_ws_cap_len; i += 6) {
        uint16_t id = ((uint16_t)g_ws_cap[i] << 8) | g_ws_cap[i + 1];
        uint32_t val = ((uint32_t)g_ws_cap[i + 2] << 24) |
                       ((uint32_t)g_ws_cap[i + 3] << 16) |
                       ((uint32_t)g_ws_cap[i + 4] << 8) |
                       (uint32_t)g_ws_cap[i + 5];
        if (id == NL_H2_SETTINGS_ENABLE_CONNECT_PROTOCOL) cp_val = (int)val;
    }
    expect("SETTINGS 宣告 ENABLE_CONNECT_PROTOCOL=1", cp_val, 1);

    /* 3) 客户端发 Extended CONNECT HEADERS */
    uint8_t req[1024];
    int reqlen = build_h2_connect_headers("CONNECT", "websocket", "/ws", 1,
                                          req, sizeof(req));
    expect("构造 Extended CONNECT 头块", reqlen > 0 ? 1 : 0, 1);
    g_ws_cap_len = 0;
    expect("H2 处理 Extended CONNECT",
           h2_process_frame(&g_ws_io, 0, &conn, req, (size_t)reqlen, NULL, NULL), 0);

    /* 应发 HEADERS :status=200（END_HEADERS，不置 END_STREAM） */
    expect("已发送响应头帧", g_ws_cap_len >= 9 ? 1 : 0, 1);
    uint32_t sid = (g_ws_cap_len >= 9)
        ? (((uint32_t)(g_ws_cap[5] & 0x7F) << 24) | ((uint32_t)g_ws_cap[6] << 16) |
           ((uint32_t)g_ws_cap[7] << 8) | (uint32_t)g_ws_cap[8]) : 0;
    int is_hdr = (g_ws_cap_len >= 9 && g_ws_cap[3] == NL_H2_FRAME_HEADERS);
    int eh = (g_ws_cap_len >= 9 && (g_ws_cap[4] & 0x04) != 0);
    int no_es = (g_ws_cap_len >= 9 && (g_ws_cap[4] & 0x01) == 0);
    expect("响应为 HEADERS 且流=1", (is_hdr && sid == 1) ? 1 : 0, 1);
    expect("响应 END_HEADERS 且不结束流", (eh && no_es) ? 1 : 0, 1);
    {
        struct hpack_context dec;
        hpack_init(&dec);
        size_t off = 9;
        int status_ok = 0;
        char nm[128], val[4096];
        while (off < g_ws_cap_len) {
            size_t used = 0;
            if (hpack_decode_header(&dec, g_ws_cap + off, g_ws_cap_len - off,
                                    nm, val, &used) != 0 || used == 0) break;
            if (strcmp(nm, ":status") == 0 && strcmp(val, "200") == 0) status_ok = 1;
            off += used;
        }
        hpack_free(&dec);
        expect("响应 :status 200", status_ok, 1);
    }
    struct nl_http2_stream* st = conn.streams;
    expect("流已进入 WS 隧道", (st && st->ws != NULL) ? 1 : 0, 1);

    /* 4) 客户端 DATA 帧携带掩码 TEXT "hello" */
    uint8_t df[9 + 11];
    memset(df, 0, sizeof(df));
    {
        unsigned char mask[4] = {0x11, 0x22, 0x33, 0x44};
        const char* msg = "hello";
        df[9] = 0x81;
        df[10] = (uint8_t)(0x80 | 5);
        memcpy(df + 11, mask, 4);
        for (int i = 0; i < 5; i++)
            df[15 + i] = (uint8_t)(msg[i] ^ mask[i % 4]);
        struct nl_h2_frame_header h;
        memset(&h, 0, sizeof(h));
        h.length = 11;   /* ws 2B 头 + 4B 掩码 + 5B 载荷 */
        h.type = NL_H2_FRAME_DATA;
        h.flags = 0;
        h.stream_id = 1;
        h2_frame_header_write(df, &h);
        expect("处理 WS DATA",
               h2_process_frame(&g_ws_io, 0, &conn, df, sizeof(df), NULL, NULL), 0);
    }
    expect("WS 回调收到 TEXT",
           (g_h2_ws_msgs == 1 && g_h2_ws_op == 1 &&
            strcmp(g_h2_ws_msg, "hello") == 0) ? 1 : 0, 1);

    /* 5) 服务端会话推送 TEXT "pong" → 该流 DATA 帧（未掩码 WS 帧） */
    g_ws_cap_len = 0;
    expect("服务端 WS 发送",
           nl_ws_session_send(g_h2_ws_conn, "pong", 4, 1), 0);
    expect("发送产生 DATA 帧", g_ws_cap_len >= 15 ? 1 : 0, 1);
    if (g_ws_cap_len >= 15) {
        int ok = (g_ws_cap[3] == NL_H2_FRAME_DATA && g_ws_cap[4] == 0 &&
                  g_ws_cap[9] == 0x81 && g_ws_cap[10] == 0x04 &&
                  memcmp(g_ws_cap + 11, "pong", 4) == 0);
        expect("DATA 帧内含服务端 TEXT 帧", ok ? 1 : 0, 1);
    }

    /* 6) 客户端 CLOSE（掩码）→ 回 CLOSE、结束流、on_close 恰好一次 */
    uint8_t cf[9 + 8];
    memset(cf, 0, sizeof(cf));
    {
        unsigned char cm[4] = {1, 2, 3, 4};
        cf[9] = 0x88;
        cf[10] = (uint8_t)(0x80 | 2);
        memcpy(cf + 11, cm, 4);
        cf[15] = (unsigned char)(0x03 ^ cm[0]);
        cf[16] = (unsigned char)(0xe8 ^ cm[1]);
        struct nl_h2_frame_header h;
        memset(&h, 0, sizeof(h));
        h.length = 8;   /* 2B 头 + 4B 掩码 + 2B close code */
        h.type = NL_H2_FRAME_DATA;
        h.flags = 0;
        h.stream_id = 1;
        h2_frame_header_write(cf, &h);
        h2_process_frame(&g_ws_io, 0, &conn, cf, sizeof(cf), NULL, NULL);
    }
    expect("CLOSE 后 on_close=1", g_h2_ws_closes, 1);
    expect("CLOSE 后流释放", conn.streams == NULL ? 1 : 0, 1);
    h2_connection_cleanup(&conn);
}

static void test_h2_ws_flow_control(void) {
    printf("\n[用例] H2 WebSocket 逐流窗口流控\n");
    struct nl_http2_connection conn;
    h2_connection_init(&conn, 0);
    conn.ws_on_message = h2_ws_on_msg;
    conn.ws_on_close = h2_ws_on_close;
    conn.local_settings.enable_connect_protocol = 1;
    g_ws_cap_len = 0;
    g_h2_ws_msgs = 0;
    g_h2_ws_closes = 0;

    uint8_t req[1024];
    int reqlen = build_h2_connect_headers("CONNECT", "websocket", "/ws", 1,
                                          req, sizeof(req));
    expect("建立 WS 流",
           h2_process_frame(&g_ws_io, 0, &conn, req, (size_t)reqlen, NULL, NULL), 0);
    struct nl_http2_stream* st = conn.streams;
    expect("WS 流存在", (st && st->ws && st->ws_ctx) ? 1 : 0, 1);
    if (!st || !st->ws) { h2_connection_cleanup(&conn); return; }

    /* 流窗口只给 3 字节：发 5 字节 TEXT（WS 帧 7 字节）→ 先发 3 字节 DATA，余 4 字节入队 */
    st->window_size = 3;
    conn.connection_window_size = 1000;
    g_ws_cap_len = 0;
    expect("WS 发送（流窗口受限）",
           nl_ws_session_send(st->ws, "hello", 5, 1), 0);
    expect("首帧受窗口限制为 3 字节",
           (g_ws_cap_len == 9 + 3) ? 1 : 0, 1);
    if (g_ws_cap_len >= 9) {
        int flen = ((int)g_ws_cap[0] << 16) | ((int)g_ws_cap[1] << 8) | g_ws_cap[2];
        expect("首 DATA 帧长度=3", flen, 3);
    }
    expect("剩余数据在逐流队列中",
           (st->ws_out_len > st->ws_out_off) ? 1 : 0, 1);

    /* 流 1 WINDOW_UPDATE(+10) → 续发剩余 4 字节 */
    uint8_t wu[9 + 4];
    struct nl_h2_frame_header h;
    memset(&h, 0, sizeof(h));
    h.length = 4;
    h.type = NL_H2_FRAME_WINDOW_UPDATE;
    h.flags = 0;
    h.stream_id = 1;
    h2_frame_header_write(wu, &h);
    wu[9] = 0; wu[10] = 0; wu[11] = 0; wu[12] = 10;
    g_ws_cap_len = 0;
    expect("处理流 WINDOW_UPDATE",
           h2_process_frame(&g_ws_io, 0, &conn, wu, sizeof(wu), NULL, NULL), 0);
    expect("续发剩余 4 字节", (g_ws_cap_len == 9 + 4) ? 1 : 0, 1);
    if (g_ws_cap_len >= 9) {
        int flen = ((int)g_ws_cap[0] << 16) | ((int)g_ws_cap[1] << 8) | g_ws_cap[2];
        expect("续发 DATA 帧长度=4", flen, 4);
        expect("续发字节顺序正确", memcmp(g_ws_cap + 9, "ello", 4), 0);
    }
    expect("逐流发送队列已清空",
           st->ws_out_off == st->ws_out_len ? 1 : 0, 1);

    /* 连接窗口限制：流窗口足够、连接窗口=2 → 先发 2 字节 DATA，其余入队 */
    st->window_size = 1000;
    conn.connection_window_size = 2;
    g_ws_cap_len = 0;
    expect("WS 发送（连接窗口受限）",
           nl_ws_session_send(st->ws, "abc", 3, 1), 0);
    expect("连接窗口受限只发 2 字节",
           (g_ws_cap_len == 9 + 2) ? 1 : 0, 1);
    memset(&h, 0, sizeof(h));
    h.length = 4;
    h.type = NL_H2_FRAME_WINDOW_UPDATE;
    h.flags = 0;
    h.stream_id = 0;
    h2_frame_header_write(wu, &h);
    wu[9] = 0; wu[10] = 0; wu[11] = 0; wu[12] = 10;
    g_ws_cap_len = 0;
    expect("处理连接 WINDOW_UPDATE",
           h2_process_frame(&g_ws_io, 0, &conn, wu, sizeof(wu), NULL, NULL), 0);
    expect("连接更新后续发剩余 3 字节",
           (g_ws_cap_len == 9 + 3) ? 1 : 0, 1);

    h2_connection_cleanup(&conn);
}

/* 端到端（内存流）验证 nl_http_run_h2_session：SETTINGS 广告、Extended
 * CONNECT 建隧道、DATA 驱动 WS 回调、回调内推送回写 DATA 帧。 */
typedef struct mock_h2_stream_ctx {
    const uint8_t* in;
    size_t in_len, in_off;
    uint8_t out[16384];
    size_t out_len;
} mock_h2_stream_ctx_t;

static long mock_h2_recv(void* ctx, char* buf, size_t len) {
    mock_h2_stream_ctx_t* c = (mock_h2_stream_ctx_t*)ctx;
    if (c->in_off >= c->in_len) return 0;
    size_t n = c->in_len - c->in_off;
    if (n > len) n = len;
    memcpy(buf, c->in + c->in_off, n);
    c->in_off += n;
    return (long)n;
}
static int mock_h2_send(void* ctx, const char* data, size_t len) {
    mock_h2_stream_ctx_t* c = (mock_h2_stream_ctx_t*)ctx;
    if (len > sizeof(c->out) - c->out_len)
        len = sizeof(c->out) - c->out_len;
    memcpy(c->out + c->out_len, data, len);
    c->out_len += len;
    return 0;
}

static void h2_ws_echo_msg(void* conn, const void* data, size_t len,
                           int opcode, void* ud) {
    (void)data; (void)len; (void)opcode; (void)ud;
    g_h2_ws_msgs++;
    (void)nl_ws_session_send(conn, "ok", 2, 1);
}

static void test_h2_ws_runner(void) {
    printf("\n[用例] nl_http_run_h2_session + H2 WebSocket\n");
    static uint8_t inbuf[1024];
    size_t in_len = 0;
    const char* preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    memcpy(inbuf + in_len, preface, 24);
    in_len += 24;

    /* 客户端 SETTINGS：ENABLE_CONNECT_PROTOCOL=1 */
    {
        struct nl_h2_frame_header h;
        memset(&h, 0, sizeof(h));
        h.length = 6;
        h.type = NL_H2_FRAME_SETTINGS;
        h.flags = 0;
        h.stream_id = 0;
        h2_frame_header_write(inbuf + in_len, &h);
        in_len += 9;
        inbuf[in_len++] = 0x00;
        inbuf[in_len++] = NL_H2_SETTINGS_ENABLE_CONNECT_PROTOCOL;
        inbuf[in_len++] = 0x00;
        inbuf[in_len++] = 0x00;
        inbuf[in_len++] = 0x00;
        inbuf[in_len++] = 0x01;
    }
    /* 客户端 Extended CONNECT HEADERS */
    {
        int n = build_h2_connect_headers("CONNECT", "websocket", "/ws", 1,
                                         inbuf + in_len,
                                         sizeof(inbuf) - in_len);
        if (n > 0) in_len += (size_t)n;
        expect("构造 Extended CONNECT 输入", n > 0 ? 1 : 0, 1);
    }
    /* 客户端 DATA：掩码 TEXT "hi" */
    {
        unsigned char mask[4] = {5, 6, 7, 8};
        uint8_t* p = inbuf + in_len;
        struct nl_h2_frame_header h;
        memset(&h, 0, sizeof(h));
        h.length = 2 + 4 + 2;
        h.type = NL_H2_FRAME_DATA;
        h.flags = 0;
        h.stream_id = 1;
        h2_frame_header_write(p, &h);
        in_len += 9;
        inbuf[in_len++] = 0x81;
        inbuf[in_len++] = (uint8_t)(0x80 | 2);
        memcpy(inbuf + in_len, mask, 4);
        in_len += 4;
        inbuf[in_len++] = (uint8_t)('h' ^ mask[0]);
        inbuf[in_len++] = (uint8_t)('i' ^ mask[1]);
    }

    mock_h2_stream_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.in = inbuf;
    ctx.in_len = in_len;
    nl_http_stream_t st;
    st.ctx = &ctx;
    st.recv = mock_h2_recv;
    st.send = mock_h2_send;
    g_h2_ws_msgs = 0;
    g_h2_ws_closes = 0;

    expect("运行 H2 会话",
           nl_http_run_h2_session(&st, NULL, NULL, h2_ws_echo_msg,
                                  h2_ws_on_close, NULL), 0);
    expect("H2 WS 回调触发", g_h2_ws_msgs, 1);
    expect("连接结束 on_close=1", g_h2_ws_closes, 1);

    /* 校验服务端 SETTINGS 含 ENABLE_CONNECT_PROTOCOL=1（首帧，stream 0） */
    int has_cp = 0;
    if (ctx.out_len >= 9 && ctx.out[3] == NL_H2_FRAME_SETTINGS) {
        size_t flen = ((size_t)ctx.out[0] << 16) | ((size_t)ctx.out[1] << 8) | ctx.out[2];
        for (size_t i = 9; i + 6 <= 9 + flen; i += 6) {
            uint16_t id = ((uint16_t)ctx.out[i] << 8) | ctx.out[i + 1];
            uint32_t val = ((uint32_t)ctx.out[i + 2] << 24) |
                           ((uint32_t)ctx.out[i + 3] << 16) |
                           ((uint32_t)ctx.out[i + 4] << 8) |
                           (uint32_t)ctx.out[i + 5];
            if (id == NL_H2_SETTINGS_ENABLE_CONNECT_PROTOCOL && val == 1) has_cp = 1;
        }
    }
    expect("服务端 SETTINGS 宣告 Extended CONNECT", has_cp, 1);

    /* 输出中应含服务端回推的 DATA 帧：载荷=未掩码 TEXT "ok"（0x81 0x02 'o' 'k'） */
    int has_ok = 0;
    for (size_t off = 0; off + 9 <= ctx.out_len; ) {
        size_t flen = ((size_t)ctx.out[off] << 16) |
                      ((size_t)ctx.out[off + 1] << 8) | ctx.out[off + 2];
        if (off + 9 + flen > ctx.out_len) break;
        if (ctx.out[off + 3] == NL_H2_FRAME_DATA && flen == 4 &&
            memcmp(ctx.out + off + 9, "\x81\x02ok", 4) == 0)
            has_ok = 1;
        off += 9 + flen;
    }
    expect("服务端回推 DATA 内含 TEXT 帧", has_ok, 1);
}

/* 增量 H2 连接状态机（事件驱动传输）：同一份输入按 5 字节切分喂入，
 * 模拟 TCP 拆包；验证 SETTINGS 广告、Extended CONNECT、WS 回调与输出帧。 */
static void test_h2_incremental_conn(void) {
    printf("\n[用例] 增量 H2 连接状态机（分片 feed）\n");
    static uint8_t inbuf[2048];
    size_t in_len = 0;
    const char* preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    memcpy(inbuf + in_len, preface, 24);
    in_len += 24;
    {
        struct nl_h2_frame_header h;
        memset(&h, 0, sizeof(h));
        h.length = 6;
        h.type = NL_H2_FRAME_SETTINGS;
        h.stream_id = 0;
        h2_frame_header_write(inbuf + in_len, &h);
        in_len += 9;
        inbuf[in_len++] = 0x00;
        inbuf[in_len++] = NL_H2_SETTINGS_ENABLE_CONNECT_PROTOCOL;
        inbuf[in_len++] = 0x00;
        inbuf[in_len++] = 0x00;
        inbuf[in_len++] = 0x00;
        inbuf[in_len++] = 0x01;
    }
    {
        int n = build_h2_connect_headers("CONNECT", "websocket", "/ws", 1,
                                         inbuf + in_len,
                                         sizeof(inbuf) - in_len);
        expect("构造增量 H2 Extended CONNECT 输入", n > 0 ? 1 : 0, 1);
        if (n > 0) in_len += (size_t)n;
    }
    {
        unsigned char mask[4] = {5, 6, 7, 8};
        uint8_t* p = inbuf + in_len;
        struct nl_h2_frame_header h;
        memset(&h, 0, sizeof(h));
        h.length = 2 + 4 + 2;
        h.type = NL_H2_FRAME_DATA;
        h.stream_id = 1;
        h2_frame_header_write(p, &h);
        in_len += 9;
        inbuf[in_len++] = 0x81;
        inbuf[in_len++] = (uint8_t)(0x80 | 2);
        memcpy(inbuf + in_len, mask, 4);
        in_len += 4;
        inbuf[in_len++] = (uint8_t)('h' ^ mask[0]);
        inbuf[in_len++] = (uint8_t)('i' ^ mask[1]);
    }

    nl_http_h2_conn_t* c = NULL;
    expect("增量 H2 init",
           nl_http_h2_conn_init(&c, NULL, NULL, h2_ws_echo_msg,
                                h2_ws_on_close, NULL), 0);
    if (!c) return;
    g_h2_ws_msgs = 0;
    g_h2_ws_closes = 0;
    int fatal = 0;
    for (size_t off = 0; off < in_len; ) {
        size_t step = 5;
        if (step > in_len - off) step = in_len - off;
        int frc = nl_http_h2_conn_feed(c, (const char*)inbuf + off, step);
        if (frc < 0) { fatal = 1; break; }
        if (frc == 1) break;
        off += step;
    }
    expect("增量 H2 分片 feed 无错误", fatal, 0);
    expect("增量 H2 WS 回调触发", g_h2_ws_msgs, 1);

    static uint8_t outbuf[32768];
    size_t out_len = 0;
    for (;;) {
        size_t l = 0;
        const char* p = nl_http_h2_conn_output(c, &l);
        if (!p || l == 0) break;
        if (out_len + l > sizeof(outbuf)) break;
        memcpy(outbuf + out_len, p, l);
        out_len += l;
        nl_http_h2_conn_consume(c, l);
    }
    expect("增量 H2 有协议输出", out_len > 0 ? 1 : 0, 1);
    expect("增量 H2 消费后无待发", nl_http_h2_conn_pending_output(c), 0);

    int has_cp = 0, has_ok = 0, has_headers = 0;
    for (size_t off = 0; off + 9 <= out_len; ) {
        size_t flen = ((size_t)outbuf[off] << 16) |
                      ((size_t)outbuf[off + 1] << 8) | outbuf[off + 2];
        if (off + 9 + flen > out_len) break;
        uint8_t type = outbuf[off + 3];
        if (type == NL_H2_FRAME_SETTINGS) {
            for (size_t i = off + 9; i + 6 <= off + 9 + flen; i += 6) {
                uint16_t id = ((uint16_t)outbuf[i] << 8) | outbuf[i + 1];
                if (id == NL_H2_SETTINGS_ENABLE_CONNECT_PROTOCOL) has_cp = 1;
            }
        } else if (type == NL_H2_FRAME_HEADERS) {
            uint32_t sid = ((uint32_t)(outbuf[off + 5] & 0x7F) << 24) |
                           ((uint32_t)outbuf[off + 6] << 16) |
                           ((uint32_t)outbuf[off + 7] << 8) | outbuf[off + 8];
            if (sid == 1 && (outbuf[off + 4] & 0x04)) has_headers = 1;
        } else if (type == NL_H2_FRAME_DATA && flen == 4 &&
                   memcmp(outbuf + off + 9, "\x81\x02ok", 4) == 0) {
            has_ok = 1;
        }
        off += 9 + flen;
    }
    expect("增量 H2 SETTINGS 宣告 Extended CONNECT", has_cp, 1);
    expect("增量 H2 响应 HEADERS 已发送", has_headers, 1);
    expect("增量 H2 回推 DATA 内含 TEXT 帧", has_ok, 1);
    expect("增量 H2 尚未要求关闭", nl_http_h2_conn_should_close(c), 0);

    nl_http_h2_conn_free(c);
    expect("增量 H2 释放触发 on_close", g_h2_ws_closes, 1);
}

int main(void) {
    printf("=== HTTP/2 帧回环回归测试 ===\n");

    test_h2_frame_roundtrip();
    test_shortname_accessors();
    test_huffman_vectors();
    test_hpack_roundtrip();
    test_connection_init();
    test_frame_state_machine();
    test_send_frames();
    test_http1_boundaries();
    test_dechunk_safety();
    test_h2_send_headers_split();
    test_h2_websocket();
    test_h2_ws_flow_control();
    test_h2_ws_runner();
    test_h2_incremental_conn();

    printf("\n=== 结果：%d/%d 通过，%d 失败 ===\n",
           g_total - g_fail, g_total, g_fail);
    return g_fail == 0 ? 0 : 1;
}
