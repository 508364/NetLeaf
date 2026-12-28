/*
 * nl_px_wait_windows.c - Windows 平台 fd 等待实现（WSAPoll）
 *
 * 平台专属实现：Windows 的 fd_set 是定长 SOCKET 数组（默认 FD_SETSIZE=64），
 * 句柄值大时 FD_SET 会越界写，因此统一用 WSAPoll（Vista+，本库最低
 * _WIN32_WINNT 为 0x0600）等待，无 FD_SETSIZE 限制。
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdlib.h>

#include "common/nl_px_io.h"

static int nl_px_map_revents_win(short revents) {
    int want = 0;
    if (revents & (POLLRDNORM | POLLRDBAND | POLLHUP | POLLERR | POLLNVAL))
        want |= NL_PX_WANT_READ;
    if (revents & (POLLWRNORM | POLLHUP | POLLERR | POLLNVAL))
        want |= NL_PX_WANT_WRITE;
    return want;
}

static long long nl_px_now_ms(void) {
    return (long long)GetTickCount64();
}

int nl_px_wait_fd(intptr_t fd, int want, int timeout_ms) {
    int out = 0;
    int r = nl_px_wait_two(fd, want, -1, 0, timeout_ms, &out, NULL);
    return r > 0 ? out : r;
}

int nl_px_wait_many(nl_px_wait_item* items, size_t n, int timeout_ms) {
    if (!items && n) return -1;

    WSAPOLLFD stack_p[64];
    WSAPOLLFD* pfds = NULL;
    if (n == 0) {
        /* 纯超时休眠：空数组 WSAPoll 在部分 Windows 版本会报参数错误，
         * 改用 Sleep；timeout_ms <= 0 表示不等待 */
        if (timeout_ms > 0) Sleep((DWORD)timeout_ms);
        return 0;
    }

    pfds = (n <= 64) ? stack_p : (WSAPOLLFD*)malloc(n * sizeof(*pfds));
    if (!pfds) return -1;
    for (size_t i = 0; i < n; i++) {
        items[i].ready = 0;
        pfds[i].fd = (SOCKET)items[i].fd;
        pfds[i].events = (short)(((items[i].want & NL_PX_WANT_READ) ? POLLRDNORM : 0) |
                                 ((items[i].want & NL_PX_WANT_WRITE) ? POLLWRNORM : 0));
        pfds[i].revents = 0;
    }
    int rc = WSAPoll(pfds, (ULONG)n, timeout_ms);
    if (rc > 0) {
        for (size_t i = 0; i < n; i++)
            items[i].ready = nl_px_map_revents_win(pfds[i].revents);
    }
    if (pfds != stack_p) free(pfds);
    return rc;
}

int nl_px_wait_two(intptr_t fd1, int want1, intptr_t fd2, int want2,
                   int timeout_ms, int* out1, int* out2) {
    if (out1) *out1 = 0;
    if (out2) *out2 = 0;
    if (fd1 < 0 && fd2 < 0) return 0;

    long long deadline = (timeout_ms >= 0) ? nl_px_now_ms() + timeout_ms : 0;

    WSAPOLLFD pfds[2];
    int n = 0;
    int idx1 = -1, idx2 = -1;
    if (fd1 >= 0) {
        pfds[n].fd = (SOCKET)fd1;
        pfds[n].events = (short)(((want1 & NL_PX_WANT_READ) ? POLLRDNORM : 0) |
                                 ((want1 & NL_PX_WANT_WRITE) ? POLLWRNORM : 0));
        pfds[n].revents = 0;
        idx1 = n++;
    }
    if (fd2 >= 0) {
        pfds[n].fd = (SOCKET)fd2;
        pfds[n].events = (short)(((want2 & NL_PX_WANT_READ) ? POLLRDNORM : 0) |
                                 ((want2 & NL_PX_WANT_WRITE) ? POLLWRNORM : 0));
        pfds[n].revents = 0;
        idx2 = n++;
    }

    int remaining = -1;
    if (timeout_ms >= 0) {
        long long left = deadline - nl_px_now_ms();
        if (left < 0) left = 0;
        remaining = (left > 0x7fffffffLL) ? 0x7fffffff : (int)left;
    }
    int r = WSAPoll(pfds, (ULONG)n, remaining);
    if (r < 0) return -1;
    if (r == 0) return 0;
    int m1 = (idx1 >= 0) ? nl_px_map_revents_win(pfds[idx1].revents) : 0;
    int m2 = (idx2 >= 0) ? nl_px_map_revents_win(pfds[idx2].revents) : 0;
    if (out1) *out1 = m1;
    if (out2) *out2 = m2;
    return (m1 || m2) ? 1 : 0;
}
