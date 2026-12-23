/*
 * nl_mpmc_ring.h - 有界无锁多生产者/消费者指针环
 *
 * 队列元素为调用方持有的指针（消息/任务/连接状态），队列本身不管理
 * 元素生命周期。槽位序号采用 64 位（Windows 兼容最小 32 位 size_t 序号）
 * 发布/消费协议，槽位内不使用互斥锁。容量向上取 2 的幂。
 *
 * 内存所有权：队列存储在自身分配区内；destroy 要求已停止生产者/消费者。
 * close 不等待、不释放元素，调用方负责处理未消费元素和线程退出。
 */
#ifndef NL_MPMC_RING_H
#define NL_MPMC_RING_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NL_RING_OK    0
#define NL_RING_EMPTY 1
#define NL_RING_FULL  2
#define NL_RING_CLOSED 3
#define NL_RING_ERROR (-1)

typedef struct nl_ring_slot {
    void* data;
    size_t seq;
} nl_ring_slot_t;

typedef struct nl_mpmc_ring {
    nl_ring_slot_t* slots;
    size_t capacity;
    size_t mask;
    volatile size_t head;   /* 消费位置 */
    volatile size_t tail;   /* 生产位置 */
    volatile int closed;
} nl_mpmc_ring_t;

/* capacity <= 0 时取默认 4096；最大 2^30（防止容量算术溢出）。 */
int nl_ring_init(nl_mpmc_ring_t* q, size_t capacity);
void nl_ring_destroy(nl_mpmc_ring_t* q);

/* 返回 NL_RING_OK / NL_RING_FULL / NL_RING_CLOSED。 */
int nl_ring_push(nl_mpmc_ring_t* q, void* item);
/* 返回 NL_RING_OK / NL_RING_EMPTY / NL_RING_CLOSED。 */
int nl_ring_pop(nl_mpmc_ring_t* q, void** item);

void nl_ring_close(nl_mpmc_ring_t* q);
int nl_ring_is_closed(const nl_mpmc_ring_t* q);
size_t nl_ring_size(const nl_mpmc_ring_t* q);
size_t nl_ring_capacity(const nl_mpmc_ring_t* q);

#ifdef __cplusplus
}
#endif

#endif /* NL_MPMC_RING_H */
