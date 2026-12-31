/*
 * nl_reactor_win32.c - Windows 非阻塞 socket 后端（WSAPoll + 唤醒 socket）
 *
 * 统一 reactor API 与 POSIX 后端一致；IOCP 专用异步接收可在上层直接
 * 通过 post 投递完成事件，不强制把连接状态机绑定到完成端口模型。
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "nl_reactor_internal.h"

#include <stdlib.h>
#include <string.h>
#include <ws2tcpip.h>

#ifndef POLLRDNORM
#define POLLRDNORM 0x0100
#define POLLWRNORM 0x0010
#endif

typedef struct reactor_win_backend {
    SOCKET wake_read;
    SOCKET wake_write;
    WSAPOLLFD* pfds;
    ULONG pfd_cap;
    ULONG used;  /* 包含唤醒 socket 和尚未压缩的空洞，不依赖公共层 watch_count */
    ULONG holes;
    int wsa_started;
} reactor_win_backend_t;

static void close_socket(SOCKET s) {
    if (s != INVALID_SOCKET) closesocket(s);
}

/* 仅在 create 时做一次回环 TCP 握手，得到双向唤醒通道。 */
static int make_wakeup_pair(SOCKET* out_read, SOCKET* out_write) {
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(listener, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR ||
        listen(listener, 1) == SOCKET_ERROR) {
        close_socket(listener);
        return -1;
    }
    socklen_t alen = sizeof(addr);
    if (getsockname(listener, (struct sockaddr*)&addr, &alen) == SOCKET_ERROR) {
        close_socket(listener);
        return -1;
    }
    SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (client == INVALID_SOCKET) {
        close_socket(listener);
        return -1;
    }
    if (connect(client, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        close_socket(client);
        close_socket(listener);
        return -1;
    }
    SOCKET server = accept(listener, NULL, NULL);
    close_socket(listener);
    if (server == INVALID_SOCKET) {
        close_socket(client);
        return -1;
    }
    u_long nb = 1;
    if (ioctlsocket(client, FIONBIO, &nb) || ioctlsocket(server, FIONBIO, &nb)) {
        close_socket(client);
        close_socket(server);
        return -1;
    }
    *out_read = server;
    *out_write = client;
    return 0;
}

int nl_reactor_backend_init(nl_reactor_t* r) {
    reactor_win_backend_t* b = (reactor_win_backend_t*)calloc(1, sizeof(*b));
    if (!b) return -1;
    b->wake_read = b->wake_write = INVALID_SOCKET;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        free(b);
        return -1;
    }
    b->wsa_started = 1;
    if (make_wakeup_pair(&b->wake_read, &b->wake_write) != 0) {
        WSACleanup();
        free(b);
        return -1;
    }
    b->pfd_cap = 256;
    b->pfds = (WSAPOLLFD*)calloc(b->pfd_cap, sizeof(*b->pfds));
    if (!b->pfds) {
        close_socket(b->wake_read);
        close_socket(b->wake_write);
        WSACleanup();
        free(b);
        return -1;
    }
    r->backend = b;
    if (nl_reactor_backend_add(r, (nl_reactor_fd_t)b->wake_read, NL_REACTOR_READ) != 0) {
        nl_reactor_backend_destroy(r);
        return -1;
    }
    return 0;
}

void nl_reactor_backend_destroy(nl_reactor_t* r) {
    reactor_win_backend_t* b = (reactor_win_backend_t*)r->backend;
    if (!b) return;
    close_socket(b->wake_read);
    close_socket(b->wake_write);
    free(b->pfds);
    if (b->wsa_started) WSACleanup();
    free(b);
    r->backend = NULL;
}

static WSAPOLLFD* find_pfd(reactor_win_backend_t* b, nl_reactor_fd_t fd) {
    for (ULONG i = 1; i < b->used; i++)
        if ((nl_reactor_fd_t)b->pfds[i].fd == fd) return &b->pfds[i];
    return NULL;
}

static short poll_events(uint32_t events) {
    return (short)(((events & NL_REACTOR_READ) ? POLLRDNORM : 0) |
                   ((events & NL_REACTOR_WRITE) ? POLLWRNORM : 0));
}

int nl_reactor_backend_add(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events) {
    reactor_win_backend_t* b = (reactor_win_backend_t*)r->backend;
    if ((SOCKET)fd == INVALID_SOCKET || (b->used && (SOCKET)fd == b->wake_read)) return -1;
    WSAPOLLFD* slot = NULL;
    if (b->holes) {
        slot = find_pfd(b, (nl_reactor_fd_t)INVALID_SOCKET);
        if (!slot) return -1;
        --b->holes;
    } else {
        if (b->used == b->pfd_cap) {
            if (b->pfd_cap > UINT32_MAX / 2) return -1;
#if SIZE_MAX <= UINT32_MAX
            if (b->pfd_cap > SIZE_MAX / sizeof(*slot) / 2) return -1;
#endif
            ULONG cap = b->pfd_cap * 2;
            WSAPOLLFD* grown = (WSAPOLLFD*)realloc(b->pfds, cap * sizeof(*grown));
            if (!grown) return -1;
            b->pfds = grown;
            b->pfd_cap = cap;
        }
        slot = &b->pfds[b->used++];
    }
    slot->fd = (SOCKET)fd;
    slot->events = poll_events(events);
    slot->revents = 0; /* 回调中复用槽位也不能继承上一轮的就绪位 */
    return 0;
}

int nl_reactor_backend_mod(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events) {
    reactor_win_backend_t* b = (reactor_win_backend_t*)r->backend;
    WSAPOLLFD* p = find_pfd(b, fd);
    if (!p) return -1;
    p->events = poll_events(events);
    p->revents &= (short)(p->events | POLLERR | POLLHUP | POLLNVAL);
    return 0;
}

int nl_reactor_backend_del(nl_reactor_t* r, nl_reactor_fd_t fd) {
    reactor_win_backend_t* b = (reactor_win_backend_t*)r->backend;
    WSAPOLLFD* p = find_pfd(b, fd);
    if (!p) return -1;
    p->fd = INVALID_SOCKET;
    p->events = p->revents = 0;
    ++b->holes;
    return 0;
}

int nl_reactor_backend_wait(nl_reactor_t* r, int timeout_ms) {
    reactor_win_backend_t* b = (reactor_win_backend_t*)r->backend;
    /* 仅在新一轮等待前压缩，当前派发批次的下标保持稳定。 */
    if (b->holes) {
        ULONG dst = 1;
        for (ULONG i = 1; i < b->used; ++i) {
            if (b->pfds[i].fd == INVALID_SOCKET) continue;
            if (dst != i) b->pfds[dst] = b->pfds[i];
            ++dst;
        }
        b->used = dst;
        b->holes = 0;
    }
    ULONG count = b->used;
    int n = WSAPoll(b->pfds, count, timeout_ms);
    if (n == SOCKET_ERROR) return WSAGetLastError() == WSAEINTR ? 0 : -1;
    for (ULONG i = 0; i < count && n > 0; i++) {
        WSAPOLLFD* p = &b->pfds[i];
        if (!p->revents) continue;
        --n;
        nl_reactor_fd_t fd = (nl_reactor_fd_t)p->fd;
        if (fd == (nl_reactor_fd_t)b->wake_read) {
            char buf[128];
            while (recv(b->wake_read, buf, sizeof(buf), 0) > 0) { }
            continue;
        }
        uint32_t events = 0;
        if (p->revents & (POLLRDNORM | POLLRDBAND)) events |= NL_REACTOR_READ;
        if (p->revents & POLLWRNORM) events |= NL_REACTOR_WRITE;
        if (p->revents & (POLLERR | POLLHUP | POLLNVAL)) events |= NL_REACTOR_ERROR;
        nl_reactor_dispatch(r, fd, events, 0); /* 槽位复用时已清除旧 revents */
    }
    return 0;
}

void nl_reactor_backend_wakeup(nl_reactor_t* r) {
    reactor_win_backend_t* b = (reactor_win_backend_t*)r->backend;
    if (!b || b->wake_write == INVALID_SOCKET) return;
    char c = 1;
    int n;
    do { n = send(b->wake_write, &c, 1, 0); } while (n == SOCKET_ERROR && WSAGetLastError() == WSAEINTR);
}

void nl_reactor_backend_drain_wakeup(nl_reactor_t* r) {
    reactor_win_backend_t* b = (reactor_win_backend_t*)r->backend;
    if (!b || b->wake_read == INVALID_SOCKET) return;
    char buf[128];
    while (recv(b->wake_read, buf, sizeof(buf), 0) > 0) { }
}
