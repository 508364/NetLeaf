/*
 * nl_access.h - 访问控制（IP 黑白名单 / Token / HTTP Basic Auth，平台无关）
 *
 * 能力（三层判定，顺序固定）：
 *   1. IP 黑名单：对端 IP 命中 deny -> 403
 *   2. IP 白名单：配置了 allow 且对端 IP 未命中（含无法获取 IP）-> 403
 *   3. 凭据校验：配置了 token 或 basic 凭据时，须通过其一 -> 否则 401
 *      - Token：X-API-Key 或 Authorization: Bearer 任一注册 token 匹配
 *      - Basic：Authorization: Basic 解码后与 user:pass 匹配
 *      未配置任何凭据时 IP 名单即为全部门槛
 *
 * 接入方式（两条服务路径共用本层）：
 *   - REST 路由：nl_rest_set_access() 挂到路由器，路由命中（含 405 探测）
 *     后、handler 执行前判定；拒绝响应由本层统一构造
 *   - nl_server：nl_server_set_access() 全局挂载，进入 handler 前判定
 *
 * 语义边界：仅精确 IP 匹配（不支持网段/CIDR）；token 与 basic 同时配置时
 * 通过其一即可；peer IP 获取失败按"未知来源"处理（白名单场景拒绝）。
 *
 * 生命周期：access 对象由调用方创建/销毁，挂载不接管所有权；
 * 拒绝响应 *out 由 nl_access_deny_response 分配，调用方发送后 free。
 */
#ifndef NETLEAF_NL_ACCESS_H
#define NETLEAF_NL_ACCESS_H

#include "netleaf.h"   /* NL_API / nl_status_t */

/* IP 名单节点（注册时按 inet_pton 预解析为二进制，比较免重复解析） */
typedef struct nl_access_ip {
    unsigned char addr[16];            /* v4 存 4 字节，v6 存 16 字节 */
    int           is_v4;
    struct nl_access_ip* next;
} nl_access_ip_t;

/* 对端 IP 来源模式（FRP / 反向代理场景，默认不信任任何代理头） */
#define NL_ACCESS_PEER_DIRECT       0  /* TCP 对端（默认：代理头一律忽略） */
#define NL_ACCESS_PEER_X_REAL_IP    1  /* 优先 X-Real-IP（单跳代理覆盖写），
                                        * 无该头回退 TCP 对端 */
#define NL_ACCESS_PEER_X_FORWARDED_FOR 2 /* 取 X-Forwarded-For 最右值
                                          * （紧邻代理追加的来源），无则回退 */

typedef struct nl_access {
    nl_access_ip_t* allow;             /* 白名单（NULL=不启用） */
    int             allow_cnt;
    nl_access_ip_t* deny;              /* 黑名单 */
    int             deny_cnt;
    char**          tokens;            /* 注册的 API key / Bearer token */
    int             token_cnt;
    char*           cred;              /* "user:pass"（basic 凭据，NULL=未启用） */
    char            realm[64];         /* WWW-Authenticate realm，默认 restricted */
    int             proxy_mode;        /* NL_ACCESS_PEER_*，默认 DIRECT */
} nl_access_t;

/* ---- 配置 ---- */
NL_API nl_access_t* nl_access_create(void);
NL_API void         nl_access_destroy(nl_access_t* a);

/* IP 名单追加（ip 须为合法 v4/v6 字面量，非法返回 NL_ERROR） */
NL_API nl_status_t nl_access_allow_ip(nl_access_t* a, const char* ip);
NL_API nl_status_t nl_access_deny_ip(nl_access_t* a, const char* ip);

/* Token 追加（可注册多个，任一匹配即通过） */
NL_API nl_status_t nl_access_add_token(nl_access_t* a, const char* token);

/* HTTP Basic 凭据（user/pass 任一为 NULL 或空则清除该配置） */
NL_API nl_status_t nl_access_set_basic(nl_access_t* a, const char* user,
                                       const char* pass);

/* 401 响应的 WWW-Authenticate realm（默认 "restricted"） */
NL_API void nl_access_set_realm(nl_access_t* a, const char* realm);

/**
 * @brief 对端 IP 来源模式（FRP / nginx 等反代后取真实客户端 IP）
 *
 * 默认 NL_ACCESS_PEER_DIRECT：只认 TCP 对端，代理头一律忽略——
 * 客户端可伪造 XFF 绕过黑名单，故必须显式开启才信任。
 * FRP/单跳反代场景按代理实际写入的头选择 X_REAL_IP 或
 * X_FORWARDED_FOR；名单匹配外的凭据校验不受该选项影响。
 */
NL_API void nl_access_set_proxy_peer(nl_access_t* a, int mode);

/* ---- 判定 ----
 * 返回 0=放行；401/403=拒绝（extra_hdr 填附加响应头，如 WWW-Authenticate）。
 * raw 为完整请求字节（内部自行定位头区）；peer_ip 可为 NULL（未知来源）。 */
NL_API int nl_access_check(const nl_access_t* a, const char* peer_ip,
                           const char* raw, size_t raw_len,
                           char* extra_hdr, size_t extra_cap);

/* 构造 401/403 完整 HTTP 响应字节（*out 为 malloc，调用方 free） */
NL_API nl_status_t nl_access_deny_response(int status, const char* extra_hdr,
                                           char** out, size_t* out_len);

/* 对端 fd -> 纯 IP（无端口，v4-mapped 映射为 v4）；失败返回 -1 且 out 为空 */
NL_API int nl_access_peer_ip(intptr_t fd, char* out, size_t cap);

/* 是否需要对端 IP（仅配置了 IP 名单时为真）——调用方据此跳过
 * getpeername 系统调用，纯凭据校验场景零额外开销 */
NL_API int nl_access_needs_peer(const nl_access_t* a);

/* ---- 服务路径挂载 ---- */

/**
 * @brief 挂载访问控制到 nl_server（不接管所有权，调用方负责销毁）
 *
 * 挂载后进入 handler/REST 分发前统一判定；未挂载时调用点指针判空走原路径。
 */
NL_API void nl_server_set_access(nl_server_t* server, nl_access_t* acc);

#endif /* NETLEAF_NL_ACCESS_H */
