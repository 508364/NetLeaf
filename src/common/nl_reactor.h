/*
 * nl_reactor.h - 平台事件层（Linux epoll / macOS kqueue / Windows WSAPoll）
 *
 * 每 reactor 由固定 owner 线程运行；连接的回调只在 owner 线程执行。
 * 其它线程只能通过 post/call_later/call_every 投递任务（无锁 MPMC 队列），
 * stop 可从其它线程调用。add/mod/del 和事件回调必须在 owner 线程调用。
 *
 * 定时器也经跨线程任务投递，call_later/every 可从其它线程调用；
 * cancel_timer 必须在 owner 线程（例如事件/定时器回调内）调用。
 */
#ifndef NL_REACTOR_H
#define NL_REACTOR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef intptr_t nl_reactor_fd_t;

#define NL_REACTOR_READ  0x01u
#define NL_REACTOR_WRITE 0x02u
#define NL_REACTOR_ERROR 0x04u

#define NL_REACTOR_OK    0
#define NL_REACTOR_FAIL  (-1)
#define NL_REACTOR_STOPPED 1

typedef struct nl_reactor nl_reactor_t;
typedef void (*nl_reactor_io_cb)(nl_reactor_t* r, nl_reactor_fd_t fd,
                                 void* user_data, uint32_t events);
typedef void (*nl_reactor_task_cb)(nl_reactor_t* r, void* user_data);

int nl_reactor_create(nl_reactor_t** out, size_t max_events);
void nl_reactor_destroy(nl_reactor_t* r);

int nl_reactor_add(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events,
                   nl_reactor_io_cb cb, void* user_data);
int nl_reactor_mod(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events);
int nl_reactor_del(nl_reactor_t* r, nl_reactor_fd_t fd);

/* timeout_ms < 0 表示直到有事件、任务或 stop；正常返回 0，stop 返回 STOPPED。
 * 投递队列分批处理；有剩余任务时本轮不阻塞，调用方应继续驱动下一轮。 */
int nl_reactor_run_once(nl_reactor_t* r, int timeout_ms);
void nl_reactor_stop(nl_reactor_t* r);

/* 跨线程投递任务；stop 可跳过未执行的任务，user_data 始终由调用方管理。
 * 销毁前必须先结束 owner 并等待所有投递线程退出。 */
int nl_reactor_post(nl_reactor_t* r, nl_reactor_task_cb cb, void* user_data);

/* 返回非 0 的 timer id，失败返回 0。一次性与周期定时器共用接口。 */
uint64_t nl_reactor_call_later(nl_reactor_t* r, int delay_ms,
                               nl_reactor_task_cb cb, void* user_data);
uint64_t nl_reactor_call_every(nl_reactor_t* r, int interval_ms,
                               nl_reactor_task_cb cb, void* user_data);
int nl_reactor_cancel_timer(nl_reactor_t* r, uint64_t id);

int64_t nl_reactor_now_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* NL_REACTOR_H */
