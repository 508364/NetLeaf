/*
 * nl_reactor.c - 平台无关的 watch 表、跨线程任务队列与定时器
 *
 * watch 只在 owner 线程增删查；跨线程 post 经无锁 MPMC 环，唤醒由平台
 * 后端完成。定时器链表只在 owner 线程维护，取消可在其回调中执行。
 */
#ifndef _GNU_SOURCE   /* c99 严格模式下暴露 clock_gettime/CLOCK_MONOTONIC */
#define _GNU_SOURCE
#endif

#include "nl_reactor_internal.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

int64_t nl_reactor_now_ms(void) {
#ifdef _WIN32
    return (int64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

static size_t watch_hash(nl_reactor_fd_t fd, size_t n) {
    uintptr_t x = (uintptr_t)fd;
    x ^= x >> 17;
    x *= (uintptr_t)0x9e3779b97f4a7c15ULL;
    return (size_t)x & (n - 1);
}

static nl_reactor_watch_t* watch_find(nl_reactor_t* r, nl_reactor_fd_t fd) {
    if (!r || !r->buckets) return NULL;
    nl_reactor_watch_t* w = r->buckets[watch_hash(fd, r->bucket_count)];
    while (w && w->fd != fd) w = w->next;
    return w;
}

void nl_reactor_dispatch(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events, uint32_t generation) {
    if (__atomic_load_n(&r->stopped, __ATOMIC_ACQUIRE)) return;
    nl_reactor_watch_t* w = watch_find(r, fd);
    if (w && (!generation || generation == w->generation) && w->cb)
        w->cb(r, fd, w->user_data, events);
}

int nl_reactor_create(nl_reactor_t** out, size_t max_events) {
    if (!out) return NL_REACTOR_FAIL;
    *out = NULL;
    nl_reactor_t* r = (nl_reactor_t*)calloc(1, sizeof(*r));
    if (!r) return NL_REACTOR_FAIL;
    r->bucket_count = 1024;
    while (r->bucket_count < max_events * 4 && r->bucket_count < 65536)
        r->bucket_count <<= 1;
    r->buckets = (nl_reactor_watch_t**)calloc(r->bucket_count, sizeof(*r->buckets));
    if (!r->buckets || nl_ring_init(&r->posts, 4096) != NL_RING_OK) {
        free(r->buckets);
        free(r);
        return NL_REACTOR_FAIL;
    }
    r->next_timer_id = 1;
    if (nl_reactor_backend_init(r) != 0) {
        nl_ring_destroy(&r->posts);
        free(r->buckets);
        free(r);
        return NL_REACTOR_FAIL;
    }
    *out = r;
    return NL_REACTOR_OK;
}

void nl_reactor_destroy(nl_reactor_t* r) {
    if (!r) return;
    nl_reactor_stop(r);
    nl_reactor_backend_destroy(r);
    if (r->buckets) {
        for (size_t i = 0; i < r->bucket_count; i++) {
            nl_reactor_watch_t* w = r->buckets[i];
            while (w) {
                nl_reactor_watch_t* n = w->next;
                free(w);
                w = n;
            }
        }
        free(r->buckets);
    }
    nl_reactor_timer_t* t = r->timers;
    while (t) {
        nl_reactor_timer_t* n = t->next;
        free(t);
        t = n;
    }
    void* item;
    while (nl_ring_pop(&r->posts, &item) == NL_RING_OK) {
        nl_reactor_post_t* p = (nl_reactor_post_t*)item;
        free(p->timer);   /* 尚未进入定时器链表的投递项 */
        free(p);
    }
    nl_ring_destroy(&r->posts);
    free(r);
}

int nl_reactor_add(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events,
                   nl_reactor_io_cb cb, void* user_data) {
    if (!r || !cb || watch_find(r, fd)) return NL_REACTOR_FAIL;
    nl_reactor_watch_t* w = (nl_reactor_watch_t*)calloc(1, sizeof(*w));
    if (!w) return NL_REACTOR_FAIL;
    /* 后端同步复制当前代号；同批已返回的事件不再属于重注册的 fd。 */
    if (++r->generation == 0) ++r->generation;
    if (nl_reactor_backend_add(r, fd, events) != 0) {
        free(w);
        return NL_REACTOR_FAIL;
    }
    w->generation = r->generation;
    w->fd = fd;
    w->events = events;
    w->cb = cb;
    w->user_data = user_data;
    size_t h = watch_hash(fd, r->bucket_count);
    w->next = r->buckets[h];
    r->buckets[h] = w;
    r->watch_count++;
    return NL_REACTOR_OK;
}

int nl_reactor_mod(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events) {
    nl_reactor_watch_t* w = watch_find(r, fd);
    if (!w) return NL_REACTOR_FAIL;
    if (++r->generation == 0) ++r->generation;
    if (nl_reactor_backend_mod(r, fd, events) != 0) return NL_REACTOR_FAIL;
    w->generation = r->generation;
    w->events = events;
    return NL_REACTOR_OK;
}

int nl_reactor_del(nl_reactor_t* r, nl_reactor_fd_t fd) {
    if (!r) return NL_REACTOR_FAIL;
    size_t h = watch_hash(fd, r->bucket_count);
    nl_reactor_watch_t** pp = &r->buckets[h];
    while (*pp && (*pp)->fd != fd) pp = &(*pp)->next;
    if (!*pp) return NL_REACTOR_FAIL;
    (void)nl_reactor_backend_del(r, fd);
    nl_reactor_watch_t* dead = *pp;
    *pp = dead->next;
    free(dead);
    r->watch_count--;
    return NL_REACTOR_OK;
}

static void notify_posts(nl_reactor_t* r) {
    if (!__atomic_exchange_n(&r->wake_pending, 1, __ATOMIC_ACQ_REL))
        nl_reactor_backend_wakeup(r);
}

int nl_reactor_post(nl_reactor_t* r, nl_reactor_task_cb cb, void* user_data) {
    if (!r || !cb || __atomic_load_n(&r->stopped, __ATOMIC_ACQUIRE))
        return NL_REACTOR_FAIL;
    nl_reactor_post_t* p = (nl_reactor_post_t*)calloc(1, sizeof(*p));
    if (!p) return NL_REACTOR_FAIL;
    p->cb = cb;
    p->user_data = user_data;
    if (nl_ring_push(&r->posts, p) != NL_RING_OK) {
        free(p);
        return NL_REACTOR_FAIL;
    }
    notify_posts(r);
    return NL_REACTOR_OK;
}

static uint64_t reactor_schedule(nl_reactor_t* r, int delay_ms,
                                 int interval_ms, nl_reactor_task_cb cb,
                                 void* user_data) {
    if (!r || !cb || delay_ms < 0 || __atomic_load_n(&r->stopped, __ATOMIC_ACQUIRE)) return 0;
    nl_reactor_timer_t* t = (nl_reactor_timer_t*)calloc(1, sizeof(*t));
    if (!t) return 0;
    t->id = __atomic_add_fetch(&r->next_timer_id, 1, __ATOMIC_ACQ_REL);
    t->interval_ms = interval_ms;
    t->cb = cb;
    t->user_data = user_data;
    t->due_ms = nl_reactor_now_ms() + delay_ms;
    nl_reactor_post_t* p = (nl_reactor_post_t*)calloc(1, sizeof(*p));
    if (!p) { free(t); return 0; }
    p->timer = t;
    /* 成功入队后 owner 可能立即执行并释放零延时定时器。 */
    uint64_t id = t->id;
    if (nl_ring_push(&r->posts, p) != NL_RING_OK) {
        free(p);
        free(t);
        return 0;
    }
    notify_posts(r);
    return id;
}

uint64_t nl_reactor_call_later(nl_reactor_t* r, int delay_ms,
                               nl_reactor_task_cb cb, void* user_data) {
    return reactor_schedule(r, delay_ms, 0, cb, user_data);
}

uint64_t nl_reactor_call_every(nl_reactor_t* r, int interval_ms,
                               nl_reactor_task_cb cb, void* user_data) {
    if (interval_ms <= 0) return 0;
    return reactor_schedule(r, interval_ms, interval_ms, cb, user_data);
}

static void timer_insert(nl_reactor_t* r, nl_reactor_timer_t* t) {
    nl_reactor_timer_t** pp = &r->timers;
    while (*pp && (*pp)->due_ms <= t->due_ms) pp = &(*pp)->next;
    t->next = *pp;
    *pp = t;
}

int nl_reactor_cancel_timer(nl_reactor_t* r, uint64_t id) {
    if (!r || id == 0) return NL_REACTOR_FAIL;
    if (r->active_timer == id) {
        r->cancel_active_timer = 1;
        return NL_REACTOR_OK;
    }
    nl_reactor_timer_t** pp = &r->timers;
    while (*pp && (*pp)->id != id) pp = &(*pp)->next;
    if (!*pp) return NL_REACTOR_FAIL;
    nl_reactor_timer_t* dead = *pp;
    *pp = dead->next;
    free(dead);
    return NL_REACTOR_OK;
}

#define NL_POST_BATCH 1024
static int drain_posts(nl_reactor_t* r, int budget, int* executed) {
    int count = 0;
    while (count < budget && !__atomic_load_n(&r->stopped, __ATOMIC_ACQUIRE)) {
        void* item = NULL;
        if (nl_ring_pop(&r->posts, &item) != NL_RING_OK) break;
        nl_reactor_post_t* p = (nl_reactor_post_t*)item;
        if (p->timer) timer_insert(r, p->timer);
        else if (p->cb) {
            *executed = 1;
            p->cb(r, p->user_data);
        }
        free(p);
        count++;
    }
    return count;
}

static int run_due_timers(nl_reactor_t* r) {
    int count = 0;
    int64_t now = nl_reactor_now_ms();
    while (r->timers && r->timers->due_ms <= now &&
           !__atomic_load_n(&r->stopped, __ATOMIC_ACQUIRE)) {
        nl_reactor_timer_t* t = r->timers;
        r->timers = t->next;
        r->active_timer = t->id;
        r->cancel_active_timer = 0;
        t->cb(r, t->user_data);
        r->active_timer = 0;
        if (t->interval_ms > 0 && !r->cancel_active_timer &&
            !__atomic_load_n(&r->stopped, __ATOMIC_ACQUIRE)) {
            t->due_ms += t->interval_ms;
            if (t->due_ms <= now) t->due_ms = now + t->interval_ms;
            timer_insert(r, t);
        } else {
            free(t);
        }
        count++;
    }
    return count;
}

int nl_reactor_run_once(nl_reactor_t* r, int timeout_ms) {
    if (!r) return NL_REACTOR_FAIL;
    if (__atomic_load_n(&r->stopped, __ATOMIC_ACQUIRE)) return NL_REACTOR_STOPPED;
    int executed = 0;
    int used = drain_posts(r, NL_POST_BATCH, &executed);
    /* 先清通知再允许新唤醒。清标志前合并的投递由下方复查捕获；
     * 清标志后入队的生产者负责写唤醒。stop 也必须在清通知后复查。 */
    nl_reactor_backend_drain_wakeup(r);
    __atomic_exchange_n(&r->wake_pending, 0, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&r->stopped, __ATOMIC_ACQUIRE)) return NL_REACTOR_STOPPED;
    if (executed || nl_ring_size(&r->posts)) timeout_ms = 0;

    if (r->timers) {
        int64_t remain = r->timers->due_ms - nl_reactor_now_ms();
        if (remain < 0) remain = 0;
        if (timeout_ms < 0 || remain < timeout_ms) timeout_ms = (int)remain;
    }
    int rc = nl_reactor_backend_wait(r, timeout_ms);
    if (rc != 0) return rc;
    drain_posts(r, NL_POST_BATCH - used, &executed);
    run_due_timers(r);
    if (__atomic_load_n(&r->stopped, __ATOMIC_ACQUIRE)) return NL_REACTOR_STOPPED;
    return NL_REACTOR_OK;
}

void nl_reactor_stop(nl_reactor_t* r) {
    if (!r) return;
    if (!__atomic_exchange_n(&r->stopped, 1, __ATOMIC_ACQ_REL))
        nl_reactor_backend_wakeup(r);
}
