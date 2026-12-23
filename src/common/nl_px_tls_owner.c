/*
 * nl_px_tls_owner.c - TLS/H2 隧道槽位所有权句柄实现（平台无关）
 *
 * 状态迁移（均在 o->lock 内判定/修改，避免与隧道线程结束竞态）：
 *   create:   (host, idx, completed=0)
 *   redirect: (src, idx) -> (dst, -1)，转移线程计数
 *   rebind:   (dst, -1)  -> (dst, slot)，返回 completed
 *   finish:   completed=1，标记当前槽位完成并唤醒所属引擎，递减线程计数
 *   orphan:   host=NULL、idx=-1，接管线程计数
 */
#include "nl_px_tls_owner.h"
#include "../include/netleaf.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#if defined(_WIN32)
    #include <io.h>
#else
    #include <unistd.h>
#endif

static void px_owner_lock(nl_px_tls_owner_t* o) {
#if defined(_WIN32)
    EnterCriticalSection(&o->lock);
#else
    pthread_mutex_lock(&o->lock);
#endif
}

static void px_owner_unlock(nl_px_tls_owner_t* o) {
#if defined(_WIN32)
    LeaveCriticalSection(&o->lock);
#else
    pthread_mutex_unlock(&o->lock);
#endif
}

nl_px_tls_owner_t* nl_px_tls_owner_create(void* host, int idx) {
    nl_px_tls_owner_t* o = (nl_px_tls_owner_t*)calloc(1, sizeof(*o));
    if (!o) return NULL;
#if defined(_WIN32)
    InitializeCriticalSection(&o->lock);
#else
    if (pthread_mutex_init(&o->lock, NULL) != 0) {
        free(o);
        return NULL;
    }
#endif
    o->host = host;
    o->idx = idx;
    o->completed = 0;
    return o;
}

void nl_px_tls_owner_destroy(nl_px_tls_owner_t* o) {
    if (!o) return;
    /* 与隧道线程完成路径的锁同步：若线程仍在锁内，等其解锁后再销毁。 */
    px_owner_lock(o);
    px_owner_unlock(o);
#if defined(_WIN32)
    DeleteCriticalSection(&o->lock);
#else
    pthread_mutex_destroy(&o->lock);
#endif
    free(o);
}

void nl_px_tls_owner_finish(nl_px_tls_owner_t* o, const nl_px_tls_host_ops_t* ops) {
    if (!o || !ops) return;
    void* host;
    int idx, wp;
    px_owner_lock(o);
    o->completed = 1;
    host = o->host;
    idx = o->idx;
    if (host && idx >= 0 && ops->slot_mark_done)
        ops->slot_mark_done(host, idx);
    wp = (host && ops->wake_fd) ? ops->wake_fd(host) : -1;
    px_owner_unlock(o);
    if (wp > 0) {
        char b = 1;
        int wn = (int)write(wp, &b, 1);
        if (wn <= 0)
            nl_log(NL_LOG_WARN, "Web: TLS owner wake pipe write failed (fd=%d)", wp);
    }
    if (host && ops->threads_add) ops->threads_add(host, -1);
}

int nl_px_tls_owner_redirect(nl_px_tls_owner_t* o, void* src_host, void* dst_host,
                             const nl_px_tls_host_ops_t* ops) {
    if (!o) return -1;
    px_owner_lock(o);
    if (o->completed) {
        px_owner_unlock(o);
        return -1;
    }
    /* 迁移途中 idx=-1：隧道线程完成时只置 completed 并唤醒目标，不写源槽。 */
    o->host = dst_host;
    o->idx = -1;
    if (ops && ops->threads_add) {
        ops->threads_add(src_host, -1);
        ops->threads_add(dst_host, 1);
    }
    px_owner_unlock(o);
    return 0;
}

int nl_px_tls_owner_rebind(nl_px_tls_owner_t* o, void* host, int idx) {
    if (!o) return 1;
    int completed;
    px_owner_lock(o);
    o->host = host;
    o->idx = idx;
    completed = o->completed;
    px_owner_unlock(o);
    return completed;
}

int nl_px_tls_owner_orphan(nl_px_tls_owner_t* o, const nl_px_tls_host_ops_t* ops) {
    if (!o) return 1;
    int done;
    void* prev = NULL;
    px_owner_lock(o);
    done = o->completed;
    if (!done) {
        prev = o->host;
        o->host = NULL;
        o->idx = -1;
    }
    px_owner_unlock(o);
    if (!done && prev && ops && ops->threads_add) ops->threads_add(prev, -1);
    return done;
}
