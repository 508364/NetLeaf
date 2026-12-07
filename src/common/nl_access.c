/*
 * nl_access.c - 访问控制实现（平台无关，三平台共用）
 *
 * 三层判定（顺序固定，见 nl_access.h）：IP 黑名单 -> IP 白名单 -> 凭据。
 * 性能约定：未配置时 nl_access_check 单次指针判空立即返回（接入路径零开销）；
 * IP 名单注册时 inet_pton 预解析，判定只做二进制 memcmp；
 * base64 解码仅发生在收到 Basic 头且配置了凭据时。
 */

#include "nl_access.h"
#include "nl_util.h"          /* nl_base64_decode */
#include "nl_px_local.h"      /* nl_px_sockaddr_ip（纯 IP 格式化） */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #define NLAS_SOCK(fd) ((SOCKET)(uintptr_t)(fd))
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #define NLAS_SOCK(fd) ((int)(fd))
#endif

/* ---------------- 配置 ---------------- */

nl_access_t* nl_access_create(void) {
    nl_access_t* a = (nl_access_t*)calloc(1, sizeof(*a));
    if (a) snprintf(a->realm, sizeof(a->realm), "restricted");
    return a;
}

void nl_access_destroy(nl_access_t* a) {
    if (!a) return;
    nl_access_ip_t* ip = a->allow;
    while (ip) { nl_access_ip_t* n = ip->next; free(ip); ip = n; }
    ip = a->deny;
    while (ip) { nl_access_ip_t* n = ip->next; free(ip); ip = n; }
    for (int i = 0; i < a->token_cnt; i++) free(a->tokens[i]);
    free(a->tokens);
    free(a->cred);
    free(a);
}

/* ip 字面量 -> 二进制节点（v4 存 4 字节 / v6 存 16 字节），尾插 */
static nl_status_t acc_ip_add(nl_access_ip_t** head, int* cnt, const char* ip) {
    if (!head || !cnt || !ip || !ip[0]) return NL_ERROR;
    nl_access_ip_t* node = (nl_access_ip_t*)calloc(1, sizeof(*node));
    if (!node) return NL_ERROR;
    struct in_addr v4;
    struct in6_addr v6;
    if (inet_pton(AF_INET, ip, &v4) == 1) {
        node->is_v4 = 1;
        memcpy(node->addr, &v4, 4);
    } else if (inet_pton(AF_INET6, ip, &v6) == 1) {
        node->is_v4 = 0;
        memcpy(node->addr, &v6, 16);
    } else {
        free(node);
        return NL_ERROR;            /* 非法 IP 字面量：拒绝注册 */
    }
    if (!*head) {
        *head = node;
    } else {
        nl_access_ip_t* it = *head;
        while (it->next) it = it->next;
        it->next = node;
    }
    (*cnt)++;
    return NL_OK;
}

nl_status_t nl_access_allow_ip(nl_access_t* a, const char* ip) {
    if (!a) return NL_ERROR;
    return acc_ip_add(&a->allow, &a->allow_cnt, ip);
}

nl_status_t nl_access_deny_ip(nl_access_t* a, const char* ip) {
    if (!a) return NL_ERROR;
    return acc_ip_add(&a->deny, &a->deny_cnt, ip);
}

nl_status_t nl_access_add_token(nl_access_t* a, const char* token) {
    if (!a || !token || !token[0]) return NL_ERROR;
    char** nt = (char**)realloc(a->tokens, sizeof(char*) * (size_t)(a->token_cnt + 1));
    if (!nt) return NL_ERROR;
    a->tokens = nt;
    size_t tl = strlen(token);
    a->tokens[a->token_cnt] = (char*)malloc(tl + 1);
    if (!a->tokens[a->token_cnt]) return NL_ERROR;
    memcpy(a->tokens[a->token_cnt], token, tl + 1);
    a->token_cnt++;
    return NL_OK;
}

nl_status_t nl_access_set_basic(nl_access_t* a, const char* user, const char* pass) {
    if (!a) return NL_ERROR;
    free(a->cred);
    a->cred = NULL;
    if (!user || !user[0] || !pass || !pass[0]) return NL_OK;   /* 清除配置 */
    size_t ul = strlen(user), pl = strlen(pass);
    a->cred = (char*)malloc(ul + pl + 2);
    if (!a->cred) return NL_ERROR;
    memcpy(a->cred, user, ul);
    a->cred[ul] = ':';
    memcpy(a->cred + ul + 1, pass, pl + 1);
    return NL_OK;
}

void nl_access_set_realm(nl_access_t* a, const char* realm) {
    if (a && realm && realm[0]) snprintf(a->realm, sizeof(a->realm), "%s", realm);
}

void nl_access_set_proxy_peer(nl_access_t* a, int mode) {
    if (!a) return;
    if (mode == NL_ACCESS_PEER_X_REAL_IP ||
        mode == NL_ACCESS_PEER_X_FORWARDED_FOR)
        a->proxy_mode = mode;
    else
        a->proxy_mode = NL_ACCESS_PEER_DIRECT;
}

/* ---------------- 判定 ---------------- */

/* 恒定时间字符串比较（token/凭据防时序侧信道）：长度参与掩码，
 * 循环按较短者跑完，diff 累计异或 */
static int acc_ct_eq(const char* a, size_t alen, const char* b, size_t blen) {
    size_t n = alen < blen ? alen : blen;
    unsigned char diff = (unsigned char)(alen != blen);
    for (size_t i = 0; i < n; i++)
        diff |= (unsigned char)((unsigned char)a[i] ^ (unsigned char)b[i]);
    return diff == 0;
}

/* 二进制 IP 名单匹配（peer_ip 现场 inet_pton 一次，列表是预解析节点） */
static int acc_ip_match(const nl_access_ip_t* list, const char* ip) {
    if (!list || !ip || !ip[0]) return 0;
    struct in_addr v4;
    struct in6_addr v6;
    int is_v4 = (inet_pton(AF_INET, ip, &v4) == 1);
    if (!is_v4 && inet_pton(AF_INET6, ip, &v6) != 1) return 0;   /* 未知格式不匹配 */
    for (const nl_access_ip_t* it = list; it; it = it->next) {
        if (it->is_v4 != is_v4) continue;
        size_t n = is_v4 ? 4 : 16;
        if (memcmp(it->addr, is_v4 ? (const void*)&v4 : (const void*)&v6, n) == 0)
            return 1;
    }
    return 0;
}

/* 完整请求 -> 头区（首行后到头终止符）；失败返回 0 */
static int acc_find_hdrs(const char* raw, size_t raw_len,
                         const char** hdrs, size_t* hdrs_len) {
    const char* nl = (const char*)memchr(raw, '\n', raw_len);
    if (!nl || nl == raw) return 0;
    const char* h = nl + 1;
    size_t avail = raw_len - (size_t)(h - raw);
    const char* hend;
    size_t sep;
    if (avail >= 2 && h[0] == '\r' && h[1] == '\n') { hend = h; sep = 2; }
    else if (avail >= 1 && h[0] == '\n')            { hend = h; sep = 1; }
    else {
        /* 逐字节找 \r\n\r\n（头区通常很小，无须 memmem 可移植性考量） */
        hend = NULL;
        for (size_t i = 0; i + 3 < avail; i++) {
            if (h[i] == '\r' && h[i + 1] == '\n' && h[i + 2] == '\r' && h[i + 3] == '\n') {
                hend = h + i; sep = 4; break;
            }
        }
        if (!hend) {
            for (size_t i = 0; i + 1 < avail; i++) {
                if (h[i] == '\n' && h[i + 1] == '\n') { hend = h + i; sep = 2; break; }
            }
        }
        if (!hend) return 0;
    }
    (void)sep;
    *hdrs = h;
    *hdrs_len = (size_t)(hend - h);
    return 1;
}

/* 头区按名定位值范围（大小写不敏感，值已裁首尾空白）——原地指针，
 * 不复制不截断（超长头的尾部内容仍可访问，XFF 最右项不被切掉） */
static int acc_hdr_span(const char* hdrs, size_t hdrs_len, const char* lname,
                        const char** vs, size_t* vlen) {
    size_t nlen = strlen(lname);
    const char* p = hdrs;
    const char* end = hdrs + hdrs_len;
    while (p < end) {
        const char* nl = (const char*)memchr(p, '\n', (size_t)(end - p));
        size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (llen > 0 && p[llen - 1] == '\r') llen--;
        if (llen > nlen && p[nlen] == ':') {
            /* 前缀大小写不敏感比较 */
            size_t i;
            for (i = 0; i < nlen; i++) {
                char c = p[i];
                if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                if (c != lname[i]) break;
            }
            if (i == nlen) {
                const char* v = p + nlen + 1;
                size_t vl = llen - nlen - 1;
                while (vl > 0 && (*v == ' ' || *v == '\t')) { v++; vl--; }
                while (vl > 0 && (v[vl - 1] == ' ' || v[vl - 1] == '\t')) vl--;
                *vs = v;
                *vlen = vl;
                return 1;
            }
        }
        p = nl ? nl + 1 : end;
    }
    return 0;
}

/* 头区按名取值（复制入 buf，超长截前缀）；凭据比对用——截断只会导致
 * 比对失败（拒绝），不构成绕过 */
static int acc_hdr_value(const char* hdrs, size_t hdrs_len,
                         const char* lname, char* buf, size_t cap) {
    const char* v;
    size_t vl;
    if (!acc_hdr_span(hdrs, hdrs_len, lname, &v, &vl)) return 0;
    if (vl >= cap) vl = cap - 1;
    memcpy(buf, v, vl);
    buf[vl] = '\0';
    return 1;
}

static int acc_configured(const nl_access_t* a) {
    return a && (a->allow || a->deny || a->token_cnt > 0 || a->cred);
}

int nl_access_needs_peer(const nl_access_t* a) {
    return a && (a->allow || a->deny);
}

int nl_access_check(const nl_access_t* a, const char* peer_ip,
                    const char* raw, size_t raw_len,
                    char* extra_hdr, size_t extra_cap) {
    if (extra_hdr && extra_cap > 0) extra_hdr[0] = '\0';
    if (!acc_configured(a)) return 0;                    /* 未配置：零开销放行 */

    /* IP 来源：默认只认 TCP 对端；FRP/反代场景显式开启代理头选项后，
     * 按头覆盖（仅用于名单匹配——凭据校验不依赖来源 IP）。
     * XFF 取最右项（紧邻代理追加的来源，客户端伪造的前缀在左侧）：
     * 原地定位不截断（超长头尾部真实来源不丢），候选项先校验为合法
     * IP 才覆盖——空项/非法文本保持 TCP 对端，防名单被垃圾头绕过。 */
    char ipbuf[64];
    ipbuf[0] = '\0';
    const char* ip = peer_ip;
    if (a->proxy_mode != NL_ACCESS_PEER_DIRECT &&
        (a->allow || a->deny) && raw) {
        const char* hdrs = NULL;
        size_t hlen = 0;
        if (acc_find_hdrs(raw, raw_len, &hdrs, &hlen)) {
            const char* hname = (a->proxy_mode == NL_ACCESS_PEER_X_REAL_IP)
                ? "x-real-ip" : "x-forwarded-for";
            const char* vs;
            size_t vl;
            if (acc_hdr_span(hdrs, hlen, hname, &vs, &vl) && vl > 0) {
                const char* s = vs;
                size_t n = vl;
                if (a->proxy_mode == NL_ACCESS_PEER_X_FORWARDED_FOR) {
                    /* 最右项：从尾部回退到上一个逗号（原地，尾部完整） */
                    size_t i = n;
                    while (i > 0 && vs[i - 1] != ',') i--;
                    s = vs + i;
                    n = vl - i;
                    while (n > 0 && (*s == ' ' || *s == '\t')) { s++; n--; }
                    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
                }
                /* 单项 IP 上限 45（IPv6 最长）——空项跳过、超长视为非法；
                 * inet_pton 通过才覆盖，非法文本不改变 TCP 对端来源 */
                if (n > 0 && n < sizeof(ipbuf)) {
                    memcpy(ipbuf, s, n);
                    ipbuf[n] = '\0';
                    struct in_addr v4;
                    struct in6_addr v6;
                    if (inet_pton(AF_INET, ipbuf, &v4) == 1 ||
                        inet_pton(AF_INET6, ipbuf, &v6) == 1) {
                        ip = ipbuf;
                    } else {
                        ipbuf[0] = '\0';
                    }
                }
            }
        }
    }

    /* 1. 黑名单命中即拒 */
    if (a->deny && ip && ip[0] && acc_ip_match(a->deny, ip)) return 403;

    /* 2. 白名单已配置：未命中（含未知来源）即拒 */
    if (a->allow && (!ip || !ip[0] || !acc_ip_match(a->allow, ip)))
        return 403;

    /* 3. 凭据：未配置任何凭据时 IP 名单即全部门槛 */
    if (a->token_cnt == 0 && !a->cred) return 0;

    const char* hdrs = NULL;
    size_t hlen = 0;
    if (!acc_find_hdrs(raw, raw_len, &hdrs, &hlen)) goto need_auth;

    /* Token：X-API-Key / Authorization: Bearer 任一注册值匹配即过 */
    if (a->token_cnt > 0) {
        char v[512];
        if (acc_hdr_value(hdrs, hlen, "x-api-key", v, sizeof(v))) {
            for (int i = 0; i < a->token_cnt; i++)
                if (acc_ct_eq(v, strlen(v), a->tokens[i], strlen(a->tokens[i])))
                    return 0;
        }
        if (acc_hdr_value(hdrs, hlen, "authorization", v, sizeof(v))) {
            const char* pref = "bearer ";
            size_t plen = 7;
            if (strlen(v) > plen) {
                size_t i;
                for (i = 0; i < plen; i++) {
                    char c = v[i];
                    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                    if (c != pref[i]) break;
                }
                if (i == plen) {
                    const char* tok = v + plen;
                    for (int k = 0; k < a->token_cnt; k++)
                        if (acc_ct_eq(tok, strlen(tok),
                                      a->tokens[k], strlen(a->tokens[k])))
                            return 0;
                }
            }
            /* Basic 凭据（同一 Authorization 头） */
            if (a->cred) {
                const char* bp = "basic ";
                size_t bl = 6;
                if (strlen(v) > bl) {
                    size_t j;
                    for (j = 0; j < bl; j++) {
                        char c = v[j];
                        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                        if (c != bp[j]) break;
                    }
                    if (j == bl) {
                        size_t dec_len = 0;
                        char* dec = nl_base64_decode(v + bl, &dec_len);
                        if (dec) {
                            int ok = acc_ct_eq(dec, dec_len,
                                               a->cred, strlen(a->cred));
                            free(dec);
                            if (ok) return 0;
                        }
                    }
                }
            }
        } else if (a->cred) {
            /* 无 Authorization 头但配置了 basic：直接判失败 */
        }
    } else {
        /* 仅配置了 basic（无 token）：单独解析 Authorization */
        char v[512];
        if (acc_hdr_value(hdrs, hlen, "authorization", v, sizeof(v))) {
            const char* bp = "basic ";
            size_t bl = 6;
            if (strlen(v) > bl) {
                size_t j;
                for (j = 0; j < bl; j++) {
                    char c = v[j];
                    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                    if (c != bp[j]) break;
                }
                if (j == bl) {
                    size_t dec_len = 0;
                    char* dec = nl_base64_decode(v + bl, &dec_len);
                    if (dec) {
                        int ok = acc_ct_eq(dec, dec_len,
                                           a->cred, strlen(a->cred));
                        free(dec);
                        if (ok) return 0;
                    }
                }
            }
        }
    }

need_auth:
    if (extra_hdr && extra_cap > 0)
        snprintf(extra_hdr, extra_cap,
                 "WWW-Authenticate: Basic realm=\"%s\"\r\n", a->realm);
    return 401;
}

/* ---------------- 拒绝响应与 peer IP ---------------- */

static const char* acc_status_text(int status) {
    return status == 401 ? "Unauthorized" : "Forbidden";
}

nl_status_t nl_access_deny_response(int status, const char* extra_hdr,
                                    char** out, size_t* out_len) {
    if (!out || !out_len) return NL_ERROR;
    *out = NULL;
    *out_len = 0;
    if (status != 401 && status != 403) return NL_ERROR;
    const char* body = (status == 401)
        ? "{\"error\":\"unauthorized\"}"
        : "{\"error\":\"forbidden\"}";
    size_t blen = strlen(body);
    char head[512];
    int hn = snprintf(head, sizeof(head),
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: application/json; charset=utf-8\r\n"
                      "Content-Length: %zu\r\n"
                      "%s"
                      "\r\n",
                      status, acc_status_text(status), blen,
                      extra_hdr ? extra_hdr : "");
    if (hn < 0) hn = 0;
    if ((size_t)hn >= sizeof(head)) hn = (int)sizeof(head) - 1;
    size_t total = (size_t)hn + blen;
    char* buf = (char*)malloc(total ? total : 1);
    if (!buf) return NL_ERROR;
    memcpy(buf, head, (size_t)hn);
    memcpy(buf + hn, body, blen);
    *out = buf;
    *out_len = total;
    return NL_OK;
}

int nl_access_peer_ip(intptr_t fd, char* out, size_t cap) {
    if (!out || cap == 0) return -1;
    out[0] = '\0';
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof(ss));
#if defined(_WIN32)
    int salen = (int)sizeof(ss);
#else
    socklen_t salen = (socklen_t)sizeof(ss);
#endif
    if (getpeername(NLAS_SOCK(fd), (struct sockaddr*)&ss, &salen) != 0)
        return -1;
    if (nl_px_sockaddr_ip((const struct sockaddr*)&ss, out, cap) == 0) {
        out[0] = '\0';              /* 返回 0 = 失败（约定见 nl_px_local） */
        return -1;
    }
    return 0;
}
