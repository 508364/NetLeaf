/*
 * nl_filesrv.h - 文件服务辅助（平台无关，一份实现）
 *
 * 第192轮去重：三平台 netleaf_*.c 中各有一份几乎相同的
 * get_file_extension / get_mime_type / read_file / send_http_response /
 * send_http_error / send_418_response / is_april_fools_day，
 * 现收敛为本模块。三平台通过 #define 别名映射旧名，调用点零改动。
 *
 * fd 统一为 intptr_t（Windows 内部转 SOCKET，POSIX 转 int）；
 * 统一返回 0（历史实现的返回值无任何调用方使用）。
 */
#ifndef NL_FILESRV_H
#define NL_FILESRV_H

#include <stddef.h>
#include <stdint.h>
#include "netleaf.h"           /* nl_host_response_cb / nl_host_response_t */

#ifdef __cplusplus
extern "C" {
#endif

/* 从文件名中提取扩展名（不含 '.'，写入 ext 且 NUL 结尾） */
void nl_filesrv_ext(const char* filename, char* ext, size_t cap);

/* 扩展名 → MIME 类型（未知时回退 application/octet-stream） */
const char* nl_filesrv_mime(const char* ext);

/*
 * 读取整个文件到内存（size+1 字节，末字节置 0，便于当 C 字符串用）。
 * 成功返回堆指针（调用方 free），失败返回 NULL。
 */
char* nl_filesrv_read(const char* path, size_t* out_size);

/* 发送 200 + Content-Type + 正文（Connection: close）。恒返回 0。 */
int nl_filesrv_send_response(intptr_t fd, const char* content_type,
                             const char* content, size_t len);

/*
 * 同上，但 Connection 头按 keepalive 条件生成（keep-alive / close）。
 * legacy worker 池 keep-alive 复用连接时用：声明 keep-alive 的响应
 * 不得带 close 头，否则客户端下一次请求前即关闭。
 */
int nl_filesrv_send_response_ka(intptr_t fd, const char* content_type,
                                const char* content, size_t len,
                                int keepalive);

/*
 * 构造 200 响应头（Content-Type / Content-Length / Connection）写入 buf，
 * 返回头字节数；参数非法或放不下返回 -1。
 * 第100轮：legacy 各本地路由（CONTENT/FILE）在触发宿主响应回调前需要
 * 拿到响应头（回调按白名单过滤 headers），发送复用同一头不重复构造。
 */
int nl_filesrv_build_head(char* buf, size_t cap, const char* content_type,
                          size_t len, int keepalive);

/*
 * 头+body 一次系统调用发出（writev / WSASend，见 nlfs_write_full）。
 * body 可 NULL（等价 body_len=0，只发头）。恒无返回值。
 */
void nl_filesrv_send_head_body(intptr_t fd, const char* head, size_t head_len,
                               const char* body, size_t body_len);

/* ---------------- 第101轮去重：宿主响应回调链共享实现 ----------------
 * 原 pr_filter_hdr_block / pr_notify_host_response / pr_local_type_name /
 * legacy_send_with_cb 四函数在三平台文件逐字节重复（md5 一致），现整体
 * 下沉此处；平台侧仅留取 nl_web_server 字段的薄壳（回调上下文经
 * nl_filesrv_notify_ctx_t 传入，因 struct 定义是平台私有的）。 */

typedef struct {
    nl_host_response_cb cb;      /* 未注册为 NULL（推送直接返回） */
    void* user;
    char* const* filter;         /* 白名单头名（小写存储），filter_n=0 不过滤 */
    int filter_n;
} nl_filesrv_notify_ctx_t;

/* 本地路由类型名（CONTENT/FILE/REDIRECT → 其名，未知 → "LOCAL"） */
const char* nl_filesrv_local_type_name(int local_type);

/* 过滤（白名单头逐行比对，无白名单且不超限零拷贝直用）+ 格式化 +
 * 回调推送。headers=原始头块；data 可 NULL（流式，data_len 传总长度）；
 * 指针仅回调期间有效；cb 为 NULL 或 headers 为空时直接返回。 */
void nl_filesrv_notify_push(const nl_filesrv_notify_ctx_t* n,
                            const char* endpoint, const char* headers, size_t headers_len,
                            const char* data, size_t data_len,
                            const char* origin, const char* route);

/* legacy 本地路由统一响应：构造 200 头 → 回调推送 → 头+body 单次
 * writev 发出（零额外系统调用）。头放不下回退 send_response_ka。 */
void nl_filesrv_local_respond(intptr_t fd, const nl_filesrv_notify_ctx_t* n,
                              const char* path, const char* content_type,
                              const char* body, size_t body_len,
                              int keepalive, int local_type);

/* 发送错误页（HTML，Content-Length 与三平台旧实现保持一致）。恒返回 0。 */
int nl_filesrv_send_error(intptr_t fd, int status_code, const char* message);
/* 生成与 nl_filesrv_send_error 相同的错误响应头+HTML body 到 out；
 * 返回总字节数，0=失败/容量不足。 */
int nl_filesrv_format_error(int status_code, const char* message,
                            char* out, size_t cap);

/*
 * 对端地址格式化为 "ip:port" 写入 buf（日志上下文用）。
 * 对端不可用时写 "?"。返回 buf（绝不为 NULL）。
 */
struct sockaddr;
const char* nl_filesrv_sockaddr_str(const struct sockaddr* sa,
                                    char* buf, size_t cap);
const char* nl_filesrv_peer_str(intptr_t fd, char* buf, size_t cap);

/* 418 彩蛋页。恒返回 0。 */
int nl_filesrv_send_teapot(intptr_t fd);

/* ---------------- FILE 路由内容缓存（mtime 判定 + 引用计数） ----------------
 * 原实现每请求 fopen+lseek+整文件读入 malloc 缓冲再发送（最大 10MB 瞬时
 * 分配 + 7 步磁盘操作），且发送期间随时可能 free。改为：内容常驻一份
 * （与 CONTENT 路由同理），每请求仅 1 次 stat 判定 mtime/size——文件被
 * 修改（mtime 变化）即重新读取，热 reload 语义完整保留。
 * 并发模型：槽位（route->fcache）指针由调用方互斥锁保护；对象内部 rc
 * 为原子引用计数——读者锁内 hit（rc++）后锁外发送，发送期间对象不会
 * 被替换者释放；替换（install）将旧对象标 retired，rc 归零才真正 free。 */
typedef struct nl_file_cache {
    char*    buf;        /* 文件内容（末尾含 NUL，非拥有方按 len 用） */
    size_t   len;
    uint64_t mtime_key;  /* 读取前 stat 的 mtime（ns 精度）复合键 */
    long long size;
    int      rc;         /* 原子：正在发送的读者数 */
    int      retired;    /* 原子：已被新缓存替换，rc 归零即释放 */
} nl_file_cache_t;

/* stat 文件取判定键（mtime 纳秒 + size）与大小；失败返回 0。 */
int nl_file_cache_stat(const char* path, uint64_t* key_out, long long* size_out);

/* 缓存键与当前 stat 一致则借出引用（rc++）返回 1；否则 0。
 * 调用方须持有槽位互斥锁。 */
int nl_file_cache_hit(nl_file_cache_t* c, uint64_t key);

/* 安装新缓存（buf 所有权转移给对象）：旧缓存标 retired（rc 归零即释放），
 * 新对象 rc=1 归调用方，随后发送完须 release。调用方须持有槽位互斥锁。 */
nl_file_cache_t* nl_file_cache_install(nl_file_cache_t** slot,
                                       char* buf, size_t len,
                                       uint64_t key, long long size);

/* 归还引用：rc--；归零且已被替换（retired）则释放对象。 */
void nl_file_cache_release(nl_file_cache_t* c);

/* 路由销毁路径：标替换（retired），无读者立即释放，有读者由最后一位
 * release 释放。slot 置 NULL 由调用方负责。 */
void nl_file_cache_retire(nl_file_cache_t* c);

/* 4 月 1 日（本地时区）返回 1，否则 0 */
int nl_filesrv_is_teapot_day(void);

/* ---- 三平台同构访问日志/连接警报的统一出口（调用点一行，文案单点维护） ---- */

/* 正常请求 INFO：方法 路径 -> 状态码, 响应字节 <- 对端
 * （状态码取响应首行 "HTTP/1.1 NNN"，非 HTTP 响应记 0；method 为 NL_METHOD_* 枚举） */
void nl_filesrv_log_request(intptr_t fd, int method, const char* path,
                            const char* resp, size_t resp_len);

/* 同上，但使用连接建立时缓存的对端地址（accept4/accept 已带出），
 * 避免每请求一次 getpeername；peer 为 NULL/空时回退实时查询。 */
void nl_filesrv_log_request_peer(intptr_t fd, const char* peer,
                                 int method, const char* path,
                                 const char* resp, size_t resp_len);

/* 垃圾请求 WARN：400 + 首行预览（64B，控制字符转 '.'）+ 对端 */
void nl_filesrv_log_bad_request(intptr_t fd, const char* buf, size_t len);

/* 半开连接 WARN：请求未收齐字节数 + 对端 */
void nl_filesrv_log_half_open(intptr_t fd, size_t bytes);

/* 空连接 WARN：连上即断（未收到任何请求） */
void nl_filesrv_log_empty(intptr_t fd);

/* 引擎路由分发 DEBUG：方法 路径 <- 对端 (route N)（method 为请求行原文字符串）。
 * 访问日志两档语义（第97轮）：INFO 档输出紧凑结果行（见 acc_flush），
 * DEBUG 档输出本函数的原始分发日志（带对端与路由类型），两档互斥；
 * nl_log_set_level(DEBUG) 切到 DEBUG 档，WARN 及以上两档都不输出。 */
void nl_filesrv_log_dispatch(intptr_t fd, const char* method, const char* path,
                             int route_type);

/* ---- INFO 档访问日志（第97轮）----
 * 输出格式："/端点 方法 状态码"（如 "/small GET 200"）。
 * 存储按引擎槽位走（事件循环交错处理多个在途请求，线程局部会被后到请求
 * 覆盖），平台侧助手 pr_acc_begin/pr_acc_status/pr_acc_flush 管理：
 *   请求行解析成功 → pr_acc_begin 登记 "路径 方法"；
 *   状态码产生     → pr_acc_status 写入槽位；
 *   响应完成/关闭  → pr_acc_flush 输出并清除（每请求至多一条）。
 * 例外：错误响应状态码经线程局部桥接 —— nl_filesrv_send_error 只有 fd、
 * 拿不到槽位，但其调用点全部同栈直至关槽，flush 时用 acc_take_status
 * 取走（无论是否用到都取走清零，保证不残留到下一请求）。
 * 非 INFO 级 pr_acc_begin 不登记，与 DEBUG 档分发日志天然互斥。 */
void nl_filesrv_acc_emit(const char* line, int status);   /* INFO 级输出一行（level 再判） */
int  nl_filesrv_acc_take_status(void);                    /* 取走并清零错误状态桥（无则0） */

/**
 * @brief 响应后优雅关闭：shutdown 写半关 → 非阻塞排空接收缓冲 → close。
 *
 * 第109轮（修复超长请求头 400 被 RST 冲掉）：响应发出后直接 close，若接收
 * 队列仍有未读字节（客户端在途的请求头剩余部分），内核发 RST 可能冲掉对端
 * 尚未读取的响应 —— 实测请求头 >8KB 时 400 响应被 ConnectionReset 冲掉。
 * 先 SHUT_WR 让响应+FIN 送达，排空本地队列，poll 短窗等在途字节到达后
 * 再补一轮排空，最后 close 走正常 FIN 序列。排空限量 256KB 防恶意灌流；
 * 限内排不干则容忍可能的 RST（尽力语义）。调用前须摘除事件注册，fd 由
 * 本函数关闭。
 */
void nl_filesrv_close_graceful(intptr_t fd);

#ifdef __cplusplus
}
#endif

#endif /* NL_FILESRV_H */
