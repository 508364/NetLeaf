/* 有界 MPMC 环：序号发布协议（生产者在 CAS tail 后发布槽位，
 * 消费者在 CAS head 后取出数据再归还槽位）。序号不取模，A-B-A 只在
 * size_t 序号回绕后才发生；实际生命周期不可能达到该回绕点。 */
#include "nl_mpmc_ring.h"

#include <stdlib.h>
#include <string.h>

int nl_ring_init(nl_mpmc_ring_t* q, size_t capacity) {
    if (!q) return NL_RING_ERROR;
    memset(q, 0, sizeof(*q));
    if (capacity == 0) capacity = 4096;
    if (capacity > ((size_t)1 << 30)) return NL_RING_ERROR;
    size_t cap = 1;
    while (cap < capacity) cap <<= 1;
    q->slots = (nl_ring_slot_t*)calloc(cap, sizeof(*q->slots));
    if (!q->slots) return NL_RING_ERROR;
    q->capacity = cap;
    q->mask = cap - 1;
    for (size_t i = 0; i < cap; i++) q->slots[i].seq = i;
    q->head = q->tail = 0;
    q->closed = 0;
    return NL_RING_OK;
}

void nl_ring_destroy(nl_mpmc_ring_t* q) {
    if (!q) return;
    free(q->slots);
    q->slots = NULL;
    q->capacity = q->mask = 0;
}

int nl_ring_push(nl_mpmc_ring_t* q, void* item) {
    if (!q || !q->slots || !item) return NL_RING_ERROR;
    if (__atomic_load_n(&q->closed, __ATOMIC_ACQUIRE)) return NL_RING_CLOSED;

    size_t pos = __atomic_load_n(&q->tail, __ATOMIC_RELAXED);
    for (;;) {
        nl_ring_slot_t* s = &q->slots[pos & q->mask];
        size_t seq = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        intptr_t diff = (intptr_t)seq - (intptr_t)pos;
        if (diff == 0) {
            if (__atomic_compare_exchange_n(&q->tail, &pos, pos + 1, 1,
                                             __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                s->data = item;
                __atomic_store_n(&s->seq, pos + 1, __ATOMIC_RELEASE);
                return NL_RING_OK;
            }
        } else if (diff < 0) {
            return NL_RING_FULL;
        } else {
            pos = __atomic_load_n(&q->tail, __ATOMIC_RELAXED);
        }
        if (__atomic_load_n(&q->closed, __ATOMIC_ACQUIRE)) return NL_RING_CLOSED;
    }
}

int nl_ring_pop(nl_mpmc_ring_t* q, void** item) {
    if (!q || !q->slots || !item) return NL_RING_ERROR;
    *item = NULL;
    size_t pos = __atomic_load_n(&q->head, __ATOMIC_RELAXED);
    for (;;) {
        nl_ring_slot_t* s = &q->slots[pos & q->mask];
        size_t seq = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        intptr_t diff = (intptr_t)seq - (intptr_t)(pos + 1);
        if (diff == 0) {
            if (__atomic_compare_exchange_n(&q->head, &pos, pos + 1, 1,
                                             __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                *item = s->data;
                s->data = NULL;
                __atomic_store_n(&s->seq, pos + q->capacity, __ATOMIC_RELEASE);
                return NL_RING_OK;
            }
        } else if (diff < 0) {
            if (__atomic_load_n(&q->closed, __ATOMIC_ACQUIRE)) return NL_RING_CLOSED;
            return NL_RING_EMPTY;
        } else {
            pos = __atomic_load_n(&q->head, __ATOMIC_RELAXED);
        }
        if (__atomic_load_n(&q->closed, __ATOMIC_ACQUIRE)) return NL_RING_CLOSED;
    }
}

void nl_ring_close(nl_mpmc_ring_t* q) {
    if (q) __atomic_store_n(&q->closed, 1, __ATOMIC_RELEASE);
}

int nl_ring_is_closed(const nl_mpmc_ring_t* q) {
    return q ? __atomic_load_n(&q->closed, __ATOMIC_ACQUIRE) : 1;
}

size_t nl_ring_size(const nl_mpmc_ring_t* q) {
    if (!q) return 0;
    size_t t = __atomic_load_n(&q->tail, __ATOMIC_ACQUIRE);
    size_t h = __atomic_load_n(&q->head, __ATOMIC_ACQUIRE);
    return t >= h ? t - h : 0;
}

size_t nl_ring_capacity(const nl_mpmc_ring_t* q) {
    return q ? q->capacity : 0;
}
