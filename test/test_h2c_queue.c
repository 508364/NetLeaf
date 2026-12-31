/* h2c 桥：用 PING 确认读线程已处理排队与取消，不依赖 sleep。 */
#define _POSIX_C_SOURCE 200809L
#include "../src/common/nl_px_h2.h"
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

enum { WORKERS = 32, STREAMS = 36, CANCEL = 33 };
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate = PTHREAD_COND_INITIALIZER;
static int released, calls, threads;
static __thread int visited;

static int lookup(void* ctx, const char* path, nl_px_local_route* out) {
    (void)ctx; (void)path;
    pthread_mutex_lock(&mu);
    if (!visited) { visited = 1; ++threads; }
    ++calls;
    while (!released) pthread_cond_wait(&gate, &mu);
    pthread_mutex_unlock(&mu);
    out->type = NL_PX_LOCAL_CONTENT;
    out->content = "ok";
    out->content_len = 2;
    out->content_type = "text/plain";
    return 1;
}

static void* bridge(void* arg) {
    static const nl_px_local_ops ops = {lookup, NULL};
    int rc = nl_px_h2_bridge_run(*(int*)arg, 1, NULL, 0, 0, 5000, NULL, &ops);
    return (void*)(intptr_t)rc;
}

static int transfer(int fd, unsigned char* p, size_t n, int writing) {
    while (n) {
        ssize_t r = writing ? send(fd, p, n, 0) : recv(fd, p, n, 0);
        if (r <= 0) return -1;
        p += r; n -= (size_t)r;
    }
    return 0;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    int fd[2]; pthread_t tid;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd)) return 1;
    struct timeval tv = {5,0};
    if (setsockopt(fd[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) ||
        pthread_create(&tid, NULL, bridge, &fd[1])) return 1;
    unsigned char pre[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    unsigned char settings[9] = {0,0,0,4};
    unsigned char ping[17] = {0,0,8,6,0,0,0,0,0,1,2,3,4,5,6,7,8};
    unsigned char rst[] = {0,0,4,3,0,0,0,0,2*CANCEL-1,0,0,0,8};
    if (transfer(fd[0], pre, sizeof(pre)-1, 1) || transfer(fd[0], settings, 9, 1)) return 1;
    for (int i = 1; i <= STREAMS; ++i) {
        /* HPACK: GET, http, /, :authority=t */
        unsigned char headers[] = {0,0,6,1,5,0,0,0,(unsigned char)(2*i-1),0x82,0x86,0x84,1,1,'t'};
        if (transfer(fd[0], headers, sizeof(headers), 1)) return 1;
    }
    if (transfer(fd[0], rst, sizeof(rst), 1) || transfer(fd[0], ping, sizeof(ping), 1)) return 1;
    int seen[STREAMS+1] = {0}, count = 0, ack = 0;
    for (int i = 0; i < STREAMS*3 && count < STREAMS-1; ++i) {
        unsigned char h[9], data[1024];
        if (transfer(fd[0], h, 9, 0)) return 1;
        size_t n = ((size_t)h[0]<<16) | ((size_t)h[1]<<8) | h[2];
        if (n > sizeof(data) || transfer(fd[0], data, n, 0)) return 1;
        if (h[3] == 6 && h[4] == 1 && n == 8 && !memcmp(data, ping+9, 8)) {
            pthread_mutex_lock(&mu);
            released = ack = 1;
            pthread_cond_broadcast(&gate);
            pthread_mutex_unlock(&mu);
        } else if (h[3] == 0) {
            int id = (h[8]+1)/2;
            if (!ack || !(h[8]&1) || id > STREAMS || id == CANCEL || seen[id]++ ||
                !(h[4]&1) || n != 2 || memcmp(data,"ok",2)) return 1;
            ++count;
        } else if (h[3] == 3) return 1;
    }
    close(fd[0]);
    void* result = NULL;
    if (pthread_join(tid, &result) || result) return 1;
    pthread_mutex_lock(&mu);
    int ok = ack && count == STREAMS-1 && calls == count && threads == WORKERS;
    printf("h2c: responses=%d lookups=%d workers=%d\n", count, calls, threads);
    pthread_mutex_unlock(&mu);
    return !ok;
}
