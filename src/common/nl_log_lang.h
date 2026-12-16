#ifndef NETLEAF_NL_LOG_LANG_H
#define NETLEAF_NL_LOG_LANG_H

/*
 * nl_log_lang.h - core 日志词条的多语言注册表
 *
 * 机制（第80轮）：
 *   - 日志调用点经 nl_log_localized() 输出：英文原文恒定输出（安全边界，
 *     lang 扩展只能追加译文行、不能篡改原文）；
 *   - 本表由 lang 扩展的 init 注册（lang 是软依赖，core 不链接 lang，
 *     避免循环依赖）；lang 未加载时日志只有英文；
 *   - 当前语言为 en_us 时译文与原文相同 -> 不追加；zh_cn 时每条日志后
 *     紧跟一行中文译文。
 *
 * 约定：en 字段必须与调用点的英文 printf 模板逐字一致（en_us 判重依赖它）；
 *       zh 字段与 en 占位同构（vsnprintf 复用同一组实参）。
 */

#include "netleaf_lang.h"

/* 日志词条独立 lib 空间（与各模块错误码空间隔离，code 从 1 起） */
#define NL_LIB_LOG 0x0009

/* ---- core 日志词条 code（调用点见各文件 nl_log_localized） ---- */
enum {
    /* src/common/nl_filesrv.c：访问日志三类警报 */
    NL_LOGMSG_BAD_REQUEST       = 1,   /* 垃圾请求 400 */
    NL_LOGMSG_HALF_OPEN         = 2,   /* 半开连接 */
    NL_LOGMSG_EMPTY             = 3,   /* 空连接 */

    /* src/linux/netleaf_linux.c：nl_server 监听/引擎事件循环 */
    NL_LOGMSG_EPOLL_SRV_TRANSIENT = 10,
    NL_LOGMSG_EPOLL_SRV_FAILED    = 11,
    NL_LOGMSG_LISTENER_FATAL      = 12,
    NL_LOGMSG_CONN_LIMIT          = 13,
    NL_LOGMSG_EPOLL_CTL_ADD       = 14,
    NL_LOGMSG_BAD_PEER_CLOSED     = 15,
    NL_LOGMSG_PEER_CLOSED_UNANSWERED = 16,
    NL_LOGMSG_EPOLL_ENG_TRANSIENT = 17,
    NL_LOGMSG_EPOLL_ENG_FAILED    = 18,
    NL_LOGMSG_ENGINE_FATAL        = 19,
    NL_LOGMSG_SCALE_UP            = 20,   /* linux + macos 共用 */
    NL_LOGMSG_SCALE_DOWN          = 21,   /* linux + macos 共用 */
    NL_LOGMSG_ENG_THREAD_FAIL_RC  = 22,
    NL_LOGMSG_MIGRATE_START       = 23,   /* 第104轮：连接迁移开始（linux + macos 共用）*/
    NL_LOGMSG_MIGRATE_DONE        = 24,   /* 第104轮：连接迁移完成（成功/跳过/耗时）*/
    NL_LOGMSG_MIGRATE_FAIL        = 25,   /* 第104轮：迁移失败——目标槽位不可用（带源/目标/fd）*/
    NL_LOGMSG_MIG_IMPORT_EPOLL    = 26,   /* 第108轮：迁移导入挂 epoll 失败（fd 关闭不泄漏）*/
    NL_LOGMSG_MIG_CAND_ALLOC      = 27,   /* 第108轮：迁移候选项分配失败（源侧）*/
    NL_LOGMSG_MIG_CHAN_SEND       = 28,   /* 第108轮：交接通道发送失败源回滚（阶段三接线）*/
    NL_LOGMSG_MIG_FD_BACKFAIL     = 29,   /* 第108轮：导入失败 fd 回传失败（阶段三接线）*/
    /* 37/38：30-36 已被 macOS 段占用，迁移进程模式词条续在 26 段尾部 */
    NL_LOGMSG_MIG_PROC_CRASH      = 37,   /* 第108轮：目标进程崩溃，监督侧恢复（阶段三接线）*/
    NL_LOGMSG_MIG_TIME_MISMATCH   = 38,   /* 第108轮：时间基准不一致拒绝迁移（阶段三接线）*/

    /* src/macos/netleaf_macos.c */
    NL_LOGMSG_KEVENT_SRV_TRANSIENT = 30,
    NL_LOGMSG_KEVENT_SRV_FAILED    = 31,
    NL_LOGMSG_LISTENER_FATAL_MAC   = 32,
    NL_LOGMSG_KEVENT_ADD           = 33,
    NL_LOGMSG_ENG_PARAM_ALLOC      = 34,
    NL_LOGMSG_ENG_THREAD_FAIL      = 35,
    NL_LOGMSG_SUPERVISOR_FAIL      = 36,

    /* src/windows/netleaf_windows.c */
    NL_LOGMSG_UDP_RECV_FAIL        = 40,
    NL_LOGMSG_GQCS_FAIL            = 41,
    NL_LOGMSG_UDP_REPOST_FAIL      = 42,
    NL_LOGMSG_WSA_SOCKET_FAIL      = 43,
    NL_LOGMSG_ACCEPTEX_POST_FAIL   = 44,
    NL_LOGMSG_IOCP_PORT_FAIL       = 45,
    NL_LOGMSG_IOCP_OVALLOC_FAIL    = 46,
    NL_LOGMSG_IOCP_SLOTS_FAIL      = 47,
    NL_LOGMSG_IOCP_THREAD_FAIL     = 48,

    /* src/http/netleaf_http_tls_common.inc.c */
    NL_LOGMSG_TLS_DISABLED         = 50,
    NL_LOGMSG_TLS_CREATE_FAIL      = 51,
    NL_LOGMSG_TLS_CFG_FAIL         = 52,
    NL_LOGMSG_TLS_HS_FAIL          = 53
};

/* 词条表与注册函数仅在 lang 扩展的编译单元生成（NL_LOG_LANG_IMPL 由
 * src/lang/netleaf_lang.c 在 include 前定义）；其余编译单元（core 等）
 * 只取上面的枚举——即使全局定义了 NL_LANG_ENABLE 也不生成 static 表。 */
#if defined(NL_LANG_ENABLE) && defined(NL_LOG_LANG_IMPL)

/* 本词条集支持的语言（linkagg 等先例：NL_LANG_CODES 用在初始化器） */
static const char* nl_log_lang_codes[] = NL_LANG_CODES("en_us", "zh_cn");

/* en_us / zh_cn 词条表：en 与调用点英文模板逐字一致 */
static const char* nl_logmsg_1[]  = NL_ERROR_MSGS("Bad request(400) %zuB: %.64s <- %s", "非法请求(400) %zuB: %.64s <- %s");
static const char* nl_logmsg_2[]  = NL_ERROR_MSGS("Half-open connection: incomplete request (%zuB) discarded <- %s", "半开连接：请求未收齐(%zuB)已丢弃 <- %s");
static const char* nl_logmsg_3[]  = NL_ERROR_MSGS("Empty connection: closed before any request <- %s", "空连接：未收到请求即关闭 <- %s");

static const char* nl_logmsg_10[] = NL_ERROR_MSGS("Linux: epoll_wait() transient failure (%d consecutive): %s — service keeps running", "Linux: epoll_wait() 持续瞬时失败(%d次): %s — 服务继续运行");
static const char* nl_logmsg_11[] = NL_ERROR_MSGS("Linux: epoll_wait() failed: %s (consecutive #%d)", "Linux: epoll_wait() failed: %s (连续第%d次)");
static const char* nl_logmsg_12[] = NL_ERROR_MSGS("Linux: listener thread %d consecutive fatal errors, stopping service", "Linux: 监听线程连续 %d 次致命错误，停止服务");
static const char* nl_logmsg_13[] = NL_ERROR_MSGS("Linux: connection limit %d reached, rejecting new connections (total %lu)", "Linux: 连接数达上限 %d，拒绝新连接（累计 %lu）");
static const char* nl_logmsg_14[] = NL_ERROR_MSGS("Linux: epoll_ctl(ADD) failed, rejecting connection: %s", "Linux: epoll_ctl(ADD) 失败，拒绝连接: %s");
static const char* nl_logmsg_15[] = NL_ERROR_MSGS("Bad request(%zuB, peer closed before 400): %.64s <- %s", "非法请求(%zuB, 对端先关未回400): %.64s <- %s");
static const char* nl_logmsg_16[] = NL_ERROR_MSGS("%s %s (peer closed before response) <- %s", "%s %s (对端先关，未响应) <- %s");
static const char* nl_logmsg_17[] = NL_ERROR_MSGS("Linux: engine epoll_wait() transient failure (%d consecutive): %s — engine keeps running", "Linux: 引擎 epoll_wait() 持续瞬时失败(%d次): %s — 引擎继续运行");
static const char* nl_logmsg_18[] = NL_ERROR_MSGS("Linux: engine epoll_wait() failed: %s (consecutive #%d)", "Linux: 引擎 epoll_wait() failed: %s (连续第%d次)");
static const char* nl_logmsg_19[] = NL_ERROR_MSGS("Linux: engine event loop %d consecutive fatal errors, stopping engine", "Linux: 引擎事件循环连续 %d 次致命错误，停止引擎");
static const char* nl_logmsg_20[] = NL_ERROR_MSGS("Web: engine scale-up -> %d instances (slot %d)", "Web: 引擎扩容 -> %d 实例（槽位 %d）");
static const char* nl_logmsg_21[] = NL_ERROR_MSGS("Web: engine scale-down requested -> %d instances (slot %d draining)", "Web: 引擎缩容请求 -> %d 实例（槽位 %d 排空中）");
static const char* nl_logmsg_22[] = NL_ERROR_MSGS("Web: engine thread creation failed(%d), %d instances started", "Web: 引擎线程创建失败(%d)，已启动 %d 个实例");
static const char* nl_logmsg_23[] = NL_ERROR_MSGS("Web: migration started (slot %d -> slot %d, pending %d)", "Web: 迁移开始（槽位 %d -> 槽位 %d，待处理 %d）");
static const char* nl_logmsg_24[] = NL_ERROR_MSGS("Web: migration done (moved %d, skipped %d, failed %d, %lldms)", "Web: 迁移完成（成功 %d，跳过 %d，失败 %d，%lldms）");
static const char* nl_logmsg_25[] = NL_ERROR_MSGS("Web: migration failed: target slot unavailable (engine %d -> %d, fd %d closed)", "Web: 迁移失败：目标槽位不可用（引擎 %d -> %d，fd %d 已关闭）");
static const char* nl_logmsg_26[] = NL_ERROR_MSGS("Web: migration failed: import epoll add failed (engine %d -> %d, fd %d: %s, closed)", "Web: 迁移失败：导入挂 epoll 失败（引擎 %d -> %d，fd %d: %s，已关闭）");
static const char* nl_logmsg_27[] = NL_ERROR_MSGS("Web: migration failed: candidate item allocation failed (engine %d, reason ENOMEM)", "Web: 迁移失败：候选项分配失败（引擎 %d，原因 ENOMEM）");
static const char* nl_logmsg_28[] = NL_ERROR_MSGS("Web: migration aborted: channel send failed, source rollback (engine %d, fd %d, reason %d)", "Web: 迁移中止：交接通道发送失败，源侧回滚（引擎 %d，fd %d，原因 %d）");
static const char* nl_logmsg_29[] = NL_ERROR_MSGS("Web: migration failed: fd return failed after import error (engine %d, fd %d, reason %d)", "Web: 迁移失败：导入失败后 fd 回传失败（引擎 %d，fd %d，原因 %d）");
static const char* nl_logmsg_37[] = NL_ERROR_MSGS("Web: engine process crashed (pid %d, engine %d), restarting", "Web: 引擎进程崩溃（pid %d，引擎 %d），重启恢复中");
static const char* nl_logmsg_38[] = NL_ERROR_MSGS("Web: migration rejected: time base mismatch (engine %d -> %d, src %lld.%03lld != dst %lld.%03lld)", "Web: 迁移拒绝：时间基准不一致（引擎 %d -> %d，源 %lld.%03lld != 目标 %lld.%03lld）");

static const char* nl_logmsg_30[] = NL_ERROR_MSGS("macOS: kevent() transient failure (%d consecutive): %s — service keeps running", "macOS: kevent() 持续瞬时失败(%d次): %s — 服务继续运行");
static const char* nl_logmsg_31[] = NL_ERROR_MSGS("macOS: kevent() failed: %s (consecutive #%d)", "macOS: kevent() failed: %s (连续第%d次)");
static const char* nl_logmsg_32[] = NL_ERROR_MSGS("macOS: listener thread %d consecutive fatal errors, stopping service", "macOS: 监听线程连续 %d 次致命错误，停止服务");
static const char* nl_logmsg_33[] = NL_ERROR_MSGS("macOS: kevent(EV_ADD) failed, rejecting connection: %s", "macOS: kevent(EV_ADD) 失败，拒绝连接: %s");
static const char* nl_logmsg_34[] = NL_ERROR_MSGS("Web: engine parameter allocation failed, %d instances started", "Web: 引擎参数分配失败，已启动 %d 个实例");
static const char* nl_logmsg_35[] = NL_ERROR_MSGS("Web: engine thread creation failed, %d instances started", "Web: 引擎线程创建失败，已启动 %d 个实例");
static const char* nl_logmsg_36[] = NL_ERROR_MSGS("Web: scaling supervisor thread creation failed, instances fixed at %d", "Web: 伸缩监督线程创建失败，实例数固定为 %d");

static const char* nl_logmsg_40[] = NL_ERROR_MSGS("Windows UDP IOCP: WSARecvFrom on slot %d failed gle=%d", "Windows UDP IOCP: slot %d 首次 WSARecvFrom 失败 gle=%d");
static const char* nl_logmsg_41[] = NL_ERROR_MSGS("Windows UDP IOCP: GetQueuedCompletionStatus failed gle=%lu", "Windows UDP IOCP: GetQueuedCompletionStatus 失败 gle=%lu");
static const char* nl_logmsg_42[] = NL_ERROR_MSGS("Windows UDP IOCP: re-post WSARecvFrom on slot failed gle=%d", "Windows UDP IOCP: slot 重 post WSARecvFrom 失败 gle=%d");
static const char* nl_logmsg_43[] = NL_ERROR_MSGS("Windows: WSASocket (accept) failed: %d, waiting for self-heal timeout", "Windows: WSASocket (accept) failed: %d，等待超时自愈");
static const char* nl_logmsg_44[] = NL_ERROR_MSGS("Windows: AcceptEx initial post failed: %d, waiting for self-heal timeout", "Windows: AcceptEx initial post failed: %d，等待超时自愈");
static const char* nl_logmsg_45[] = NL_ERROR_MSGS("IOCP: CreateIoCompletionPort failed gle=%lu", "IOCP: CreateIoCompletionPort 失败 gle=%lu");
static const char* nl_logmsg_46[] = NL_ERROR_MSGS("IOCP: OVERLAPPED ctx calloc failed", "IOCP: OVERLAPPED ctx calloc 失败");
static const char* nl_logmsg_47[] = NL_ERROR_MSGS("IOCP: AcceptEx multi-slot context calloc failed", "IOCP: AcceptEx 多槽上下文 calloc 失败");
static const char* nl_logmsg_48[] = NL_ERROR_MSGS("IOCP: creating consumer thread %d failed gle=%lu", "IOCP: 创建消费线程 %d 失败 gle=%lu");

static const char* nl_logmsg_50[] = NL_ERROR_MSGS("[nlh] nlh_server_enable_tls disabled (returns UNAVAILABLE); use nlh_tls_server_* for server-side TLS", "[nlh] nlh_server_enable_tls 已停用（返回 UNAVAILABLE），服务端 TLS 请改用 nlh_tls_server_*");
static const char* nl_logmsg_51[] = NL_ERROR_MSGS("[nlh-tls] TLS_create failed", "[nlh-tls] TLS_create 失败");
static const char* nl_logmsg_52[] = NL_ERROR_MSGS("[nlh-tls] configure failed rc=%d", "[nlh-tls] configure 失败 rc=%d");
static const char* nl_logmsg_53[] = NL_ERROR_MSGS("[nlh-tls] handshake failed rc=%d", "[nlh-tls] handshake 失败 rc=%d");

/* lang 扩展 init 调用（static inline：core 侧仅 include 取枚举，未调用不告警） */
static inline int nl_log_register_lang(void) {
    nl_lang_register_lib_name(NL_LIB_LOG, "log");   /* 返回 void */
    if (nl_lang_register_lib(NL_LIB_LOG, nl_log_lang_codes, 2) != 0) return -1;
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_BAD_REQUEST,       nl_logmsg_1);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_HALF_OPEN,         nl_logmsg_2);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_EMPTY,             nl_logmsg_3);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_EPOLL_SRV_TRANSIENT, nl_logmsg_10);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_EPOLL_SRV_FAILED,    nl_logmsg_11);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_LISTENER_FATAL,      nl_logmsg_12);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_CONN_LIMIT,          nl_logmsg_13);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_EPOLL_CTL_ADD,       nl_logmsg_14);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_BAD_PEER_CLOSED,     nl_logmsg_15);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_PEER_CLOSED_UNANSWERED, nl_logmsg_16);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_EPOLL_ENG_TRANSIENT, nl_logmsg_17);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_EPOLL_ENG_FAILED,    nl_logmsg_18);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_ENGINE_FATAL,        nl_logmsg_19);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_SCALE_UP,            nl_logmsg_20);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_SCALE_DOWN,          nl_logmsg_21);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_ENG_THREAD_FAIL_RC,  nl_logmsg_22);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_MIGRATE_START,       nl_logmsg_23);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_MIGRATE_DONE,        nl_logmsg_24);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_MIGRATE_FAIL,        nl_logmsg_25);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_MIG_IMPORT_EPOLL,    nl_logmsg_26);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_MIG_CAND_ALLOC,      nl_logmsg_27);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_MIG_CHAN_SEND,       nl_logmsg_28);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_MIG_FD_BACKFAIL,     nl_logmsg_29);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_MIG_PROC_CRASH,      nl_logmsg_37);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_MIG_TIME_MISMATCH,   nl_logmsg_38);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_KEVENT_SRV_TRANSIENT, nl_logmsg_30);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_KEVENT_SRV_FAILED,    nl_logmsg_31);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_LISTENER_FATAL_MAC,   nl_logmsg_32);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_KEVENT_ADD,           nl_logmsg_33);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_ENG_PARAM_ALLOC,      nl_logmsg_34);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_ENG_THREAD_FAIL,      nl_logmsg_35);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_SUPERVISOR_FAIL,      nl_logmsg_36);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_UDP_RECV_FAIL,        nl_logmsg_40);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_GQCS_FAIL,            nl_logmsg_41);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_UDP_REPOST_FAIL,      nl_logmsg_42);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_WSA_SOCKET_FAIL,      nl_logmsg_43);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_ACCEPTEX_POST_FAIL,   nl_logmsg_44);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_IOCP_PORT_FAIL,       nl_logmsg_45);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_IOCP_OVALLOC_FAIL,    nl_logmsg_46);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_IOCP_SLOTS_FAIL,      nl_logmsg_47);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_IOCP_THREAD_FAIL,     nl_logmsg_48);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_TLS_DISABLED,         nl_logmsg_50);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_TLS_CREATE_FAIL,      nl_logmsg_51);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_TLS_CFG_FAIL,         nl_logmsg_52);
    (void)nl_lang_add_error(NL_LIB_LOG, NL_LOGMSG_TLS_HS_FAIL,          nl_logmsg_53);
    return 0;
}

#define NL_LOG_REGISTER_LANG() nl_log_register_lang()

#endif /* NL_LANG_ENABLE */

#endif /* NETLEAF_NL_LOG_LANG_H */
