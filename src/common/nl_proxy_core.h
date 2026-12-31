/*
 * nl_proxy_core.h - 反向代理会话层（平台无关纯逻辑）
 *
 * 背景：反代引擎在 Windows(IOCP) / Linux(epoll) / macOS(kqueue) 三处各写了一份
 * 相同逻辑，同一个缺陷要修三次，且两端无法在本机编译验证。本模块把与 IO 模型
 * 无关的部分集中到此：
 *   1) 上游请求重组（首行改写 + 客户端头透传 + XFF + 空行终止符）
 *   2) 上游响应 framing 状态机（Content-Length / chunked / 无 body / 101 隧道）
 *   3) 路由路径匹配（剥离 query）
 *   4) https 扩展必需能力契约（反代 HTTPS 上游）
 *
 * 平台层只保留：socket、事件注册、收发、连接池、槽位生命周期。
 * 纯逻辑不持有 fd、不阻塞、不分配内存（行缓冲由调用方提供）。
 */
#ifndef NL_PROXY_CORE_H
#define NL_PROXY_CORE_H

#include <stddef.h>
#include <stdint.h>
/* legacy 请求解析收敛需要 nl_http_method_t（netleaf.h 仅依赖标准库头，
 * 相对路径 include 与平台文件同款，任何 TU 均可解析） */
#include "../include/netleaf.h"

/* Windows 共享库导出（与 nl_uri.h 同机制）：核心库以 NL_EXPORTS 编译，
 * 直接消费本头的测试/扩展按 dllimport 引用。第195轮新增的公共 API
 * （目录转发）需要被 test_web_engine 直接链接，故统一补上导出标记。 */
#ifndef NL_API
    #ifdef _WIN32
        #ifdef NL_EXPORTS
            #define NL_API __declspec(dllexport)
        #else
            #define NL_API __declspec(dllimport)
        #endif
    #else
        #define NL_API
    #endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 上游响应 framing 状态 ---------------- */
#define NL_PX_UP_HDR     0  /* 响应头未收全 */
#define NL_PX_UP_CL      1  /* 按 Content-Length 计 body */
#define NL_PX_UP_CHUNK   2  /* Transfer-Encoding: chunked */
#define NL_PX_UP_DONE    3  /* 完成，连接可复用 */
#define NL_PX_UP_EOF     4  /* 不可复用（body 以 EOF 结束 / Connection: close） */
#define NL_PX_UP_TUNNEL  5  /* 101 已升级为透明隧道（WS / Upgrade），不可复用 */

/* ---------------- chunked 子状态 ---------------- */
#define NL_PX_CHUNK_SIZE    0
#define NL_PX_CHUNK_DATA    1
#define NL_PX_CHUNK_CRLF    2
#define NL_PX_CHUNK_TRAILER 3

/*
 * 解析上下文：平台层可直接用数组映射（逐字段拷贝进出），
 * 也可整体持有。linebuf 由调用方提供（建议 >= 8192，至少 64）。
 */
typedef struct nl_px_ctx {
    uint8_t  up_parse;      /* NL_PX_UP_* */
    uint8_t  chunk_state;   /* NL_PX_CHUNK_* */
    uint8_t  req_is_head;   /* 对应请求是 HEAD（响应无 body） */
    int64_t  up_cl;         /* 剩余 Content-Length */
    int64_t  chunk_rem;     /* 当前 chunk 剩余字节 */
    int      up_hlen;       /* linebuf 已用长度 */
    int      resp_status;   /* 上游响应状态码（首行 "HTTP/1.x NNN"，0=未解析；
                             * INFO 档访问日志用，每响应只解析一次） */
    char*    linebuf;       /* 响应头 / chunk 行缓冲（非拥有） */
    size_t   linecap;       /* linebuf 容量 */
} nl_px_ctx;

/* 初始化上下文（linebuf 由调用方持有，需活到上下文销毁） */
void nl_px_ctx_init(nl_px_ctx* c, char* linebuf, size_t linecap);
/* 复位为“等待响应头”，保留 linebuf */
void nl_px_ctx_reset(nl_px_ctx* c);

/*
 * 上游请求重组。
 *   upstream_host  路由里配置的上游主机（用作 Host 头，保证虚拟主机路由正确）
 *   raw_hdrs/len   客户端首行之后的原始头（含空行之前的各行，可含 body 起始）
 *   peer_ip        真实客户端 IP；NULL/空则不追加 X-Forwarded-For
 * 行为：改写请求行与 Host、追加 XFF、逐行透传客户端头（过滤 Host/XFF，
 *       Connection 原值透传，未自带时补 keep-alive），最后补 CRLF 空行。
 * 返回写入字节数；<0 表示失败（容量不足/参数非法）。
 */
int nl_px_build_request(char* out, size_t out_cap,
                        const char* method, const char* path, const char* proto,
                        const char* upstream_host,
                        const char* raw_hdrs, size_t raw_hdrs_len,
                        const char* peer_ip);

/* TCP 上游：原始字节整包透传。返回字节数，0 表示放不下（保持“零转发”）。 */
int nl_px_passthrough(char* out, size_t out_cap, const char* raw, size_t raw_len);

/*
 * 旁路消费被转发给客户端的上游字节，推进 framing 状态。
 * 绝不修改 data（转发必须字节级原样）。
 * 返回推进后的状态（NL_PX_UP_*）。
 */
int nl_px_feed_response(nl_px_ctx* c, const char* data, size_t len);

/* 路由路径匹配：双方都剥离 query string（'?' 之后）后整段比较。 */
int nl_px_path_match(const char* route_path, const char* req_path);

/*
 * 第195轮：目录（前缀）路由匹配——与 nl_px_path_match 同样的规范化流程，
 * 比较放宽为"规范化后的 req_path 以 route_prefix 为前缀"（nginx location
 * 前缀语义）。空前缀返回 0。与 nl_px_path_match 配合实现"精确 > 最长前缀"。
 */
NL_API int nl_px_path_match_prefix(const char* route_prefix, const char* req_path);

/*
 * 第195轮：目录转发的上游请求路径改写（nginx proxy_pass URI 拼接语义）。
 *   match_path / is_prefix  命中路由的 path 与是否目录（前缀）路由
 *   up_uri                  上游 URI（如 "/v1/"）；NULL/空 → 路径原样透传
 *   req_path                客户端原始请求路径（含 query，字节原样）
 * up_uri 为空：直接透传（nginx `proxy_pass http://backend;`）；否则剥掉命中
 * 前缀（精确路由剥整段）拼接 up_uri 并原样挂回 ?query；原始 path 不以
 * match_path 字面开头时安全回退原样透传。返回写入字节数（不含 NUL），
 * <0 表示容量不足/参数非法。out 建议 >= 4096。
 */
NL_API int nl_px_dir_rewrite(const char* match_path, int is_prefix,
                             const char* up_uri, const char* req_path,
                             char* out, size_t cap);

/* 忽略大小写前缀比较（prefix 必须是全小写字面量）。 */
int nl_px_ci_starts(const char* s, size_t n, const char* prefix);

/* ---------------- HTTP 请求行解析 ----------------
 * 输入首行（不含结尾 LF；多传的 '\r' 会被去掉）。
 * 三平台反代引擎与旧单线程处理路径此前各自手写同一段空格切分，统一在此。
 * 成功返回 0，三个输出均 NUL 结尾（path 保留 query，由路由匹配自行剥离）；
 * 字段为空 / 超长 / 缺少空格返回 -1。不分配内存、不修改入参。
 */
int nl_px_parse_request_line(const char* line, size_t len,
                             char* method, size_t mcap,
                             char* path, size_t pcap,
                             char* proto, size_t vcap);

/* ---------------- legacy 请求解析与连接复用判定（三平台收敛） ----------------
 * 原为三平台各自一份 static 副本（parse_http_request / legacy_req_keepalive_buf
 * / legacy_resp_declares_close），逐字 diff 确认语义一致（差异仅注释措辞与
 * Windows 缺 memmem 的手写扫描），统一定居于此；Windows 扫描差异由内部
 * 手写匹配消除，三平台共用同一实现。 */

/* 解析返回码：0=完整可处理；1=头未收齐（继续等）；2=头已齐但 body 未收齐
 *（继续等）；-1=非法（CL/TE 冲突、分块错误、坏首行等，调用方 400）。 */
#define NL_PARSE_INCOMPLETE_HDR  1
#define NL_PARSE_INCOMPLETE_BODY 2
#define NL_PARSE_BAD            (-1)

/* 8 KiB engine input: 0 ready/no TE, 1 wait for chunks, -1 reject. */
int nl_px_prepare_upload(char* data, int* length);

/* 完整 chunked 请求就地规范化为 CL，并同步更新有效长度；半包不修改。 */
int nl_px_parse_request_full(char* data, size_t* length, size_t capacity,
                             char* path, size_t path_size,
                             nl_http_method_t* method,
                             const char** body, size_t* body_size);

/* 请求侧 keep-alive 判定：请求行为 HTTP/1.1 且头区 Connection 不含 close
 * → 持久（HTTP/1.0 与未知版本不复用）。粗扫描，忽略大小写。 */
int nl_px_legacy_req_keepalive_buf(const char* d, size_t dl);

/* 响应头前 512 字节是否声明 Connection: close（忽略大小写）。 */
int nl_px_legacy_resp_declares_close(const char* r, size_t n);

/* ---------------- 每上游连接的 framing 状态 ----------------
 * 平台层旧实现用 6 个并行数组承载同一份状态；统一为一个结构体数组，
 * 既减少分配与缓存行占用，也避免三端字段映射逻辑漂移。
 */
typedef struct nl_px_upstate {
    uint8_t up_parse;      /* NL_PX_UP_* */
    uint8_t chunk_state;   /* NL_PX_CHUNK_* */
    uint8_t req_is_head;   /* 对应请求是 HEAD */
    int64_t up_cl;         /* 剩余 Content-Length */
    int64_t chunk_rem;     /* 当前 chunk 剩余字节 */
    int     up_hlen;       /* linebuf 已用长度 */
    int     resp_status;   /* 上游响应状态码（0=未解析；INFO 档访问日志用） */
} nl_px_upstate;

/* 复位为“等待响应头”（req_is_head 一并清零） */
void nl_px_upstate_reset(nl_px_upstate* st);

/*
 * 旁路消费被转发给客户端的上游字节，推进 framing 状态。
 * linebuf 由调用方按连接提供（建议 >= 8192）；绝不修改 data。
 * 返回推进后的状态（NL_PX_UP_*）；参数非法时原样返回当前状态。
 */
int nl_px_upstate_feed(nl_px_upstate* st, char* linebuf, size_t linecap,
                       const char* data, size_t len);

/* ---------------- 本地响应头构造（content/file/redirect） ----------------
 * 三平台此前各自内联同一组模板字符串；统一后只有一份字节序列。
 * keepalive：1 = 头写 Connection: keep-alive（调用方必须真正复用连接），
 *            0 = 头写 Connection: close（调用方响应完必须关闭连接）。
 *            头值必须与实际连接行为一致，禁止"空壳"声明。
 * 返回写入的头字节数；<0 表示容量不足或参数非法。
 */
int nl_px_build_redirect_head(char* out, size_t cap, int code, const char* location,
                              int keepalive);
int nl_px_build_body_head(char* out, size_t cap, const char* content_type,
                          long long content_len, int chunked, int keepalive);

/* ---------------- 第206轮去重：三平台重复纯逻辑收敛到此处 ----------------
 * 三平台引擎此前各自手写 method 解析 if 链 / TRACE 响应头 / CONNECT 白名单，
 * 与 nl_px_parse_request_line 同理（该函数即为去重而生）。 */

/* method 字符串 → nl_http_method_t（netleaf.h 枚举的整值）。
 * 与原三平台 if 链逐字一致：方法区分大小写，未知/NULL 返回 NL_METHOD_UNKNOWN。 */
int nl_px_parse_method(const char* method_str);

/* 头区按名定位值范围（大小写不敏感，值已裁首尾空白）——原地指针，
 * 不复制不截断（超长头的尾部内容仍可访问）。lname 须为小写；找到返回 1。
 * 第88轮去重：nl_access（XFF/凭据）与 nl_rest_header 共用此一份实现。 */
int nl_px_hdr_span(const char* hdrs, size_t hdrs_len, const char* lname,
                   const char** vs, size_t* vlen);

/* nl_http_method_t → 方法名字符串（日志用；未知值返回 "UNKNOWN"） */
const char* nl_px_method_name(int method);

/* 构造 TRACE 回显响应头（200 + Content-Type: message/http + CL + Connection，
 * RFC 9110 §9.3.1）。写入 out（调用方给 >=256 字节），返回写入字节数；
 * 参数非法或容量不足返回 -1（调用方回 500）。 */
int nl_px_trace_header(char* out, size_t cap, int ka, int raw_len);

/* CONNECT 成功隧道响应头（三平台 ok_hdr 统一）。 */
#define NL_PX_CONNECT_OK_HDR "HTTP/1.1 200 Connection Established\r\n\r\n"

/* CONNECT 白名单条数上限（三平台 server 结构固定 16，不扩容）。 */
#define NL_CONNECT_ALLOW_MAX 16

/* CONNECT 白名单登记：锁内主体（调用方负责加平台互斥锁）。
 * host 非空拷贝、port 原样存；满 NL_CONNECT_ALLOW_MAX 或参数非法返回 -1。 */
int nl_px_connect_allow_add(char (*allow_host)[256], int* allow_port, int* cnt,
                            int max, const char* host, int port);

/* CONNECT 白名单匹配：遍历 cnt 条，host 不区分大小写（ASCII），
 * allow_port=0 表示任意端口。返回 1=放行。 */
int nl_px_connect_allowed(char (*allow_host)[256], int* allow_port, int cnt,
                          const char* thost, int tport);

/* ---------------- 第204轮：请求侧 keep-alive 判定（连接状态机） ----------------
 * 返回 1 = 响应完成后可复用连接，0 = 必须关闭。
 *   HTTP/1.1 默认持久，请求头 Connection: close 则关；
 *   HTTP/1.0 默认关闭，请求头 Connection: keep-alive 才复用；
 *   规范化后仍残留 Transfer-Encoding（状态机只按 Content-Length 消费）、
 *   Content-Length 非法、非 HTTP/1.x 一律关闭。
 * proto 来自 nl_px_parse_request_line（NUL 结尾）；hdrs 为请求头原始切片
 * （请求行之后到 \r\n\r\n，可不含结尾空行），不要求 NUL 结尾。
 */
int nl_px_req_keepalive(const char* proto, const char* hdrs, size_t hdrs_len);
/* 解析请求 Content-Length：>=0 长度（无该头为 0）；-1 = 仍有 TE 或非法
 *（调用方应按不可复用处理）。 */
long long nl_px_req_content_length(const char* hdrs, size_t hdrs_len);
/* 安全 chunked 解块（第110轮，外部审计高危修复）：d/n 为完整 chunked
 * 响应体切片，输出 malloc 缓冲（调用方 free），长度写入 *out_len，
 * 输出恒 <= n。畸形/超长 chunk 行按已解析部分返回（不再回绕越界），
 * NULL 仅当 malloc 失败。原 nl_h2_dechunk / pl_dechunk 两份重复实现
 * 收敛于此。 */
char* nl_px_dechunk(const char* d, size_t n, size_t* out_len);
/* 第211轮：单次行遍历同时得出 keep-alive 与 Content-Length（语义与上两函数
 * 组合一致，热路径每请求省 2 次完整头扫描）。ka_out 可为 NULL。 */
long long nl_px_req_eval(const char* proto, const char* hdrs, size_t hdrs_len,
                         int* ka_out);
/* 第211轮：memchr 定位 "\r\n\r\n"（返回匹配起点，未找到返回 NULL）。 */
const char* nl_px_find_hdr_end(const char* buf, size_t len);

/* ---------------- 第206轮：WebSocket 进引擎（HTTP/WS 同端口） ----------------
 * 升级请求头校验与客户端帧头解析为三平台完全相同的纯逻辑，收敛于此；
 * 101 构造 / 掩码还原 / 服务端帧构造已在 src/common/nl_ws_frame.h（只读复用）。 */

/* 帧累积缓冲上限（1MB）：单帧总长超过即判协议违规关连接；升级后 hbuf
 * 按需 realloc 到 帧总长+1（不变量：容量恒 >= 8193，见平台层注释）。 */
#define NL_WS_ACC_MAX (1024 * 1024)

/*
 * 校验 HTTP 升级请求头是否为合法 WebSocket 升级。
 *   hdrs/hdrs_len  请求行之后的原始头切片（到 \r\n\r\n，可不含结尾空行），
 *                  不要求 NUL 结尾。
 * 返回 1 = 合法（Upgrade 头含 token "websocket" + Connection 头含 token
 * "upgrade" + 存在 Sec-WebSocket-Key，均不区分大小写）；0 = 不满足。
 * 平台层命中 1 后用 nl_ws_build_101_response 生成 101 并切 WS 帧阶段。
 */
int nl_px_ws_upgrade_check(const char* hdrs, size_t hdrs_len);

/*
 * 解析已累积的客户端帧头（RFC 6455 §5.2，客户端帧必须掩码）。
 *   返回 -1 = 头未收齐（需更多字节）；
 *         -2 = 协议错误（RSV 非 0 / 未掩码 / 非法 opcode / 控制帧 payload
 *              >125 / 帧总长超 NL_WS_ACC_MAX），调用方应关连接；
 *          0 = 头完整：*out_total=帧总长（头+4 掩码+payload），
 *              *out_hdr=头部字节数，*out_payload=payload 长度，
 *              *out_op=opcode（nl_ws_opcode_t 整值）。
 * 不修改入参、不分配内存。
 */
int nl_px_ws_frame_header(const char* d, size_t n, size_t* out_total,
                          size_t* out_hdr, size_t* out_payload, int* out_op);

/* ==================================================================
 * https 扩展必需能力契约（方案 C）
 *
 * 反代到 HTTPS 上游要求 https 扩展提供“在既有 TCP 连接上建立 TLS 并持续
 * 收发”的能力。仅握手不够：握手后的所有读写都必须走 TLS 会话，因此契约
 * 以会话对象为准。
 *
 * 扩展必须导出（ext_id = "https"）：
 *   nlh_tls_conn_wrap(sock, host, &alpn) -> void*   必需
 *   nlh_tls_conn_read(conn, buf, len)   -> int      必需，>0 字节数，0 暂无数据，<0 错误/EOF
 *   nlh_tls_conn_write(conn, buf, len)  -> int      必需，>0 已写，0 暂不可写，<0 错误
 *   nlh_tls_conn_free(conn)             -> void     必需
 * 会话为非阻塞语义（wrap 成功即把底层 socket 置为非阻塞），由调用方事件循环驱动。
 * 旧版单向钩子（可选，仅握手、不可用于后续收发）：
 *   nl_tls_handshake(sock, host) -> int             可选
 *
 * 契约不满足时，反代必须让该连接失败（502），禁止明文回退。
 * ================================================================== */
#define NL_PX_TLS_CONTRACT_VERSION 1

typedef struct nl_px_tls_api {
    int version;                                                    /* >= 1 */
    void* (*conn_wrap)(int sock, const char* host, const char** out_alpn);
    int   (*conn_read)(void* conn, void* buf, int len);
    int   (*conn_write)(void* conn, const void* buf, int len);
    void  (*conn_free)(void* conn);
    int   (*handshake)(int sock, const char* host);                  /* 可选 */
    /* 可选（非阻塞握手，事件循环驱动）：
     *   conn_wrap_nb 创建会话但不等待握手；conn_handshake 推进一小步
     *   (1=完成 / 0=需等待，direction=1读2写 / <0 错)。 */
    void* (*conn_wrap_nb)(int sock, const char* host, const char** out_alpn);
    int   (*conn_handshake)(void* conn, int sock, int* want);
    const char* (*conn_alpn)(void* conn);
    int   client_impl;              /* 1 = 平台已实现 TLS 流式收发 */
} nl_px_tls_api;

/*
 * 探测 https 扩展契约。返回 1 = 满足（api 已填充），0 = 不满足。
 * 不满足时 nl_px_tls_contract_missing() 给出缺失项说明（静态文本）。
 */
int nl_px_tls_contract_get(nl_px_tls_api* api);
const char* nl_px_tls_contract_missing(void);

/* ==================================================================
 * HTTPS 上游字节隧道（平台无关，一份实现）
 *
 * 在专属线程里把客户端明文与 TLS 上游会话双向对灌：
 *   1) 先通过 api->conn_write 发送 initial（已构造好的上游请求头 + 首包 body）
 *   2) select 双 fd；上游 conn_read 读净后阻塞写客户端；客户端数据走 conn_write
 *   3) 任一侧 EOF/错误/空闲超时结束
 *
 * 所有权：函数返回前关闭 client_fd / upstream_fd，并 api->conn_free(tls_conn)。
 * 不触碰引擎槽位（槽位回收由平台层负责）。返回 0 正常结束，-1 异常结束。
 * ================================================================== */
int nl_px_tls_tunnel_run(intptr_t client_fd, intptr_t upstream_fd,
                         void* tls_conn, const nl_px_tls_api* api,
                         const char* initial, int initial_len,
                         int idle_timeout_ms);

/* ==================================================================
 * 平台公共小工具（三平台/两平台同构实现收敛）
 * ================================================================== */

/* 代理连接槽容量：按逻辑核数 × 64，下限 64、上限 4096。 */
NL_API int nl_px_ring_capacity_from_cpus(int ncpu);

/* 监听暂停后 accept 计数不再增加。满槽是持续状态，不能只依赖一次性计数。 */
static inline int nl_px_engine_full(int count, const int* cap) {
    int limit = __atomic_load_n(cap, __ATOMIC_ACQUIRE);
    return limit > 0 && count >= limit;
}

/* 直连 TCP 目标（getaddrinfo → socket → connect，逐地址族尝试 IPv4/IPv6），
 * 设置 timeout_sec 收发超时防挂死；成功返回 fd（阻塞态），失败返回 -1。
 * POSIX 路径（Linux/macOS）共用；Windows 由平台 SOCKET 实现处理。 */
NL_API int nl_px_connect_timeout(const char* host, int port, int timeout_sec);

/* 每槽位 INFO 档访问日志行（三平台引擎都有等价的 pr_acc/pr_acc_st 字段）：
 * begin 记录 "路径 方法"；status 写状态码；take 取出并清空（返回 malloc 行，
 * 调用方 free）。平台层只负责 INFO 档判定与 nl_filesrv_acc_emit 输出。 */
void nl_px_acc_slot_begin(char** slot, int* st, const char* method, const char* path);
void nl_px_acc_slot_status(char** slot, int* st, int status);
char* nl_px_acc_slot_take(char** slot, int* st, int* out_status);

#ifdef __cplusplus
}
#endif

#endif /* NL_PROXY_CORE_H */
