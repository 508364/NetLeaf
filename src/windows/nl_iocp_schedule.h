/* IOCP 完成线程共享维护时钟。单调时间取自 GetTickCount64；不按完成包数量计时。 */
#ifndef NL_IOCP_SCHEDULE_H
#define NL_IOCP_SCHEDULE_H
#include <stdint.h>

typedef struct {
    int64_t retry_ms;
    int64_t maintenance_ms;
    int64_t scan_ms;
} nl_iocp_schedule;

enum { NL_IOCP_RETRY = 1, NL_IOCP_MAINTAIN = 2, NL_IOCP_SCAN = 4 };

static inline void nl_iocp_schedule_init(nl_iocp_schedule* clock, int64_t now) {
    clock->retry_ms = clock->maintenance_ms = clock->scan_ms = now;
}

/* 延迟时合并错过的周期，不补跑。旧快照不能覆盖其他线程已更新的时间。 */
static inline int nl_iocp_claim(int64_t* stamp, int64_t now, int interval) {
    int64_t last = __atomic_load_n(stamp, __ATOMIC_RELAXED);
    return now - last >= interval &&
        __atomic_compare_exchange_n(stamp, &last, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

static inline unsigned nl_iocp_due(nl_iocp_schedule* clock, int64_t now, int waiting_write) {
    unsigned mask = 0;
    if (waiting_write && nl_iocp_claim(&clock->retry_ms, now, 20)) mask |= NL_IOCP_RETRY;
    if (nl_iocp_claim(&clock->maintenance_ms, now, 200)) mask |= NL_IOCP_MAINTAIN;
    if (nl_iocp_claim(&clock->scan_ms, now, 500)) mask |= NL_IOCP_SCAN;
    return mask;
}
#endif
