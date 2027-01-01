/*
 * nl_logsys.c - 统一日志系统实现（平台无关，一份实现）
 *
 * 收敛三平台（linux/windows/macos）此前各自重复的 ~120 行日志实现：
 * 级别过滤、格式化输出、回调分发、debug 模式状态全部下沉到本文件。
 *
 * 相比旧实现的增强（第193轮）：
 *   - 时间戳精确到毫秒（旧：秒级）
 *   - 输出携带线程 ID（多线程服务端可区分日志来源）
 *   - 级别字段定宽对齐（[INFO ]），列对齐便于肉眼扫读
 *   - 新增文件 sink：可选落盘 + 按大小轮转（nl_log_set_file）
 *   - 新增 nl_log_get_level 查询接口
 *   - 文件写入/轮转由互斥锁保护，多线程并发写不交错、不丢轮转
 *
 * 输出格式（第194轮定稿，级别在前）：
 *   [INFO ] [T12345] [2026-11-20 17:30:45.123] 消息
 *
 * ANSI 颜色（第194轮新增，仅 stderr）：
 *   按级别着色级别字段，便于快速分辨：DEBUG 青 / INFO 绿 / WARN 黄 / ERROR 红；
 *   仅当 stderr 是控制台时启用（Windows 需成功开启 VT 处理），重定向到
 *   文件/管道或设置 NO_COLOR 环境变量时自动禁用；文件 sink 永不着色。
 *
 * 语义保持不变：
 *   - 级别过滤：level < 当前级别则丢弃
 *   - 设置了 callback 时只走 callback（不写 stderr）；文件 sink 独立于
 *     callback，无论是否设置 callback，只要开了文件就落盘
 *   - nl_debug_enable(1) 将级别降到 DEBUG 并记录 debug_mode 标志
 */

#ifndef _GNU_SOURCE   /* c99 严格模式下暴露 syscall/localtime_r */
#define _GNU_SOURCE
#endif

#include "netleaf.h"
#include "netleaf_module.h"   /* nl_extension_access：set_source_ext 的 id 联动校验 */
#include "nl_log_lang.h"   /* NL_LIB_LOG：本地化日志词条空间（core 仅取枚举） */
#include "nl_mpmc_ring.h"  /* 访问日志无锁双环（数据环 + 空闲槽池） */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>

#if defined(_WIN32)
    /* netleaf.h 已先包含 winsock2.h，此处补 windows.h 是安全顺序 */
    #include <windows.h>
    #include <io.h>
    #include <sys/stat.h>
#else
    #include <pthread.h>
    #include <sys/time.h>
    #include <unistd.h>
    #if defined(__APPLE__)
        #include <pthread.h>
    #else
        #include <sys/syscall.h>
    #endif
#endif

/* ============================================================
 * 全局状态
 * ============================================================ */
/* 写者串行更新非活动槽，发布前读者仍可使用上一版配置。两次切换可能
 * 复用旧槽，因此字段本身也必须原子访问，不能只校验序号。 */
static nl_log_level_t g_level = NL_LOG_INFO;
typedef struct {
    nl_log_callback fn;
    void* userdata;
} nl_cb_slot;
static nl_cb_slot g_cb_slots[2];
static uint64_t g_cb_seq = 0;   /* 最低位选择已发布的槽 */
static int g_debug_mode = 0;
#if defined(_WIN32)
static SRWLOCK g_cb_lock = SRWLOCK_INIT;
static void nl__cb_lock(void)   { AcquireSRWLockExclusive(&g_cb_lock); }
static void nl__cb_unlock(void) { ReleaseSRWLockExclusive(&g_cb_lock); }
#else
static pthread_mutex_t g_cb_lock = PTHREAD_MUTEX_INITIALIZER;
static void nl__cb_lock(void)   { (void)pthread_mutex_lock(&g_cb_lock); }
static void nl__cb_unlock(void) { (void)pthread_mutex_unlock(&g_cb_lock); }
#endif

/* 文件 sink 状态（第131轮：裸 fd 直写，写出路径不取锁）
 *   g_fd       当前日志文件描述符，-1 表示未开启/已关闭/轮转中（原子读写）
 *   g_inflight 已宣布进入当前 fd 写出段的写者数（原子），轮转/关闭旧 fd 前等它归零
 *   g_rotating 轮转或开关文件进行中（原子）；写者见 g_fd<0 且此标志置位时短暂重试
 *   g_written  当前文件已写字节数（含换行，原子累加）
 *   g_max_bytes 轮转阈值（原子读写，热路径无锁读取） */
static int    g_fd = -1;
static int    g_inflight = 0;
static int    g_rotating = 0;
static int    g_wait_detach = 0; /* 原子：detach 等待在途写者归零 */
static char   g_path[512];
static size_t g_max_bytes = 0;   /* 0 = 不轮转 */
static int    g_keep = 0;        /* 保留的历史文件个数 path.1 .. path.N */
static size_t g_written = 0;     /* 当前文件已写字节数（含换行） */

/* 文件 sink 互斥锁（第131轮起仅保护轮转与开关文件等冷路径，写出热路径不取锁） */
#if defined(_WIN32)
static INIT_ONCE      g_lock_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_lock;
static CONDITION_VARIABLE g_lock_cv;
#else
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_lock_cv = PTHREAD_COND_INITIALIZER;
#endif

#if defined(_WIN32)
static BOOL CALLBACK nl__lock_init(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_lock);
    InitializeConditionVariable(&g_lock_cv);
    return TRUE;
}
static void nl__lock(void) {
    InitOnceExecuteOnce(&g_lock_once, nl__lock_init, NULL, NULL);
    EnterCriticalSection(&g_lock);
}
static void nl__unlock(void) { LeaveCriticalSection(&g_lock); }
static void nl__wait_locked(void) { SleepConditionVariableCS(&g_lock_cv, &g_lock, INFINITE); }
static void nl__wake_locked(void) { WakeAllConditionVariable(&g_lock_cv); }
#else
static void nl__lock(void)   { pthread_mutex_lock(&g_lock); }
static void nl__unlock(void) { pthread_mutex_unlock(&g_lock); }
static void nl__wait_locked(void) { (void)pthread_cond_wait(&g_lock_cv, &g_lock); }
static void nl__wake_locked(void) { (void)pthread_cond_broadcast(&g_lock_cv); }
#endif

/* ============================================================
 * 平台差异：线程 ID / 毫秒时间戳
 * ============================================================ */
static unsigned long nl__tid(void) {
    /* 第97轮：线程 ID 线程局部缓存 —— 原实现每行一次 syscall(SYS_gettid)，
     * 访问日志每请求一行的热路径下是纯浪费（活线程 tid 恒非 0，0=未缓存）。 */
    static __thread unsigned long cached = 0;
    if (cached) return cached;
#if defined(_WIN32)
    cached = (unsigned long)GetCurrentThreadId();
#elif defined(__APPLE__)
    uint64_t tid = 0;
    pthread_threadid_np(NULL, &tid);
    cached = (unsigned long)tid;
#else
    cached = (unsigned long)syscall(SYS_gettid);
#endif
    return cached;
}

/* ---- 时间戳（第97轮）：启动时间 + 单调计时器（ms 级）----
 * 原实现每行 gettimeofday + localtime_r：localtime_r 每次做时区换算
 * （glibc 内部有锁），日志热路径（每请求一条 INFO 访问日志）下开销显著。
 * 现改为启动时记录一次墙钟基准 + 单调钟基准，每行只读单调钟
 * （clock_gettime vDSO，纳秒级）做加法得出当前墙钟毫秒：
 *     当前时间 = 启动时间 + (单调钟当前 - 启动时单调钟)
 * 年月日与"当日零点/次日零点"缓存为整数算术，跨天才调一次
 * localtime_r/mktime。代价：NTP 调整墙钟时日志不跟随（单调钟推进），
 * 重启后重新对齐；DST 切换日（本地日长 ≠24h）重复/缺失时段的时间戳
 * 可能偏差 1 小时，同样重启自愈 —— 本项目目标环境无 DST。
 * Windows 分支保持 GetLocalTime：它是无时区库查询的轻量系统调用，
 * 逐行成本与本方案同量级，不值得为此引入跨日算术的出错面。 */
#if !defined(_WIN32)
static pthread_once_t g_ts_once = PTHREAD_ONCE_INIT;
static int64_t g_start_wall_ms = 0;   /* 启动时墙钟（epoch ms） */
static int64_t g_start_mono_ms = 0;   /* 启动时单调钟（ms） */
static time_t  g_day_start = 0;       /* 缓存本地日的零点 epoch 秒 */
static time_t  g_day_end = 0;         /* 次日零点（缓存有效期上界） */
static struct tm g_day_tm;            /* 缓存本地日的年月日 */

static int64_t nl__mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 重建当日缓存：localtime_r 取年月日，mktime 算零点（含次日，
 * mktime 会归一跨月与 DST 偏移）。调用前提：g_ts_once 已完成。 */
static void nl__day_refresh(time_t sec) {
    struct tm t;
    localtime_r(&sec, &t);
    g_day_tm = t;
    struct tm s = t;
    s.tm_hour = 0; s.tm_min = 0; s.tm_sec = 0; s.tm_isdst = -1;
    g_day_start = mktime(&s);
    struct tm e = s;
    e.tm_mday += 1;
    g_day_end = mktime(&e);
}

static void nl__ts_init(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    g_start_wall_ms = (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
    g_start_mono_ms = nl__mono_ms();
    nl__day_refresh((time_t)(g_start_wall_ms / 1000));
}
#endif

static void nl__timestamp(char* buf, size_t cap) {
#if defined(_WIN32)
    SYSTEMTIME st;
    GetLocalTime(&st);
    snprintf(buf, cap, "%04d-%02d-%02d %02d:%02d:%02d.%03d",
             (int)st.wYear, (int)st.wMonth, (int)st.wDay,
             (int)st.wHour, (int)st.wMinute, (int)st.wSecond,
             (int)st.wMilliseconds);
#else
    pthread_once(&g_ts_once, nl__ts_init);
    int64_t wall_ms = g_start_wall_ms + (nl__mono_ms() - g_start_mono_ms);
    time_t sec = (time_t)(wall_ms / 1000);
    if (sec < g_day_start || sec >= g_day_end) nl__day_refresh(sec);
    int64_t sod = (int64_t)(sec - g_day_start);   /* 当日已过秒数（整数算术） */
    if (sod < 0) sod = 0;
    snprintf(buf, cap, "%04d-%02d-%02d %02d:%02d:%02d.%03d",
             g_day_tm.tm_year + 1900, g_day_tm.tm_mon + 1, g_day_tm.tm_mday,
             (int)(sod / 3600), (int)(sod % 3600 / 60), (int)(sod % 60),
             (int)(wall_ms % 1000));
#endif
}

static const char* nl__level_name(nl_log_level_t level) {
    static const char* names[] = {"DEBUG", "INFO", "WARN", "ERROR"};
    if (level < NL_LOG_DEBUG || level > NL_LOG_ERROR) return "?????";
    return names[level];
}

/* 文件 sink 落盘（无锁热路径，第131轮）。nl__emit 与访问日志后台线程共用。 */
static void nl__file_sink_write(const char* b, size_t n);

/* ============================================================
 * ANSI 颜色（仅 stderr，第194轮）
 * ============================================================ */
/* 按级别返回颜色码：DEBUG 青 / INFO 绿 / WARN 黄 / ERROR 红 */
static const char* nl__level_color(nl_log_level_t level) {
    switch (level) {
        case NL_LOG_DEBUG: return "\033[36m";  /* 青色 */
        case NL_LOG_INFO:  return "\033[32m";  /* 绿色 */
        case NL_LOG_WARN:  return "\033[33m";  /* 黄色 */
        case NL_LOG_ERROR: return "\033[31m";  /* 红色 */
        default:           return "\033[0m";
    }
}

#define NL__COLOR_RESET "\033[0m"

/* stderr 是否可着色：需是控制台且未设 NO_COLOR（https://no-color.org）。
 * 结果缓存（首次调用决定；Windows 首次顺带开启 VT 转义处理）。 */
static int nl__color_enabled(void) {
    /* TSan 同类修复（5k）：cached 是无锁路径上的进程级 static，多线程
     * 首次并发日志会竞争读写。改原子缓存：-1=未探测；探测本身幂等
     * （isatty/GetConsoleMode 只读或幂等设置），并发重复探测无害，
     * 用 CAS 发布结果避免撕裂读。 */
    static int cached = -1;
    int c = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (c >= 0) return c;

    int on = 0;
    if (!getenv("NO_COLOR")) {
#if defined(_WIN32)
        HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
        DWORD mode = 0;
        if (h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode)) {
            /* Win10+ 控制台默认已支持 VT，显式开启以防被关闭 */
            if (SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
                on = 1;
            }
        }
#else
        on = isatty(STDERR_FILENO) ? 1 : 0;
#endif
    }
    int expect = -1;
    (void)__atomic_compare_exchange_n(&cached, &expect, on, 0,
                                      __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    return on;
}

/* 若读到后续写者复用槽位时写入的字段，acquire 与其 release 配对，
 * 末次序号检查必能观察到此前已发布的版本变更。回调在快照外调用。 */
static int nl__cb_snapshot(nl_log_callback* out_cb, void** out_ud) {
    for (;;) {
        uint64_t s1 = __atomic_load_n(&g_cb_seq, __ATOMIC_ACQUIRE);
        nl_cb_slot* slot = &g_cb_slots[s1 & 1u];
        nl_log_callback cb = __atomic_load_n(&slot->fn, __ATOMIC_ACQUIRE);
        void* ud = cb && out_ud ? __atomic_load_n(&slot->userdata, __ATOMIC_ACQUIRE) : NULL;
        if (s1 != __atomic_load_n(&g_cb_seq, __ATOMIC_ACQUIRE)) continue;
        if (out_cb) *out_cb = cb;
        if (out_ud) *out_ud = ud;
        return cb != NULL;
    }
}

/* 整块写出（0 成功 / -1 失败）。write 无用户态缓冲，保持原逐行 fflush 的
 * "崩溃不丢"语义；O_APPEND 下每次 write 在文件末尾原子追加。 */
static int nl__fd_write(int fd, const char* b, size_t n) {
    while (n > 0) {
#if defined(_WIN32)
        unsigned chunk = n > 0x40000000u ? 0x40000000u : (unsigned)n;
        int r = _write(fd, b, chunk);
        if (r <= 0) return -1;
#else
        ssize_t r = write(fd, b, n);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
#endif
        b += r;
        n -= (size_t)r;
    }
    return 0;
}

static void nl__fd_close(int fd) {
#if defined(_WIN32)
    _close(fd);
#else
    close(fd);
#endif
}

/* 以追加方式打开 g_path（调用方持 g_lock）。失败返回 -1。 */
static int nl__open_log_fd(void) {
#if defined(_WIN32)
    return _open(g_path, _O_WRONLY | _O_CREAT | _O_APPEND | _O_BINARY,
                 _S_IREAD | _S_IWRITE);
#else
    return open(g_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
#endif
}

/* 当前文件字节数（追加模式以已有大小为轮转起点，避免首轮轮转判断失真）。 */
static size_t nl__fd_size(int fd) {
#if defined(_WIN32)
    long pos = _lseek(fd, 0, SEEK_END);
#else
    off_t pos = lseek(fd, 0, SEEK_END);
#endif
    return pos > 0 ? (size_t)pos : 0;
}

/* 轮转链：path -> path.1 -> path.2 ... -> path.keep（最旧被删除）。
 * 调用前提：旧 fd 已关闭、g_lock 已持有、无在途写者（g_inflight==0）。 */
static void nl__rotate_files(void) {
    char src[576], dst[576];

    if (g_keep <= 0) {
        /* 不保留历史：直接删除旧文件重新开始 */
        remove(g_path);
    } else {
        /* 最旧的超出 keep 范围，先删 */
        snprintf(dst, sizeof(dst), "%s.%d", g_path, g_keep);
        remove(dst);
        /* 整体后移一位（Windows rename 不允许覆盖，先 remove 目标） */
        for (int i = g_keep - 1; i >= 1; i--) {
            snprintf(src, sizeof(src), "%s.%d", g_path, i);
            snprintf(dst, sizeof(dst), "%s.%d", g_path, i + 1);
            remove(dst);
            rename(src, dst);
        }
        snprintf(dst, sizeof(dst), "%s.1", g_path);
        remove(dst);
        rename(g_path, dst);
    }
}

/* 摘除当前 fd（调用方持 g_lock）：置 g_rotating、g_fd=-1，阻止新写者进入，
 * 在条件变量上等待已在途的写者写完退出后关闭旧 fd。调用方随后用
 * nl__publish_fd_locked 发布新 fd（或 -1）、清除 g_rotating 并唤醒等待者。 */
static void nl__detach_fd_locked(void) {
    __atomic_store_n(&g_rotating, 1, __ATOMIC_SEQ_CST);
    int old = __atomic_exchange_n(&g_fd, -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_wait_detach, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&g_inflight, __ATOMIC_SEQ_CST) != 0)
        nl__wait_locked();
    __atomic_store_n(&g_wait_detach, 0, __ATOMIC_SEQ_CST);
    if (old >= 0) nl__fd_close(old);
    __atomic_store_n(&g_written, 0, __ATOMIC_RELAXED);
}

/* 发布新 fd（调用方持 g_lock；fd 可为 -1 表示不再写）。 */
static void nl__publish_fd_locked(int fd, size_t written) {
    __atomic_store_n(&g_written, written, __ATOMIC_RELAXED);
    __atomic_store_n(&g_fd, fd, __ATOMIC_RELEASE);
    __atomic_store_n(&g_rotating, 0, __ATOMIC_RELEASE);
    nl__wake_locked();
}

/* 阈值触发的轮转（写者已退出 inflight 段后调用）：在 g_lock 内复检，
 * 其它线程可能已完成轮转，此时不再重复轮转，写者重试写到当前文件。 */
static void nl__rotate_now(int expected_fd, size_t n) {
    nl__lock();
    if (__atomic_load_n(&g_fd, __ATOMIC_ACQUIRE) == expected_fd) {
        size_t cur = __atomic_load_n(&g_written, __ATOMIC_RELAXED);
        size_t maxb = __atomic_load_n(&g_max_bytes, __ATOMIC_RELAXED);
        if (maxb > 0 && cur > 0 && cur + n > maxb) {
            nl__detach_fd_locked();
            nl__rotate_files();
            int nfd = nl__open_log_fd();
            /* 打开失败时 fd=-1：后续写者直接返回（与原 g_file==NULL 语义一致） */
            nl__publish_fd_locked(nfd, 0);
        }
    }
    nl__unlock();
}

/* 打开文件 sink。path==NULL 关闭。返回 NL_OK / NL_ERROR / NL_EINVAL。
 * max_bytes==0 表示不轮转；keep 为保留的历史文件数（<0 视为 0）。 */
NL_API int nl_log_set_file(const char* path, size_t max_bytes, int keep) {
    nl__lock();
    nl__detach_fd_locked();
    if (!path || !path[0]) {
        g_path[0] = '\0';
        __atomic_store_n(&g_max_bytes, 0, __ATOMIC_RELAXED);
        g_keep = 0;
        nl__publish_fd_locked(-1, 0);
        nl__unlock();
        return NL_OK;
    }

    snprintf(g_path, sizeof(g_path), "%s", path);
    __atomic_store_n(&g_max_bytes, max_bytes, __ATOMIC_RELAXED);
    g_keep = keep < 0 ? 0 : keep;

    int fd = nl__open_log_fd();
    if (fd < 0) {
        g_path[0] = '\0';
        __atomic_store_n(&g_max_bytes, 0, __ATOMIC_RELAXED);
        g_keep = 0;
        nl__publish_fd_locked(-1, 0);
        nl__unlock();
        return NL_ERROR;
    }
    nl__publish_fd_locked(fd, nl__fd_size(fd));
    nl__unlock();
    return NL_OK;
}

NL_API void nl_log_close_file(void) {
    nl_log_set_file(NULL, 0, 0);
}

/* ============================================================
 * 核心输出
 * ============================================================ */
/* 格式化一行（无换行）：[来源] [级别] [T线程ID] [时间戳] 消息
 * 来源在最前（第81轮）：core 线程默认 [core]，扩展线程经
 * nl_log_set_source_ext 接入后显示其 library_id。
 * color 为 1 时级别字段包 ANSI 颜色码（仅用于 stderr）。 */
static int nl__format_line(char* buf, size_t cap, nl_log_level_t level,
                           const char* msg, int color) {
    char ts[40];
    nl__timestamp(ts, sizeof(ts));
    const char* src = nl_log_get_source();
    if (color) {
        return snprintf(buf, cap, "[%s] %s[%-5s]" NL__COLOR_RESET " [T%lu] [%s] %s",
                        src, nl__level_color(level), nl__level_name(level),
                        nl__tid(), ts, msg);
    }
    return snprintf(buf, cap, "[%s] [%-5s] [T%lu] [%s] %s",
                    src, nl__level_name(level), nl__tid(), ts, msg);
}

/* 访问行专用快路径格式化（第109轮）：输出与 nl__format_line 逐字节一致，
 * 但消除两次 snprintf 的格式解析与 2048B msg 中转 —— 消融实测"仅格式化"
 * 即占 INFO 档全部开销（-16.4%，与完整通道 -16% 相同，锁与写几乎不占）。
 * 手工分段 memcpy + 十进制手写；着色路径（控制台 stderr）回退原实现。
 * with_status 为 0 时 line 视为完整正文（legacy 访问日志含方法/路径/字节/
 * 对端），不再追加状态码；输出均超 cap 截断（不追加换行时由调用方补）。 */
static int nl__format_acc(char* buf, size_t cap, const char* line,
                          int status, int with_status) {
    char ts[40];
    char num[12];
    nl__timestamp(ts, sizeof(ts));
    const char* src = nl_log_get_source();

    /* status 十进制（访问行状态码，0-599） */
    int nl = 0;
    if (with_status) {
        unsigned u = (unsigned)status;
        if (u == 0) {
            num[nl++] = '0';
        } else {
            char tmp[12];
            int ti = 0;
            while (u) { tmp[ti++] = (char)('0' + u % 10); u /= 10; }
            while (ti) num[nl++] = tmp[--ti];
        }
    }

    /* tid 十进制（线程局部缓存值，恒非 0 时至多 10 位） */
    char tbuf[24];
    int tl = 0;
    unsigned long t = nl__tid();
    if (t == 0) {
        tbuf[tl++] = '0';
    } else {
        char tmp[24];
        int ti = 0;
        while (t) { tmp[ti++] = (char)('0' + t % 10); t /= 10; }
        while (ti) tbuf[tl++] = tmp[--ti];
    }

    /* 分段： '[' src '] [' 'INFO ' '] [T' tid '] [' ts '] ' line [' ' status] */
    const char* parts[12];
    size_t lens[12];
    int np = 0;
#define NL__ACC_P(s, n) do { parts[np] = (s); lens[np] = (n); np++; } while (0)
    NL__ACC_P("[", 1);
    NL__ACC_P(src, strlen(src));
    NL__ACC_P("] [", 3);
    NL__ACC_P("INFO ", 5);                 /* nl__level_name(INFO) 的 %-5s 宽度 */
    NL__ACC_P("] [T", 4);
    NL__ACC_P(tbuf, (size_t)tl);
    NL__ACC_P("] [", 3);
    NL__ACC_P(ts, strlen(ts));
    NL__ACC_P("] ", 2);
    NL__ACC_P(line, strlen(line));
    if (with_status) {
        NL__ACC_P(" ", 1);
        NL__ACC_P(num, (size_t)nl);
    }
#undef NL__ACC_P

    size_t total = 0;
    for (int i = 0; i < np; i++) total += lens[i];
    if (total + 1 >= cap) {                 /* 超长：按原语义截断到 cap-1 */
        total = 0;
        for (int i = 0; i < np; i++) {
            size_t take = lens[i];
            if (total + take >= cap) take = cap - 1 - total;
            if (take) { memcpy(buf + total, parts[i], take); total += take; }
            if (total >= cap - 1) break;
        }
        return (int)total;
    }
    size_t off = 0;
    for (int i = 0; i < np; i++) {
        memcpy(buf + off, parts[i], lens[i]);
        off += lens[i];
    }
    return (int)off;
}

static void nl__emit(nl_log_level_t level, const char* fmt, va_list ap) {
    if (level < __atomic_load_n(&g_level, __ATOMIC_RELAXED)) return;

    char msg[2048];
    vsnprintf(msg, sizeof(msg), fmt, ap);

    nl_log_callback cb = NULL;
    void* cb_ud = NULL;
    if (nl__cb_snapshot(&cb, &cb_ud)) {
        /* callback 路径：与旧实现一致，只分发不写 stderr（在无锁快照外调用，
         * 允许用户回调内再次记录日志而不死锁） */
        cb(level, msg, cb_ud);
    } else {
        char line[2300];
        int n = nl__format_line(line, sizeof(line), level, msg, nl__color_enabled());
        if (n > 0) {
            if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
            /* 换行并入缓冲一次写出；直接写 stderr 的 fd，不经 stdio 锁。 */
            line[n++] = '\n';
            (void)nl__fd_write(2, line, (size_t)n);
        }
    }

    /* 文件 sink 独立于 callback：只要开着或正在轮转就进入等待写出（永不着色） */
    if (__atomic_load_n(&g_fd, __ATOMIC_ACQUIRE) >= 0 ||
        __atomic_load_n(&g_rotating, __ATOMIC_ACQUIRE)) {
        char line[2300];
        int n = nl__format_line(line, sizeof(line), level, msg, 0);
        if (n < 0) return;
        if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
        line[n++] = '\n';
        nl__file_sink_write(line, (size_t)n);
    }
}

/* ============================================================
 * 访问日志异步通道（第108轮，P0-2）
 *
 * 背景：INFO 档访问日志每请求一行同步 write。Windows 上 stderr 为同步
 * 控制台/管道写，压测实测 4 线程 QPS 6.6k（关日志 5.3 万）；POSIX 上
 * 每行也是热路径里唯一的 write 系统调用。外部压测报告列为 P0。
 *
 * 方案：仅访问日志行（nl_log_acc）走有界指针环 —— 生产侧完成格式化
 * （时间戳/线程 ID 必须是产生时刻的），入环即返回；后台线程按 5ms 批量
 * drain，按当时 sink 写 stderr/文件。ERROR/WARN 及其他 nl_log 调用保持
 * 同步（低频、需立即可见）；设置了 callback 时访问日志也走同步分发
 * （保持既有 callback 语义）。nl_log_flush() 排空（测试与退出钩子）。
 *
 * fork 安全（进程模式迁移的硬约束）：POSIX 经 pthread_atfork child 处理器
 * —— 继承的环内容归父进程（父进程负责写出），子进程线程不存在，标记
 * 懒重启，下次入环时重新拉起。Windows 无 fork。
 * ============================================================ */
#define NL_ACC_RING_SIZE 4096    /* 2 的幂；槽池大小与两个无锁环容量。250k 行/s × 5ms
                                  * 批窗 ≈ 1250 行峰值，4096 充裕（第109轮 1024→4096：
                                  * signal 节流到 1ms 后 drain 频率下降，峰值积压变大） */
#define NL_ACC_SLOT_SIZE 240     /* 槽内联容量（含换行）；实测访问行均 ~70B。
                                  * 超长行（路径 >170 字符，罕见）生产侧同步写，
                                  * 不入环 —— 语义不变、常见路径零 malloc（第109轮） */

struct nl__acc_slot {
    unsigned short len;          /* 实际字节数（含 \n），≤ NL_ACC_SLOT_SIZE */
    char data[NL_ACC_SLOT_SIZE];
};

/* 无锁双环：g_acc_data 承载已填好的槽（生产 → 后台/维护 flush）；
 * g_acc_free 承载空闲槽（消费/初始化 → 生产）。两环均为无锁 MPMC，
 * 生产者入队路径不取锁；槽对象在启动时一次性分配，热路径零 malloc。 */
static nl_mpmc_ring_t g_acc_data;
static nl_mpmc_ring_t g_acc_free;
static struct nl__acc_slot* g_acc_slots = NULL;
static int g_acc_rings_inited = 0;   /* 双环是否已初始化（fork 后子进程清 0） */
static unsigned g_acc_dropped = 0;   /* 环满/空闲槽耗尽丢弃计数（原子） */
static int g_acc_running = 0;        /* 后台线程存活（fork 后子进程=0） */
static int g_acc_stop = 0;
static unsigned g_acc_last_sig_ms = 0;   /* 唤醒节流基准（32 位毫秒，原子） */

#if defined(_WIN32)
static CRITICAL_SECTION g_acc_cs;
static INIT_ONCE g_acc_cs_once = INIT_ONCE_STATIC_INIT;
static CONDITION_VARIABLE g_acc_cv;
static HANDLE g_acc_thread = NULL;
static BOOL CALLBACK nl__acc_cs_init(PINIT_ONCE o, PVOID p, PVOID* c) {
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_acc_cs);
    InitializeConditionVariable(&g_acc_cv);
    return TRUE;
}
static void nl__acc_lock(void) {
    InitOnceExecuteOnce(&g_acc_cs_once, nl__acc_cs_init, NULL, NULL);
    EnterCriticalSection(&g_acc_cs);
}
static void nl__acc_unlock(void) { LeaveCriticalSection(&g_acc_cs); }
#else
static pthread_mutex_t g_acc_cs = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_acc_cv = PTHREAD_COND_INITIALIZER;
static pthread_t g_acc_thread;
static void nl__acc_lock(void)   { pthread_mutex_lock(&g_acc_cs); }
static void nl__acc_unlock(void) { pthread_mutex_unlock(&g_acc_cs); }
#endif

/* 单调毫秒（唤醒节流用，vDSO ~20ns）。g_acc_cs/g_acc_cv 现只用于
 * 启动/等待与 fork 子进程重置，热路径入队不取锁。 */
static long long nl__acc_now_ms(void) {
#if defined(_WIN32)
    return (long long)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

/* 访问日志后台线程空闲退避：活跃突发仍按 5ms 安全超时，静默 50ms 后
 * 拉长到 200ms；新入队仍通过条件变量立即唤醒，降低空闲唤醒频率。 */
static unsigned long nl__acc_wait_ms(void) {
    unsigned now = (unsigned)nl__acc_now_ms();
    unsigned last = __atomic_load_n(&g_acc_last_sig_ms, __ATOMIC_RELAXED);
    return ((unsigned)(now - last) >= 50u) ? 200u : 5u;
}

/* 退出 inflight 段；仅当最后一个写者退出且有 detach 等待时短暂取锁唤醒。 */
static void nl__drop_inflight(void) {
    __atomic_sub_fetch(&g_inflight, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_inflight, __ATOMIC_SEQ_CST) == 0 &&
        __atomic_load_n(&g_wait_detach, __ATOMIC_ACQUIRE)) {
        nl__lock();
        nl__wake_locked();
        nl__unlock();
    }
}

/* 文件 sink 落盘（第131轮：写出热路径不取锁）。
 * 写者公告 inflight → 复核 fd 未被换走 → write() → 退出公告；g_written 原子累加。
 * 达到阈值时先退出 inflight 段，再经 nl__rotate_now 持锁串行轮转，随后重试写新文件。
 * 轮转窗口（g_fd==-1 且 g_rotating）等待条件变量后重试，不丢行；sink 关闭则直接返回。
 * nl__emit（单行）与访问日志后台线程（批量）共用同一 sink 语义。 */
static void nl__file_sink_write(const char* b, size_t n) {
    if (n == 0) return;
    for (;;) {
        int fd = __atomic_load_n(&g_fd, __ATOMIC_ACQUIRE);
        if (fd < 0) {
            if (__atomic_load_n(&g_rotating, __ATOMIC_ACQUIRE)) {
                nl__lock();
                while (__atomic_load_n(&g_rotating, __ATOMIC_ACQUIRE))
                    nl__wait_locked();
                nl__unlock();
                continue;
            }
            return;   /* sink 未开启或已关闭 */
        }
        __atomic_add_fetch(&g_inflight, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&g_fd, __ATOMIC_ACQUIRE) != fd) {
            /* 取号期间旧 fd 已被轮转摘走：退出重试 */
            nl__drop_inflight();
            continue;
        }
        size_t cur = __atomic_load_n(&g_written, __ATOMIC_RELAXED);
        size_t maxb = __atomic_load_n(&g_max_bytes, __ATOMIC_RELAXED);
        if (maxb > 0 && cur > 0 && cur + n > maxb) {
            nl__drop_inflight();
            nl__rotate_now(fd, n);
            continue;
        }
        if (nl__fd_write(fd, b, n) == 0)
            __atomic_add_fetch(&g_written, n, __ATOMIC_RELAXED);
        nl__drop_inflight();
        return;
    }
}

/* 批量落盘（第109轮）：一整批一次 stderr write + 一次文件写出 ——
 * 原逐行写在 250k 行/s 下是 500k+ write/s 的后台空转（报告 16.8MB/s 刷盘
 * 全部按行 syscall）。文件轮转按批检查（粒度 ≤16KB，g_max_bytes 为 MB 级
 * 可接受）。与单行路径同一 sink 语义，仅合并系统调用。 */
static void nl__acc_write_batch(const char* b, size_t n) {
    if (n == 0) return;
    if (!nl__cb_snapshot(NULL, NULL)) (void)nl__fd_write(2, b, n);
    if (__atomic_load_n(&g_fd, __ATOMIC_ACQUIRE) >= 0 ||
        __atomic_load_n(&g_rotating, __ATOMIC_ACQUIRE))
        nl__file_sink_write(b, n);
}

/* 后台 drain：无锁地从数据环取槽，拷入栈批缓冲，攒满 16KB 即写一批，
 * 用过的槽立即归还空闲环；批写与报丢弃在锁外。 */
static void nl__acc_drain(void) {
    char batch[16 * 1024];
    size_t bn = 0;
    void* p = NULL;

    while (nl_ring_pop(&g_acc_data, &p) == NL_RING_OK && p) {
        struct nl__acc_slot* s = (struct nl__acc_slot*)p;
        if (bn + s->len > sizeof(batch)) {   /* 批满：先写一批 */
            nl__acc_write_batch(batch, bn);
            bn = 0;
        }
        memcpy(batch + bn, s->data, s->len);
        bn += s->len;
        (void)nl_ring_push(&g_acc_free, s);
        p = NULL;
    }
    nl__acc_write_batch(batch, bn);

    unsigned dropped = __atomic_exchange_n(&g_acc_dropped, 0, __ATOMIC_RELAXED);
    if (dropped) {
        /* 丢弃是内部故障：同步补一条 ERROR（不入环，防再次溢出循环） */
        nl_log(NL_LOG_ERROR, "access log ring full, %u line(s) dropped", dropped);
    }
}

#if defined(_WIN32)
static DWORD WINAPI nl__acc_thread_fn(LPVOID arg) {
    (void)arg;
    for (;;) {
        nl__acc_lock();
        int stop = __atomic_load_n(&g_acc_stop, __ATOMIC_ACQUIRE);
        if (!stop && nl_ring_size(&g_acc_data) == 0)
            SleepConditionVariableCS(&g_acc_cv, &g_acc_cs, (DWORD)nl__acc_wait_ms());
        stop = __atomic_load_n(&g_acc_stop, __ATOMIC_ACQUIRE);
        nl__acc_unlock();
        nl__acc_drain();
        if (stop) break;
    }
    return 0;
}
#else
static void* nl__acc_thread_fn(void* arg) {
    (void)arg;
    for (;;) {
        nl__acc_lock();
        if (!__atomic_load_n(&g_acc_stop, __ATOMIC_ACQUIRE) &&
            nl_ring_size(&g_acc_data) == 0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += (long)(nl__acc_wait_ms() * 1000UL * 1000UL);
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&g_acc_cv, &g_acc_cs, &ts);
        }
        int stop = __atomic_load_n(&g_acc_stop, __ATOMIC_ACQUIRE);
        nl__acc_unlock();
        nl__acc_drain();
        if (stop) break;
    }
    return NULL;
}

/* fork 子进程：继承的环内容归父（父进程线程负责写出），本侧线程不存在；
 * 销毁继承的双环并标记懒重启，下次入环时重新初始化。 */
static void nl__acc_fork_child(void) {
    if (!__atomic_load_n(&g_acc_running, __ATOMIC_ACQUIRE)) return;
    nl__acc_lock();
    __atomic_store_n(&g_acc_running, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_acc_stop, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_acc_dropped, 0, __ATOMIC_RELEASE);
    if (g_acc_rings_inited) {
        nl_ring_destroy(&g_acc_data);
        nl_ring_destroy(&g_acc_free);
        g_acc_rings_inited = 0;
        /* g_acc_slots 保留，后续 start 重新初始化双环并灌入空闲槽 */
    }
    nl__acc_unlock();
}
#endif

/* 双环初始化（调用方持 g_acc_lock）：一次性分配槽池并把所有槽放入空闲环。 */
static int nl__acc_rings_init(void) {
    if (g_acc_rings_inited) return 0;
    if (!g_acc_slots) {
        g_acc_slots = (struct nl__acc_slot*)calloc(NL_ACC_RING_SIZE, sizeof(struct nl__acc_slot));
        if (!g_acc_slots) return -1;
    }
    if (nl_ring_init(&g_acc_data, NL_ACC_RING_SIZE) != NL_RING_OK) return -1;
    if (nl_ring_init(&g_acc_free, NL_ACC_RING_SIZE) != NL_RING_OK) {
        nl_ring_destroy(&g_acc_data);
        return -1;
    }
    for (size_t i = 0; i < NL_ACC_RING_SIZE; i++)
        (void)nl_ring_push(&g_acc_free, &g_acc_slots[i]);
    g_acc_rings_inited = 1;
    return 0;
}

/* 启动后台线程（懒启动；幂等）。 */
static void nl__acc_start(void) {
    static int hook_done = 0;
    nl__acc_lock();
    if (__atomic_load_n(&g_acc_running, __ATOMIC_ACQUIRE)) { nl__acc_unlock(); return; }
    if (nl__acc_rings_init() != 0) { nl__acc_unlock(); return; }   /* 分配失败：退化为同步写 */
    __atomic_store_n(&g_acc_stop, 0, __ATOMIC_RELEASE);
#if defined(_WIN32)
    g_acc_thread = CreateThread(NULL, 0, nl__acc_thread_fn, NULL, 0, NULL);
    if (!g_acc_thread) { nl__acc_unlock(); return; }
#else
    if (pthread_create(&g_acc_thread, NULL, nl__acc_thread_fn, NULL) != 0) {
        nl__acc_unlock();
        return;
    }
    pthread_detach(g_acc_thread);   /* 生命周期 = 进程；flush 经环状态同步 */
#endif
    __atomic_store_n(&g_acc_running, 1, __ATOMIC_RELEASE);
    if (!hook_done) {
        hook_done = 1;
        atexit(nl_log_flush);           /* 退出前排空：最后 ≤5ms 的行不丢 */
#if !defined(_WIN32)
        pthread_atfork(NULL, NULL, nl__acc_fork_child);
#endif
    }
    nl__acc_unlock();
}


/* ============================================================
 * 日志来源（第81轮）：每条日志行最前输出 [source]
 * 线程局部存储；未设置时为 "core"（netleaf core）。
 * 扩展经 nl_log_set_source_ext(扩展识别 id) 接入——与 nl_extension
 * 注册表的 library_id 联动，id 未注册则拒绝设置。
 * ============================================================ */
#if defined(_MSC_VER)
static __declspec(thread) const char* g_src = NULL;
#else
static __thread const char* g_src = NULL;
#endif

NL_API void nl_log_set_source(const char* source) {
    g_src = (source && source[0]) ? source : NULL;
}

NL_API const char* nl_log_get_source(void) {
    return g_src ? g_src : "core";
}

NL_API int nl_log_set_source_ext(const char* ext_id) {
    if (!ext_id || !ext_id[0]) return NL_ERROR;
    /* 与扩展识别 id 联动：必须是 nl_extension 注册表中已存在的 library_id */
    if (!nl_extension_access(ext_id)) return NL_ERROR;
    g_src = ext_id;
    return NL_OK;
}

/* ============================================================
 * 公共 API
 * ============================================================ */
NL_API void nl_log_set_level(nl_log_level_t level) {
    __atomic_store_n(&g_level, level, __ATOMIC_RELEASE);
}

NL_API nl_log_level_t nl_log_get_level(void) {
    return __atomic_load_n(&g_level, __ATOMIC_RELAXED);
}

NL_API void nl_log_set_callback(nl_log_callback callback, void* user_data) {
    nl__cb_lock();
    uint64_t next = __atomic_load_n(&g_cb_seq, __ATOMIC_RELAXED) + 1;
    nl_cb_slot* slot = &g_cb_slots[next & 1u];
    __atomic_store_n(&slot->userdata, user_data, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->fn, callback, __ATOMIC_RELEASE);
    __atomic_store_n(&g_cb_seq, next, __ATOMIC_RELEASE);
    nl__cb_unlock();
}

NL_API void nl_log(nl_log_level_t level, const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    nl__emit(level, format, ap);
    va_end(ap);
}

NL_API void nl_log_debug(const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    nl__emit(NL_LOG_DEBUG, format, ap);
    va_end(ap);
}

NL_API void nl_log_info(const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    nl__emit(NL_LOG_INFO, format, ap);
    va_end(ap);
}

NL_API void nl_log_warn(const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    nl__emit(NL_LOG_WARN, format, ap);
    va_end(ap);
}

NL_API void nl_log_error(const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    nl__emit(NL_LOG_ERROR, format, ap);
    va_end(ap);
}

/* ---- 访问日志异步通道（无锁双环；入队不取锁）---- */

/* 已完成前缀/时间戳/换行的访问日志行入环（或按既有语义同步退化）。 */
static void nl__acc_enqueue(char* buf, int n) {
    /* 启动快速路径（第109轮）：原子读 running，常规请求不再走 start 加锁 */
    if (!__atomic_load_n(&g_acc_running, __ATOMIC_ACQUIRE))
        nl__acc_start();
    if (!__atomic_load_n(&g_acc_running, __ATOMIC_ACQUIRE)) {
        fwrite(buf, 1, (size_t)n, stderr);   /* 启动失败退化同步 */
        return;
    }

    /* 超长行（槽装不下，罕见）：同步写，语义不变、不截断 */
    if (n > NL_ACC_SLOT_SIZE) {
        nl__acc_write_batch(buf, (size_t)n);
        return;
    }

    /* 取空闲槽 → 写内容 → 发布到数据环；无锁、热路径零 malloc。 */
    void* p = NULL;
    if (nl_ring_pop(&g_acc_free, &p) != NL_RING_OK || !p) {
        __atomic_add_fetch(&g_acc_dropped, 1, __ATOMIC_RELAXED);
        return;                         /* 槽池耗尽：丢本行，drain 侧汇总报 ERROR */
    }
    struct nl__acc_slot* s = (struct nl__acc_slot*)p;
    s->len = (unsigned short)n;
    memcpy(s->data, buf, (size_t)n);
    if (nl_ring_push(&g_acc_data, s) != NL_RING_OK) {
        (void)nl_ring_push(&g_acc_free, s);
        __atomic_add_fetch(&g_acc_dropped, 1, __ATOMIC_RELAXED);
        return;
    }
    /* 唤醒节流到 1ms（第109轮语义）：原子比较，只有一个生产者负责唤醒；
     * 后台线程 5ms 超时兜底，保证不丢行。 */
    unsigned now = (unsigned)nl__acc_now_ms();
    unsigned last = __atomic_load_n(&g_acc_last_sig_ms, __ATOMIC_RELAXED);
    if ((unsigned)(now - last) >= 1) {
        unsigned expected = last;
        if (__atomic_compare_exchange_n(&g_acc_last_sig_ms, &expected, now, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            /* 与等待侧阻塞判断共用 g_acc_cs，避免唤醒发生在检查空队列与
             * cond_wait 之间而丢失（空闲 200ms 超时下不能依赖短超时兜底）。 */
            nl__acc_lock();
#if defined(_WIN32)
            WakeAllConditionVariable(&g_acc_cv);
#else
            pthread_cond_signal(&g_acc_cv);
#endif
            nl__acc_unlock();
        }
    }
}

NL_API void nl_log_acc(const char* line, int status) {
    if (!line || __atomic_load_n(&g_level, __ATOMIC_RELAXED) != NL_LOG_INFO) return;
    if (nl__cb_snapshot(NULL, NULL)) { nl_log(NL_LOG_INFO, "%s %d", line, status); return; }  /* callback 保持同步分发 */

    /* 生产侧格式化完整行：时间戳与线程 ID 必须是请求发生时刻的
     *（后台线程补格式会拿错 tid/时间）。无色走手工快路径（第109轮，
     * 消融实测格式化占 INFO 档全部开销）；控制台着色回退原实现。 */
    char buf[2300];
    int n;
    if (nl__color_enabled()) {
        char msg[2048];
        if (snprintf(msg, sizeof(msg), "%s %d", line, status) <= 0) return;
        n = nl__format_line(buf, sizeof(buf), NL_LOG_INFO, msg, 1);
    } else {
        n = nl__format_acc(buf, sizeof(buf), line, status, 1);
    }
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    buf[n++] = '\n';
    nl__acc_enqueue(buf, n);
}

NL_API void nl_log_acc_line(const char* line) {
    if (!line || __atomic_load_n(&g_level, __ATOMIC_RELAXED) > NL_LOG_INFO) return;
    if (nl__cb_snapshot(NULL, NULL)) { nl_log(NL_LOG_INFO, "%s", line); return; }  /* callback 保持同步分发 */

    char buf[2300];
    int n;
    if (nl__color_enabled()) {
        n = nl__format_line(buf, sizeof(buf), NL_LOG_INFO, line, 1);
    } else {
        n = nl__format_acc(buf, sizeof(buf), line, 0, 0);
    }
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    buf[n++] = '\n';
    nl__acc_enqueue(buf, n);
}

NL_API void nl_log_flush(void) {
    if (!__atomic_load_n(&g_acc_running, __ATOMIC_ACQUIRE)) return;
    /* 主动排空到数据环空（判定空 = 调用时刻前入环的行全部写出）。
     * 与后台线程并发 drain 安全：nl_mpmc_ring 多消费者互斥取槽。 */
    for (;;) {
        if (nl_ring_size(&g_acc_data) == 0) break;
        nl__acc_drain();
    }
}

/* ============================================================
 * 本地化日志（第80轮）
 * 英文原文恒定输出（安全边界：lang 扩展只能追加译文、不能篡改原文）；
 * lang 已加载且当前语言注册了 code 译文、且译文与原文不同（en_us 判重）
 * 时，紧跟输出一条译文行（同 level）。lang 是软依赖——动态解析，
 * 未加载/未注册则只输出英文，core 不链接 lang（避免循环依赖）。
 * ============================================================ */
extern void* nl_extension_get_func_by_id(const char* ext_id, const char* func_name);

typedef const char* (*nl__lang_get_error_fn)(int lib_id, int error_code);

NL_API void nl_log_localized(nl_log_level_t level, int code, const char* format, ...) {
    char en[512];
    va_list ap;
    va_start(ap, format);
    vsnprintf(en, sizeof(en), format, ap);
    va_end(ap);
    nl_log(level, "%s", en);

    /* 动态解析 lang 的 nl_lang_get_error（ISO C 禁止 void* 直转函数指针：经 union） */
    union { void* v; nl__lang_get_error_fn f; } fn;
    fn.v = nl_extension_get_func_by_id("lang", "nl_lang_get_error");
    if (!fn.f) return;                       /* lang 未加载：只有英文 */
    const char* tr = fn.f(NL_LIB_LOG, code);
    if (!tr || !tr[0]) return;               /* 词条未注册 */
    if (strcmp(tr, en) == 0) return;         /* 无参文案且与原文相同（en_us） */

    /* 译文模板与英文模板占位同构：复用同一组实参格式化后判重 */
    char zh[512];
    va_start(ap, format);
    vsnprintf(zh, sizeof(zh), tr, ap);
    va_end(ap);
    if (strcmp(zh, en) != 0) nl_log(level, "%s", zh);   /* 译文紧跟原文 */
}

NL_API void nl_debug_enable(int enable) {
    __atomic_store_n(&g_debug_mode, enable ? 1 : 0, __ATOMIC_RELEASE);
    if (enable) {
        __atomic_store_n(&g_level, NL_LOG_DEBUG, __ATOMIC_RELEASE);
        nl_log_info("Debug mode enabled");
    } else {
        nl_log_info("Debug mode disabled");
    }
}

NL_API int nl_debug_is_enabled(void) {
    return __atomic_load_n(&g_debug_mode, __ATOMIC_RELAXED);
}
