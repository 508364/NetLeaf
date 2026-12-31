/* 模拟持续取到完成包的消费者。虚拟时钟不依赖实际线程调度延迟。 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include "../src/windows/nl_iocp_schedule.h"

enum { N = 4, TICKS = 1000 };
static pthread_barrier_t sync_point;
static nl_iocp_schedule schedule;
static unsigned counts[N][3];

static void* consume(void* data) {
    unsigned* result = data;
    for (int tick = 1; tick <= TICKS; ++tick) {
        pthread_barrier_wait(&sync_point);
        unsigned mask = nl_iocp_due(&schedule, (int64_t)UINT32_MAX - 100 + tick, 1);
        if (mask & NL_IOCP_RETRY) ++result[0];
        if (mask & NL_IOCP_MAINTAIN) ++result[1];
        if (mask & NL_IOCP_SCAN) ++result[2];
    }
    return NULL;
}

int main(void) {
    int64_t start = (int64_t)UINT32_MAX - 100;
    nl_iocp_schedule_init(&schedule, start);
    if (pthread_barrier_init(&sync_point, NULL, N)) return 1;
    pthread_t consumers[N];
    for (int i=0; i<N; ++i)
        if (pthread_create(&consumers[i], NULL, consume, counts[i])) return 1;
    unsigned total[3] = {0};
    for (int i=0; i<N; ++i) {
        if (pthread_join(consumers[i], NULL)) return 1;
        for (int k=0; k<3; ++k) total[k] += counts[i][k];
    }
    pthread_barrier_destroy(&sync_point);
    printf("retry=%u maintenance=%u scan=%u\n",total[0],total[1],total[2]);
    if (total[0]!=50 || total[1]!=5 || total[2]!=2) return 1;
    /* 长时间挂起后只执行一次，旧快照不回拨，无待写时不触发重试。 */
    if (nl_iocp_due(&schedule,start+9000,0)!=(NL_IOCP_MAINTAIN|NL_IOCP_SCAN)) return 1;
    if (nl_iocp_due(&schedule,start+9000,0) || nl_iocp_due(&schedule,start+800,1)) return 1;
    if (nl_iocp_due(&schedule,start+9001,1)!=NL_IOCP_RETRY) return 1;
    nl_iocp_schedule_init(&schedule,start+9200);
    return nl_iocp_due(&schedule,start+9219,1)!=0;
}
