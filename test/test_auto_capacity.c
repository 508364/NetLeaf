/* 冷却期内填满初始 64 槽。全部请求先发完，不靠新连接或关闭旧连接推动扩容。 */
#define _POSIX_C_SOURCE 200809L
#include "netleaf.h"
#include <arpa/inet.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int main(void) {
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus < 2) return 77;
    enum { N = 96 };
    struct pollfd fds[N];
    char data[N][512] = {{0}};
    int used[N] = {0}, opened = 0, done = 0;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int probe = socket(AF_INET, SOCK_STREAM, 0);
    socklen_t len = sizeof(addr);
    if (probe < 0 || bind(probe, (void*)&addr, len) || getsockname(probe, (void*)&addr, &len)) return 1;
    close(probe);
    nl_web_server_t* s = nl_web_create(ntohs(addr.sin_port));
    if (!s) return 1;
    nl_log_set_level(NL_LOG_WARN);
    nl_web_set_listen_mode(s, NL_WEB_LISTEN_V4);
    nl_web_set_engine_threads(s, 0);
    nl_web_set_max_conns(s, (int)(cpus > 32 ? 32 : cpus)*64);
    nl_web_add_route(s, "/capacity", "capacity-ok", "text/plain");
    long long start = now_ms();
    if (nl_web_start(s)) goto end;
    const char req[] = "GET /capacity HTTP/1.1\r\nHost: t\r\nConnection: keep-alive\r\n\r\n";
    for (int i = 0; i < N; ++i) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) goto end;
        fds[opened++] = (struct pollfd){fd, POLLIN, 0};
        if (connect(fd, (void*)&addr, len) || send(fd, req, sizeof(req)-1, 0) != sizeof(req)-1) goto end;
    }
    printf("burst: %d clients in %lld ms\n", opened, now_ms()-start);
    while (done < N) {
        int left = (int)(start+3500-now_ms());
        if (left <= 0 || poll(fds, N, left) <= 0) break;
        for (int i = 0; i < N; ++i) {
            if (!fds[i].revents) continue;
            if (!(fds[i].revents & POLLIN)) goto end;
            ssize_t n = recv(fds[i].fd, data[i]+used[i], sizeof(data[i])-1-used[i], 0);
            if (n <= 0) goto end;
            used[i] += (int)n;
            if (strstr(data[i], "\r\n\r\ncapacity-ok")) {
                if (strncmp(data[i], "HTTP/1.1 200 ", 13)) goto end;
                fds[i].events = 0;
                ++done;
            }
        }
    }
end:
    printf("completed: %d/%d in %lld ms\n", done, N, now_ms()-start);
    for (int i = 0; i < opened; ++i) close(fds[i].fd);
    nl_web_stop(s);
    nl_web_destroy(s);
    return done != N;
}
