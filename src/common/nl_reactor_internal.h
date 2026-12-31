/* reactor 平台后端共享的内部接口（不属于公共 API） */
#ifndef NL_REACTOR_INTERNAL_H
#define NL_REACTOR_INTERNAL_H

#include "nl_reactor.h"
#include "nl_mpmc_ring.h"

#ifdef _WIN32
#include <winsock2.h>
#endif

typedef struct nl_reactor_watch {
    nl_reactor_fd_t fd;
    uint32_t events;
    uint32_t generation;
    nl_reactor_io_cb cb;
    void* user_data;
    struct nl_reactor_watch* next;
} nl_reactor_watch_t;

typedef struct nl_reactor_timer {
    uint64_t id;
    int64_t due_ms;
    int interval_ms;
    nl_reactor_task_cb cb;
    void* user_data;
    struct nl_reactor_timer* next;
} nl_reactor_timer_t;

typedef struct nl_reactor_post {
    nl_reactor_task_cb cb;
    void* user_data;
    nl_reactor_timer_t* timer;
} nl_reactor_post_t;

struct nl_reactor {
    void* backend;
    nl_reactor_watch_t** buckets;
    size_t bucket_count;
    size_t watch_count;
    nl_mpmc_ring_t posts;
    volatile int stopped;
    int wake_pending; /* 同一批投递只需一次后端唤醒 */
    volatile uint64_t next_timer_id;
    nl_reactor_timer_t* timers;
    uint64_t active_timer;
    int cancel_active_timer;
    uint32_t generation; /* owner 独占，0 保留给内部唤醒或无标签后端 */
};

int nl_reactor_backend_init(nl_reactor_t* r);
void nl_reactor_backend_destroy(nl_reactor_t* r);
int nl_reactor_backend_add(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events);
int nl_reactor_backend_mod(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events);
int nl_reactor_backend_del(nl_reactor_t* r, nl_reactor_fd_t fd);
int nl_reactor_backend_wait(nl_reactor_t* r, int timeout_ms);
void nl_reactor_backend_wakeup(nl_reactor_t* r);
/* 非阻塞地清空唤醒通道；由 owner 在取完任务后、进入等待前调用。 */
void nl_reactor_backend_drain_wakeup(nl_reactor_t* r);

void nl_reactor_dispatch(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events, uint32_t generation);

#endif /* NL_REACTOR_INTERNAL_H */
