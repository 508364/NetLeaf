/*
 * nl_filesrv.c - 文件服务辅助实现（平台无关）
 *
 * 内容与三平台旧 static 实现逐字节等价（teapot HTML 采用 Linux 多行版，
 * macOS 单行版为纯外观差异，已统一）；仅 fd 类型改为 intptr_t。
 */

#ifndef _GNU_SOURCE   /* c99 严格模式下暴露 localtime_r */
#define _GNU_SOURCE
#endif

#include "nl_filesrv.h"
#include "netleaf.h"          /* nl_log / nl_log_level_t / nl_log_localized */
#include "nl_proxy_core.h"    /* nl_px_method_name（访问日志方法名） */
#include "nl_px_local.h"      /* NL_PX_LOCAL_*（本地路由类型枚举） */
#include "nl_log_lang.h"      /* NL_LOGMSG_*（本地化日志词条 code） */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>            /* tolower（白名单头名比对） */

#if defined(_WIN32)
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <windows.h>      /* GetFileAttributesExA（FILE 缓存 mtime 键） */
    #define NLFS_SOCK(fd) ((SOCKET)(uintptr_t)(fd))
#else
    #include <sys/socket.h>
    #include <sys/uio.h>      /* writev */
    #include <sys/stat.h>     /* stat（FILE 缓存 mtime 键） */
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <errno.h>
    #include <fcntl.h>        /* nl_filesrv_close_graceful：非阻塞排空 */
    #include <poll.h>         /* nl_filesrv_close_graceful：在途字节短等 */
    #include <unistd.h>       /* close */
    #define NLFS_SOCK(fd) ((int)(fd))
#endif

/* 头+body 多段一次性发出（POSIX writev / Windows WSASend）：替代旧的两次
 * send——每请求少 1 次系统调用；同时修复旧实现不处理 partial write 的
 * 截断缺陷（头或 body 只发出一半即返回，客户端按 CL 截读挂死）。
 * 循环续写直至发完；对端断开等发送错误按旧契约静默返回 0（调用方不
 * 使用返回值）。 */
static int nlfs_write_full(intptr_t fd, const char* a, size_t alen,
                           const char* b, size_t blen) {
#if defined(_WIN32)
    WSABUF bufs[2];
    u_long n = 0;
    if (alen) { bufs[n].buf = (CHAR*)a;    bufs[n].len = (ULONG)alen; n++; }
    if (blen) { bufs[n].buf = (CHAR*)b;    bufs[n].len = (ULONG)blen; n++; }
    if (n == 0) return 0;
    u_long idx = 0, off = 0;
    while (idx < n) {
        /* 第99轮修复：不能把 &cur（单个局部 WSABUF）当数组首传 n-idx 段——
         * 其后栈内存并不是 bufs[idx+1]，会发出野指针段（实测：两份响应头
         * 发出、content 丢失）。构造从 idx 起的临时段数组（首段带 off 偏移）。 */
        WSABUF tmp[2];
        u_long m = 0;
        for (u_long i = idx; i < n && m < 2; i++) {
            u_long o = (i == idx) ? off : 0;
            tmp[m].buf = bufs[i].buf + o;
            tmp[m].len = bufs[i].len - o;
            m++;
        }
        DWORD sent = 0, flags = 0;
        int r = WSASend(NLFS_SOCK(fd), tmp, m, &sent, flags, NULL, NULL);
        if (r == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEINTR) continue;
            return 0;
        }
        if (sent == 0) return 0;               /* 对端关闭：不再重试 */
        /* 跨段推进：sent 可能一次跨越多个 iov，须逐段扣减（否则后续段
         * 已发字节被丢弃 → 整段重发，客户端收到重复响应） */
        u_long rem = sent;
        while (idx < n && rem > 0) {
            u_long cur_len = bufs[idx].len - off;
            if (rem < cur_len) { off += rem; rem = 0; }
            else { rem -= cur_len; idx++; off = 0; }
        }
    }
#else
    struct iovec iov[2];
    int n = 0;
    if (alen) { iov[n].iov_base = (void*)a; iov[n].iov_len = alen; n++; }
    if (blen) { iov[n].iov_base = (void*)b; iov[n].iov_len = blen; n++; }
    if (n == 0) return 0;
    int idx = 0;
    size_t off = 0;
    while (idx < n) {
        /* 第99轮修复：不能把 &cur（单个局部 iovec）当数组首传 n-idx 段——
         * 其后栈内存并不是 iov[idx+1]，会发出野指针段（实测：两份响应头
         * 发出、content 丢失）。构造从 idx 起的临时段数组（首段带 off 偏移）。 */
        struct iovec tmp[2];
        int m = 0;
        for (int i = idx; i < n && m < 2; i++) {
            size_t o = (i == idx) ? off : 0;
            tmp[m].iov_base = (char*)iov[i].iov_base + o;
            tmp[m].iov_len = iov[i].iov_len - o;
            m++;
        }
        ssize_t w = writev(NLFS_SOCK(fd), tmp, m);
        if (w < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (w == 0) return 0;
        /* 跨段推进：w 可能一次跨越多个 iov，须逐段扣减（否则后续段
         * 已发字节被丢弃 → 整段重发，客户端收到重复响应） */
        size_t rem = (size_t)w;
        while (idx < n && rem > 0) {
            size_t cur_len = iov[idx].iov_len - off;
            if (rem < cur_len) { off += rem; rem = 0; }
            else { rem -= cur_len; idx++; off = 0; }
        }
    }
#endif
    return 0;
}

/* 对端地址格式化 "ip:port"（日志上下文用）。
 * 失败/地址族不支持写 "?"，绝不返回 NULL。
 * 第81轮：按 ss_family 分派——旧实现固定用 sockaddr_in 接收，AF_INET6
 * socket 的 sockaddr_in6 被误解析（salen=28 通过 16 字节校验，
 * flowinfo=0 恰好打印成 0.0.0.0，端口字段布局相同所以端口看似正确）。
 * v4-mapped（::ffff:a.b.c.d，双栈监听常见形态）显示为纯 v4。 */
const char* nl_filesrv_sockaddr_str(const struct sockaddr* sa,
                                    char* buf, size_t cap) {
    if (!buf || cap == 0) return "?";
    buf[0] = '\0';
    if (!sa) {
        snprintf(buf, cap, "?");
        return buf;
    }
    char ip[INET6_ADDRSTRLEN] = {0};
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in* in = (const struct sockaddr_in*)sa;
        if (!inet_ntop(AF_INET, &in->sin_addr, ip, (socklen_t)sizeof(ip))) {
            snprintf(buf, cap, "?");
            return buf;
        }
        snprintf(buf, cap, "%s:%u", ip, (unsigned)ntohs(in->sin_port));
    } else if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)sa;
        if (IN6_IS_ADDR_V4MAPPED(&in6->sin6_addr)) {
            struct in_addr v4;
            memcpy(&v4, &in6->sin6_addr.s6_addr[12], sizeof(v4));
            if (!inet_ntop(AF_INET, &v4, ip, (socklen_t)sizeof(ip))) {
                snprintf(buf, cap, "?");
                return buf;
            }
            snprintf(buf, cap, "%s:%u", ip, (unsigned)ntohs(in6->sin6_port));
        } else {
            if (!inet_ntop(AF_INET6, &in6->sin6_addr, ip, (socklen_t)sizeof(ip))) {
                snprintf(buf, cap, "?");
                return buf;
            }
            snprintf(buf, cap, "[%s]:%u", ip, (unsigned)ntohs(in6->sin6_port));
        }
    } else {
        snprintf(buf, cap, "?");
    }
    return buf;
}

const char* nl_filesrv_peer_str(intptr_t fd, char* buf, size_t cap) {
    if (!buf || cap == 0) return "?";
    buf[0] = '\0';
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof(ss));
#if defined(_WIN32)
    int salen = (int)sizeof(ss);
#else
    socklen_t salen = (socklen_t)sizeof(ss);
#endif
    if (getpeername(NLFS_SOCK(fd), (struct sockaddr*)&ss, &salen) != 0) {
        snprintf(buf, cap, "?");
        return buf;
    }
    return nl_filesrv_sockaddr_str((const struct sockaddr*)&ss, buf, cap);
}

void nl_filesrv_ext(const char* filename, char* ext, size_t cap) {
    if (!filename || !ext || cap == 0) return;
    ext[0] = '\0';
    const char* dot = strrchr(filename, '.');
    if (dot && *(dot + 1) != '\0') {
        snprintf(ext, cap, "%s", dot + 1);
    }
}

const char* nl_filesrv_mime(const char* ext) {
    if (!ext) return "application/octet-stream";

    /* 统一小写比较 */
    char lower[32];
    size_t i = 0;
    for (; ext[i] && i < sizeof(lower) - 1; i++) {
        char c = ext[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        lower[i] = c;
    }
    lower[i] = '\0';

    static const struct { const char* ext; const char* mime; } table[] = {
        {"html", "text/html"},
        {"htm",  "text/html"},
        {"css",  "text/css"},
        {"js",   "application/javascript"},
        {"json", "application/json"},
        {"xml",  "application/xml"},
        {"txt",  "text/plain"},
        {"png",  "image/png"},
        {"jpg",  "image/jpeg"},
        {"jpeg", "image/jpeg"},
        {"gif",  "image/gif"},
        {"bmp",  "image/bmp"},
        {"ico",  "image/x-icon"},
        {"svg",  "image/svg+xml"},
        {"webp", "image/webp"},
        {"mp3",  "audio/mpeg"},
        {"mp4",  "video/mp4"},
        {"pdf",  "application/pdf"},
        {"zip",  "application/zip"},
        {"gz",   "application/gzip"},
        {"wasm", "application/wasm"},
        {NULL, NULL}
    };

    for (int k = 0; table[k].ext; k++) {
        if (strcmp(lower, table[k].ext) == 0) return table[k].mime;
    }
    return "application/octet-stream";
}

char* nl_filesrv_read(const char* path, size_t* out_size) {
    if (out_size) *out_size = 0;
    if (!path) return NULL;

    FILE* file = fopen(path, "rb");
    if (!file) return NULL;

    /* 获取文件大小 */
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);

    if (size < 0) {
        fclose(file);
        return NULL;
    }

    /* 分配内存（size + 1 用于 NUL 终止符） */
    char* buffer = (char*)malloc((size_t)size + 1);
    if (!buffer) {
        fclose(file);
        return NULL;
    }

    /* 读取文件内容 */
    size_t bytes_read = fread(buffer, 1, (size_t)size, file);
    fclose(file);

    if (bytes_read == 0 && size > 0) {
        free(buffer);
        return NULL;
    }

    buffer[bytes_read] = '\0';
    if (out_size) *out_size = bytes_read;
    return buffer;
}

/* ---------------- FILE 路由内容缓存（见 nl_filesrv.h 契约） ---------------- */

int nl_file_cache_stat(const char* path, uint64_t* key_out, long long* size_out) {
    if (!path || !key_out || !size_out) return 0;
#if defined(_WIN32)
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) return 0;
    /* FILETIME 100ns 粒度：同秒改写不漏检 */
    uint64_t ft = ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) |
                  (uint64_t)fad.ftLastWriteTime.dwLowDateTime;
    uint64_t sz = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
    *key_out = ft ^ (sz * 0x9e3779b97f4a7c15ull);   /* 键复合 mtime+size */
    *size_out = (long long)sz;
    return 1;
#else
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
#if defined(__APPLE__)
    uint64_t ns = (uint64_t)st.st_mtimespec.tv_sec * 1000000000ull +
                  (uint64_t)st.st_mtimespec.tv_nsec;
#else
    uint64_t ns = (uint64_t)st.st_mtim.tv_sec * 1000000000ull +
                  (uint64_t)st.st_mtim.tv_nsec;
#endif
    *key_out = ns ^ ((uint64_t)st.st_size * 0x9e3779b97f4a7c15ull);  /* 键复合 mtime+size */
    *size_out = (long long)st.st_size;
    return 1;
#endif
}

/* 第110轮（外部审计低危）：引用计数引入"死亡标记"协议 —— rc == -1
 * 表示已进入释放流程。释放方必须先把 rc 从 0 CAS 成 -1 才能 free
 *（成功者负责释放）；占位方（hit）把 rc 从 >=0 CAS 成 +1，占位成功
 * 即对象必然存活。两动作都以 rc==0 为前置条件，原子互斥：
 * 原"先查 retired 再 rc++"两步之间，retire 线程可能判定 rc==0 并
 * free，本线程随后对已释放对象递增引用（理论 UAF）。 */
static int nl__file_cache_die(nl_file_cache_t* c) {
    int expect = 0;
    return __atomic_compare_exchange_n(&c->rc, &expect, -1, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

int nl_file_cache_hit(nl_file_cache_t* c, uint64_t key) {
    if (!c || !c->buf) return 0;
    int rc = __atomic_load_n(&c->rc, __ATOMIC_ACQUIRE);
    for (;;) {
        if (rc < 0) return 0;   /* 已死亡，绝不触碰后续字段 */
        if (__atomic_compare_exchange_n(&c->rc, &rc, rc + 1, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            break;              /* 占位成功（rc>=1）：对象必然存活 */
        /* CAS 失败：rc 已被并发方刷新，循环重试 */
    }
    if (__atomic_load_n(&c->retired, __ATOMIC_ACQUIRE) || c->mtime_key != key) {
        nl_file_cache_release(c);   /* 归还占位；若因此归零且已退役则释放 */
        return 0;
    }
    return 1;
}

nl_file_cache_t* nl_file_cache_install(nl_file_cache_t** slot,
                                       char* buf, size_t len,
                                       uint64_t key, long long size) {
    nl_file_cache_t* c = (nl_file_cache_t*)malloc(sizeof(*c));
    if (!c) return NULL;    /* 失败时 buf 所有权未转移，退回调用方释放 */
    c->buf = buf;
    c->len = len;
    c->mtime_key = key;
    c->size = size;
    c->rc = 1;              /* 归安装调用方（随后发送，release 归还） */
    c->retired = 0;
    if (*slot) nl_file_cache_retire(*slot);
    *slot = c;
    return c;
}

void nl_file_cache_release(nl_file_cache_t* c) {
    if (!c) return;
    int old = __atomic_sub_fetch(&c->rc, 1, __ATOMIC_ACQ_REL);
    if (old == 0 &&
        __atomic_load_n(&c->retired, __ATOMIC_ACQUIRE) &&
        nl__file_cache_die(c)) {
        free(c->buf);
        free(c);
    }
    /* old==0 但 die 失败：占位方恰好并发 +1，由其回退时的 release 收尾 */
}

void nl_file_cache_retire(nl_file_cache_t* c) {
    if (!c) return;
    __atomic_store_n(&c->retired, 1, __ATOMIC_RELEASE);
    if (nl__file_cache_die(c)) {   /* rc==0 才能取得死亡标记；>0 则等最后 release */
        free(c->buf);
        free(c);
    }
}

int nl_filesrv_send_response(intptr_t fd, const char* content_type,
                             const char* content, size_t len) {
    return nl_filesrv_send_response_ka(fd, content_type, content, len, 0);
}

int nl_filesrv_build_head(char* buf, size_t cap, const char* content_type,
                          size_t len, int keepalive) {
    if (!buf || cap == 0 || !content_type) return -1;
    int n = snprintf(buf, cap,
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: %s\r\n"
                     "\r\n",
                     content_type, len,
                     keepalive ? "keep-alive" : "close");
    if (n < 0 || (size_t)n >= cap) return -1;
    return n;
}

void nl_filesrv_send_head_body(intptr_t fd, const char* head, size_t head_len,
                               const char* body, size_t body_len) {
    if (!head || head_len == 0) return;
    if (!body) body_len = 0;   /* NULL body 等价空 body：只发头，不越界读 "" */
    nlfs_write_full(fd, head, head_len, body ? body : "", body_len);
}

/* ---------------- 第101轮：宿主响应回调链（原三平台逐字节重复，下沉） ---------------- */

const char* nl_filesrv_local_type_name(int t) {
    switch (t) {
    case NL_PX_LOCAL_CONTENT: return "CONTENT";
    case NL_PX_LOCAL_FILE:    return "FILE";
    case NL_PX_LOCAL_REDIRECT:return "REDIRECT";
    default:                  return "LOCAL";
    }
}

/* 按白名单过滤响应头块 → out（无白名单且不超限则零拷贝直用原始块）。
 * 逐行取 ':' 前头名小写比对，命中拷整行（含 \r\n）。返回所用块与长度。 */
static const char* nlfs_filter_hdr_block(const nl_filesrv_notify_ctx_t* n,
                                         const char* headers, size_t headers_len,
                                         char* out, size_t cap, size_t* out_len) {
    if (headers_len == 0) { *out_len = 0; return headers; }
    if (n->filter_n <= 0) {
        *out_len = headers_len < cap ? headers_len : cap - 1;   /* 超上限截断（防回调持栈溢出） */
        return headers;
    }
    size_t o = 0;
    const char* p = headers, *end = headers + headers_len;
    while (p < end && o + 1 < cap) {
        const char* nl = (const char*)memchr(p, '\n', (size_t)(end - p));
        const char* line_end = nl ? nl + 1 : end;
        const char* colon = (const char*)memchr(p, ':', (size_t)(line_end - p));
        if (colon && colon > p) {
            char name[128];
            size_t nlen = (size_t)(colon - p);
            if (nlen >= sizeof(name)) nlen = sizeof(name) - 1;
            for (size_t i = 0; i < nlen; i++)
                name[i] = (char)tolower((unsigned char)p[i]);
            name[nlen] = 0;
            for (int i = 0; i < n->filter_n; i++) {
                if (n->filter && strcmp(name, n->filter[i]) == 0) {
                    size_t ll = (size_t)(line_end - p);
                    if (o + ll >= cap) ll = cap - o - 1;
                    memcpy(out + o, p, ll);
                    o += ll;
                    break;
                }
            }
        }
        p = line_end;
    }
    *out_len = o;
    return out;
}

void nl_filesrv_notify_push(const nl_filesrv_notify_ctx_t* n,
                            const char* endpoint, const char* headers, size_t headers_len,
                            const char* data, size_t data_len,
                            const char* origin, const char* route) {
    if (!n || !n->cb || !headers || headers_len == 0) return;
    char hbuf[8192];
    size_t hlen = 0;
    const char* h = nlfs_filter_hdr_block(n, headers, headers_len, hbuf, sizeof(hbuf), &hlen);
    nl_host_response_t resp;
    resp.endpoint     = endpoint ? endpoint : "";
    resp.headers      = h;
    resp.headers_len  = hlen;
    resp.data         = data;
    resp.data_len     = data_len;
    resp.origin       = origin ? origin : "local";
    resp.route        = route ? route : "";
    n->cb(&resp, n->user);
}

void nl_filesrv_local_respond(intptr_t fd, const nl_filesrv_notify_ctx_t* n,
                              const char* path, const char* content_type,
                              const char* body, size_t body_len,
                              int keepalive, int local_type) {
    char head[1024];
    int hn = nl_filesrv_build_head(head, sizeof(head), content_type, body_len, keepalive);
    if (hn <= 0) {
        /* 头放不下/类型非法：回退原路径（内部 4096 缓冲 + 同款头格式） */
        if (body) nl_filesrv_send_response_ka(fd, content_type, body, body_len, keepalive);
        return;
    }
    char rinfo[640];
    snprintf(rinfo, sizeof(rinfo), "%s %s", path ? path : "?",
             nl_filesrv_local_type_name(local_type));
    nl_filesrv_notify_push(n, path, head, (size_t)hn, body, body_len, "local", rinfo);
    nl_filesrv_send_head_body(fd, head, (size_t)hn, body, body_len);
}

int nl_filesrv_send_response_ka(intptr_t fd, const char* content_type,
                                const char* content, size_t len,
                                int keepalive) {
    if (!content_type || !content) return 0;

    char header[4096];
    int header_len = nl_filesrv_build_head(header, sizeof(header),
                                           content_type, len, keepalive);
    if (header_len < 0) return 0;

    return nlfs_write_full(fd, header, (size_t)header_len,
                           len > 0 ? content : "", len);
}

/* ---- INFO 档访问日志：错误状态线程局部桥（第97轮）----
 * 存储主体在引擎槽位（平台侧 pr_acc_* 助手），此处只保留 send_error 的
 * 桥：nl_filesrv_send_error 只有 fd 拿不到槽位，但其引擎调用点全部
 * "send_error → close → pr_free_slot" 同栈直至关槽，flush 经
 * acc_take_status 取走即清零 —— 非零窗口不跨请求，无串扰。
 * legacy/worker/nl_server 线程写入后从不取走，线程局部互不影响。 */
#if defined(_WIN32)
static __declspec(thread) int g_acc_status;
#else
static __thread int g_acc_status;
#endif

/* 请求行解析后由平台侧助手按槽位保存 "路径 方法"（见 nl_filesrv.h）。 */

/* 状态码输出（INFO 级一行；line 由槽位提供）。
 * 第108轮（P0-2）：改走 nl_log_acc 异步批量通道——每请求同步 write 是
 * 压测热路径里唯一的系统调用，Windows 上 stderr 同步写实测 QPS 6.6k/5.3万。
 * 行格式与原 nl_log(INFO,"%s %d") 完全一致。 */
void nl_filesrv_acc_emit(const char* line, int status) {
    if (line && nl_log_get_level() == NL_LOG_INFO)
        nl_log_acc(line, status);
}

/* 取走并清零错误状态桥（flush 每次必调，保证不残留到下一请求）。 */
int nl_filesrv_acc_take_status(void) {
    int s = g_acc_status;
    g_acc_status = 0;
    return s;
}

/* 响应后优雅关闭（契约见 nl_filesrv.h，第109轮修复超长头 400 被 RST 冲掉）：
 * SHUT_WR（响应+FIN 送达）→ 非阻塞排空 → 仅当确有残留时短 poll 等在途 →
 * 补排空 → close。无残留的错误响应零等待（poll 不进入）；超长头场景队列
 * 有剩余字节 → 10ms 窗覆盖在途（该路径为异常路径，罕见延迟可接受）。 */
void nl_filesrv_close_graceful(intptr_t fd) {
    char sink[1024];
    size_t drained = 0;

#if defined(_WIN32)
    SOCKET s = NLFS_SOCK(fd);
    shutdown(s, SD_SEND);
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    for (int round = 0; round < 2; round++) {
        while (drained < 256 * 1024) {
            int r = recv(s, sink, (int)sizeof(sink), 0);
            if (r > 0) { drained += (size_t)r; continue; }
            break;   /* SOCKET_ERROR：WOULDBLOCK=队列空 / 对端已关 */
        }
        if (round == 0) {
            /* 有残留（客户端仍在发）→ 等在途字节到达再补一轮；
             * 队列本空 → 有 pending 数据也补一轮，否则直接收尾 */
            WSAPOLLFD p; p.fd = s; p.events = POLLIN; p.revents = 0;
            if (drained == 0 && WSAPoll(&p, 1, 0) <= 0) break;
            if (WSAPoll(&p, 1, 10) <= 0) break;
        }
    }
    closesocket(s);
#else
    int fd_i = (int)fd;
    shutdown(fd_i, SHUT_WR);
    int flags = fcntl(fd_i, F_GETFL, 0);
    if (flags >= 0) fcntl(fd_i, F_SETFL, flags | O_NONBLOCK);
    for (int round = 0; round < 2; round++) {
        while (drained < 256 * 1024) {
            ssize_t r = recv(fd_i, sink, sizeof(sink), 0);
            if (r > 0) { drained += (size_t)r; continue; }
            break;   /* EAGAIN=队列已空；0=对端已关 */
        }
        if (round == 0) {
            struct pollfd p; p.fd = fd_i; p.events = POLLIN; p.revents = 0;
            if (drained == 0 && poll(&p, 1, 0) <= 0) break;   /* 无残留无 pending：零等待收尾 */
            if (poll(&p, 1, 10) <= 0) break;                  /* 等在途，补一轮排空 */
        }
    }
    if (flags >= 0) fcntl(fd_i, F_SETFL, flags);
    close(fd_i);
#endif
}

int nl_filesrv_format_error(int status_code, const char* message,
                            char* out, size_t cap) {
    if (!out) return 0;
    char body[1024];
    int body_len = snprintf(body, sizeof(body),
                            "<html><body><h1>%d %s</h1></body></html>",
                            status_code, message);
    if (body_len < 0) body_len = 0;
    if ((size_t)body_len >= sizeof(body)) body_len = (int)sizeof(body) - 1;

    char header[4096];
    /* Content-Length 必须是实际 body 字节数。原为 strlen(message)+32（估的），
     * 与 snprintf 实际产出的 "<html><body><h1>%d %s</h1></body></html>" 长度不符，
     * 客户端按 CL 截读会把错误页尾部切掉。 */
    int header_len = snprintf(header, sizeof(header),
                              "HTTP/1.1 %d %s\r\n"
                              "Content-Type: text/html\r\n"
                              "Content-Length: %d\r\n"
                              "Connection: close\r\n"
                              "\r\n",
                              status_code, message, body_len);
    if (header_len < 0 || (size_t)header_len >= sizeof(header)) return 0;
    size_t total = (size_t)header_len + (size_t)body_len;
    if (total > cap) return 0;
    memcpy(out, header, (size_t)header_len);
    memcpy(out + header_len, body, (size_t)body_len);
    return (int)total;
}

int nl_filesrv_send_error(intptr_t fd, int status_code, const char* message) {
    g_acc_status = status_code;   /* 错误状态桥（引擎同栈关槽，flush 取走） */
    /* 异常请求统一警报（一处覆盖三平台 × nl_server/引擎全部错误响应路径）：
     * 状态码 + 原因 + 对端地址，正常响应不打（访问日志另行 INFO）。 */
    char peer[64];
    nl_log(NL_LOG_WARN, "HTTP %d %s <- %s",
           status_code, message ? message : "?", nl_filesrv_peer_str(fd, peer, sizeof(peer)));

    char response[5120];
    int n = nl_filesrv_format_error(status_code, message, response, sizeof(response));
    if (n <= 0) return 0;
    return nlfs_write_full(fd, response, (size_t)n, NULL, 0);
}

int nl_filesrv_send_teapot(intptr_t fd) {
    const char* teapot_html =
        "<html>\n"
        "<head>\n"
        "<title>418 I'm a teapot</title>\n"
        "<style>\n"
        "body { font-family: Arial, sans-serif; text-align: center; padding: 50px; background: linear-gradient(135deg, #667eea 0%, #764ba2 100%); }\n"
        ".teapot { font-size: 100px; margin-bottom: 20px; }\n"
        ".container { background: white; border-radius: 16px; padding: 40px; box-shadow: 0 10px 40px rgba(0,0,0,0.2); }\n"
        "h1 { color: #8B4513; }\n"
        "p { color: #666; }\n"
        "</style>\n"
        "</head>\n"
        "<body>\n"
        "<div class=\"container\">\n"
        "<div class=\"teapot\">🫖</div>\n"
        "<h1>418 I'm a teapot</h1>\n"
        "<p>This server is a teapot, not a coffee machine!</p>\n"
        "<p>Happy April Fools' Day! ☕</p>\n"
        "</div>\n"
        "</body>\n"
        "</html>";

    char response[8192];
    int len = snprintf(response, sizeof(response),
        "HTTP/1.1 418 I'm a teapot\r\n"
        "Content-Type: text/html\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "X-Teapot: Yes, this is a teapot!\r\n"
        "\r\n"
        "%s",
        strlen(teapot_html),
        teapot_html);
    if (len < 0) return 0;
    if ((size_t)len > sizeof(response)) len = (int)sizeof(response);
    send(NLFS_SOCK(fd), response, (size_t)len, 0);
    return 0;
}

int nl_filesrv_is_teapot_day(void) {
    time_t now = time(NULL);
    struct tm tmv;
#if defined(_WIN32)
    if (localtime_s(&tmv, &now) != 0) return 0;
#else
    if (!localtime_r(&now, &tmv)) return 0;
#endif
    return tmv.tm_mon == 3 && tmv.tm_mday == 1; /* 4 月 1 日 */
}

/* ---- 三平台同构访问日志/连接警报的统一出口（文案单点维护） ---- */

void nl_filesrv_log_request(intptr_t fd, int method, const char* path,
                            const char* resp, size_t resp_len) {
    nl_filesrv_log_request_peer(fd, NULL, method, path, resp, resp_len);
}

void nl_filesrv_log_request_peer(intptr_t fd, const char* peer,
                                 int method, const char* path,
                                 const char* resp, size_t resp_len) {
    /* WARN 及以上完全静默（与旧 nl_log INFO 过滤一致）：先判级别再取
     * 对端/格式化，避免关日志时仍付 getpeername 或 snprintf 开销。 */
    if (nl_log_get_level() > NL_LOG_INFO) return;
    int status = 0;
    if (resp && resp_len >= 12 && memcmp(resp, "HTTP/", 5) == 0)
        status = atoi(resp + 9);
    char peerbuf[64];
    const char* p = (peer && peer[0]) ? peer
                                      : nl_filesrv_peer_str(fd, peerbuf, sizeof(peerbuf));
    char line[2048];
    int n = snprintf(line, sizeof(line), "%s %s -> %d, %zuB <- %s",
                     nl_px_method_name(method), path ? path : "?", status,
                     resp_len, p);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
    line[n] = '\0';
    nl_log_acc_line(line);
}

void nl_filesrv_log_bad_request(intptr_t fd, const char* buf, size_t len) {
    char peer[64];
    char preview[65];
    size_t pv = len < 64 ? len : 64;
    for (size_t i = 0; i < pv; i++) {
        unsigned char c = (unsigned char)buf[i];
        preview[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
    }
    preview[pv] = '\0';
    nl_log_localized(NL_LOG_WARN, NL_LOGMSG_BAD_REQUEST,
                     "Bad request(400) %zuB: %.64s <- %s",
                     len, preview, nl_filesrv_peer_str(fd, peer, sizeof(peer)));
}

void nl_filesrv_log_half_open(intptr_t fd, size_t bytes) {
    char peer[64];
    nl_log_localized(NL_LOG_WARN, NL_LOGMSG_HALF_OPEN,
                     "Half-open connection: incomplete request (%zuB) discarded <- %s",
                     bytes, nl_filesrv_peer_str(fd, peer, sizeof(peer)));
}

void nl_filesrv_log_empty(intptr_t fd) {
    char peer[64];
    nl_log_localized(NL_LOG_WARN, NL_LOGMSG_EMPTY,
                     "Empty connection: closed before any request <- %s",
                     nl_filesrv_peer_str(fd, peer, sizeof(peer)));
}

void nl_filesrv_log_dispatch(intptr_t fd, const char* method, const char* path,
                             int route_type) {
    /* 两档访问日志的 DEBUG 档（第97轮）：INFO 档由 acc_flush 输出紧凑结果行
     * （"/端点 方法 状态码"），本函数只在 DEBUG 级输出原始分发日志（带对端
     * 与路由类型），两档互斥。先判级别再取对端：peer_str 内含 getpeername
     * 系统调用，若作为 nl_log 参数先求值，即使被级别过滤也会每请求白付
     * 一次 syscall（第96轮压测实证约占引擎单请求 CPU 的三成）。
     * nl_log_set_level(NL_LOG_DEBUG) 切到本档。 */
    if (nl_log_get_level() > NL_LOG_DEBUG) return;
    char peer[64];
    nl_log(NL_LOG_DEBUG, "%s %s <- %s (route %d)",
           method ? method : "?", path ? path : "?",
           nl_filesrv_peer_str(fd, peer, sizeof(peer)), route_type);
}
