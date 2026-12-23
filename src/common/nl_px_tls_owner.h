/*
 * nl_px_tls_owner.h - TLS/H2 隧道槽位所有权句柄（平台无关，一份实现）
 *
 * 背景：Web 引擎的 TLS/H2 隧道由独立线程持有 fd 与 TLS 会话，引擎事件循环
 * 通过"完成通知"回收槽位。线程间迁移时需要把完成通知的目标槽位从源引擎
 * 重定向到目标引擎，使隧道线程结束时写目标槽位的完成标记并唤醒目标引擎。
 *
 * 所有权句柄即承担该职责：
 *   - finish：隧道线程结束的统一入口（置 completed、标记目标槽位、唤醒引擎、
 *     递减所属引擎计数）；
 *   - redirect：迁移导出时在锁内把 (host, idx) 交给目标引擎并转移计数；
 *   - rebind：目标引擎导入时绑定到新槽位并读回是否已完成；
 *   - orphan：放弃句柄（目标槽满/退出清理等异常路径），接管计数并告知
 *     调用方是否可立即释放。
 *
 * 平台层只提供三个最小回调（标记槽位完成、取唤醒 fd、增减线程计数），
 * 锁同步与状态机全部收敛在本模块，Linux 与 macOS 不再各写一份。
 */
#ifndef NL_PX_TLS_OWNER_H
#define NL_PX_TLS_OWNER_H

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
    #endif
    #include <winsock2.h>
    #include <windows.h>
#else
    #include <pthread.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* 平台宿主回调：host 为平台引擎指针（对公共层不透明）。 */
typedef struct nl_px_tls_host_ops {
    /* 标记槽位完成：fd_client=-1、fd_upstream=0、tls_done=1（越界自行忽略） */
    void (*slot_mark_done)(void* host, int idx);
    /* 返回引擎唤醒管道写端 fd（<=0 表示尚未就绪） */
    int  (*wake_fd)(void* host);
    /* 增减引擎的活跃隧道线程计数（原子操作） */
    void (*threads_add)(void* host, int delta);
} nl_px_tls_host_ops_t;

/* 所有权句柄。字段仅由本模块接口访问，平台层不直接读写。 */
typedef struct nl_px_tls_owner {
#if defined(_WIN32)
    CRITICAL_SECTION lock;
#else
    pthread_mutex_t lock;
#endif
    void* host;        /* 当前所属引擎；迁移途中或放弃后为 NULL */
    int   idx;         /* 当前槽位；迁移途中为 -1 */
    int   completed;   /* 隧道线程已结束 */
} nl_px_tls_owner_t;

/* 分配并初始化句柄（host/idx 初始绑定）。失败返回 NULL。 */
nl_px_tls_owner_t* nl_px_tls_owner_create(void* host, int idx);

/* 销毁句柄（与 finish/其他接口的锁同步后释放；o 可为 NULL）。
 * 调用方须保证此时没有其他线程再访问该句柄（已完成或已 orphan）。 */
void nl_px_tls_owner_destroy(nl_px_tls_owner_t* o);

/* 隧道线程结束，统一收口：锁内置 completed=1 并标记当前槽位完成、取唤醒 fd，
 * 解锁后写唤醒管道并递减所属引擎的隧道线程计数。o 可为 NULL。 */
void nl_px_tls_owner_finish(nl_px_tls_owner_t* o, const nl_px_tls_host_ops_t* ops);

/* 迁移导出：把句柄重定向到目标引擎（idx 置 -1，源计数 -1、目标计数 +1）。
 * 返回 0=成功；-1=隧道已完成，不可迁移。 */
int nl_px_tls_owner_redirect(nl_px_tls_owner_t* o, void* src_host, void* dst_host,
                             const nl_px_tls_host_ops_t* ops);

/* 迁移导入：绑定到目标引擎的新槽位，返回 1=隧道线程已完成（调用方应直接
 * 回收槽位），0=仍在进行。 */
int nl_px_tls_owner_rebind(nl_px_tls_owner_t* o, void* host, int idx);

/* 放弃尚未完成的句柄：置 host=NULL 让线程结束时不写任何引擎，并接管其
 * 线程计数。返回 1=线程已完成，可安全销毁；0=线程仍会按自身生命周期收尾。 */
int nl_px_tls_owner_orphan(nl_px_tls_owner_t* o, const nl_px_tls_host_ops_t* ops);

#ifdef __cplusplus
}
#endif

#endif /* NL_PX_TLS_OWNER_H */
