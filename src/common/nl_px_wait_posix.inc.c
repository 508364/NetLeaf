/*
 * nl_px_wait_posix.inc.c - POSIX 平台 fd 等待实现（平台无关文本 include）
 *
 * 被 Linux / macOS 平台源文件 include，实现 nl_px_io.h 声明的统一等待接口。
 *
 * 为什么用 poll()：POSIX 的 select() 使用 fd_set 位图，FD_SET(fd) 在
 * fd >= FD_SETSIZE（glibc/musl 默认 1024）时会越界写（栈/堆内存破坏）。
 * 本库的连接槽位上限为 min(4096, nproc*64)，单进程 fd 数可超过 1024，
 * 因此业务 fd 不能直接喂给 FD_SET。poll() 无 fd 数值上限。
 *
 * 约定由外层平台源文件先定义特性宏（_GNU_SOURCE / _DARWIN_C_SOURCE）并
 * 包含本文件。返回语义见 nl_px_io.h：>0 就绪位掩码/条目数，0 超时，-1 出错。
 */
#include "nl_px_io.h"

#include <poll.h>
#include <errno.h>
#include <stdlib.h>
#include <time.h>

static int nl_px_map_revents(short revents) {
    int want = 0;
    if (revents & (POLLIN | POLLPRI | POLLHUP | POLLERR | POLLNVAL))
        want |= NL_PX_WANT_READ;
    if (revents & (POLLOUT | POLLHUP | POLLERR | POLLNVAL))
        want |= NL_PX_WANT_WRITE;
    return want;
}

static long long nl_px_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + (long long)(ts.tv_nsec / 1000000);
}

int nl_px_wait_fd(intptr_t fd, int want, int timeout_ms) {
    int out = 0;
    int r = nl_px_wait_two(fd, want, -1, 0, timeout_ms, &out, NULL);
    return r > 0 ? out : r;
}

int nl_px_wait_many(nl_px_wait_item* items, size_t n, int timeout_ms) {
    if (!items && n) return -1;

    struct pollfd stack_p[64];
    struct pollfd* pfds = NULL;
    if (n == 0) {
        /* 纯超时休眠：poll(NULL,0,timeout) 语义即休眠，EINTR 不消耗预算 */
        long long deadline = (timeout_ms >= 0) ? nl_px_now_ms() + timeout_ms : 0;
        for (;;) {
            int remaining = -1;
            if (timeout_ms >= 0) {
                long long left = deadline - nl_px_now_ms();
                if (left < 0) left = 0;
                remaining = (left > 0x7fffffffLL) ? 0x7fffffff : (int)left;
            }
            int r = poll(NULL, 0, remaining);
            if (r >= 0) return 0;
            if (errno == EINTR) continue;
            return -1;
        }
    }

    pfds = (n <= 64) ? stack_p : (struct pollfd*)malloc(n * sizeof(*pfds));
    if (!pfds) return -1;
    for (size_t i = 0; i < n; i++) {
        items[i].ready = 0;
        pfds[i].fd = (int)items[i].fd;
        pfds[i].events = (short)(((items[i].want & NL_PX_WANT_READ) ? POLLIN : 0) |
                                 ((items[i].want & NL_PX_WANT_WRITE) ? POLLOUT : 0));
        pfds[i].revents = 0;
    }

    long long deadline = (timeout_ms >= 0) ? nl_px_now_ms() + timeout_ms : 0;
    int rc = 0;
    for (;;) {
        int remaining = -1;
        if (timeout_ms >= 0) {
            long long left = deadline - nl_px_now_ms();
            if (left < 0) left = 0;
            remaining = (left > 0x7fffffffLL) ? 0x7fffffff : (int)left;
        }
        rc = poll(pfds, (nfds_t)n, remaining);
        if (rc >= 0) break;
        if (errno != EINTR) break;
    }
    if (rc > 0) {
        for (size_t i = 0; i < n; i++)
            items[i].ready = nl_px_map_revents(pfds[i].revents);
    }
    if (pfds != stack_p) free(pfds);
    return rc;
}

int nl_px_wait_two(intptr_t fd1, int want1, intptr_t fd2, int want2,
                   int timeout_ms, int* out1, int* out2) {
    if (out1) *out1 = 0;
    if (out2) *out2 = 0;
    if (fd1 < 0 && fd2 < 0) return 0;

    /* 超时截止时刻：timeout_ms < 0 表示无限等待；有限超时在 EINTR 重试时
     * 按真实剩余时间递减，避免被信号反复打断后无限延长等待。 */
    long long deadline = (timeout_ms >= 0) ? nl_px_now_ms() + timeout_ms : 0;

    struct pollfd pfds[2];
    int n = 0;
    int idx1 = -1, idx2 = -1;
    if (fd1 >= 0) {
        pfds[n].fd = (int)fd1;
        pfds[n].events = (short)(((want1 & NL_PX_WANT_READ) ? POLLIN : 0) |
                                 ((want1 & NL_PX_WANT_WRITE) ? POLLOUT : 0));
        pfds[n].revents = 0;
        idx1 = n++;
    }
    if (fd2 >= 0) {
        pfds[n].fd = (int)fd2;
        pfds[n].events = (short)(((want2 & NL_PX_WANT_READ) ? POLLIN : 0) |
                                 ((want2 & NL_PX_WANT_WRITE) ? POLLOUT : 0));
        pfds[n].revents = 0;
        idx2 = n++;
    }

    for (;;) {
        int remaining = -1;
        if (timeout_ms >= 0) {
            long long left = deadline - nl_px_now_ms();
            if (left < 0) left = 0;
            remaining = (left > 0x7fffffffLL) ? 0x7fffffff : (int)left;
        }
        int r = poll(pfds, (nfds_t)n, remaining);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return 0;
        int m1 = (idx1 >= 0) ? nl_px_map_revents(pfds[idx1].revents) : 0;
        int m2 = (idx2 >= 0) ? nl_px_map_revents(pfds[idx2].revents) : 0;
        if (out1) *out1 = m1;
        if (out2) *out2 = m2;
        return (m1 || m2) ? 1 : 0;
    }
}
