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

static WSAPOLLFD* find_pfd(reactor_win_backend_t* b, nl_reactor_fd_t fd, ULONG count) {
    for (ULONG i = 0; i < count; i++)
        if ((nl_reactor_fd_t)b->pfds[i].fd == fd) return &b->pfds[i];
    return NULL;
}

static int ensure_pfds(reactor_win_backend_t* b, size_t count) {
    if ((ULONG)count <= b->pfd_cap) return 0;
    ULONG ncap = b->pfd_cap ? b->pfd_cap : 256;
    while ((ULONG)count > ncap) ncap *= 2;
    WSAPOLLFD* p = (WSAPOLLFD*)realloc(b->pfds, ncap * sizeof(*p));
    if (!p) return -1;
    b->pfds = p;
    b->pfd_cap = ncap;
    return 0;
}

int nl_reactor_backend_add(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events) {
    reactor_win_backend_t* b = (reactor_win_backend_t*)r->backend;
    if (ensure_pfds(b, r->watch_count + 2) != 0) return -1;
    for (size_t i = 0; i < r->watch_count + 1; i++) {
        if (b->pfds[i].fd == 0) {
            b->pfds[i].fd = (SOCKET)fd;
            b->pfds[i].events = 0;
            if (events & NL_REACTOR_READ) b->pfds[i].events |= POLLRDNORM;
            if (events & NL_REACTOR_WRITE) b->pfds[i].events |= POLLWRNORM;
            return 0;
        }
    }
    return -1;
}

int nl_reactor_backend_mod(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events) {
    reactor_win_backend_t* b = (reactor_win_backend_t*)r->backend;
    WSAPOLLFD* p = find_pfd(b, fd, (ULONG)r->watch_count + 1);
    if (!p) return -1;
    p->events = 0;
    if (events & NL_REACTOR_READ) p->events |= POLLRDNORM;
    if (events & NL_REACTOR_WRITE) p->events |= POLLWRNORM;
    return 0;
}

int nl_reactor_backend_del(nl_reactor_t* r, nl_reactor_fd_t fd) {
    reactor_win_backend_t* b = (reactor_win_backend_t*)r->backend;
    for (size_t i = 0; i < r->watch_count + 1; i++) {
        if ((nl_reactor_fd_t)b->pfds[i].fd == fd) {
            b->pfds[i].fd = 0;
            b->pfds[i].events = 0;
            return 0;
        }
    }
    return -1;
}

int nl_reactor_backend_wait(nl_reactor_t* r, int timeout_ms) {
    reactor_win_backend_t* b = (reactor_win_backend_t*)r->backend;
    ULONG count = 0;
    for (size_t i = 0; i < r->watch_count + 1; i++) {
        if (b->pfds[i].fd != 0) {
            if (count != i) b->pfds[count] = b->pfds[i];
            count++;
        }
    }
    int n = WSAPoll(b->pfds, count, timeout_ms);
    if (n == SOCKET_ERROR) return WSAGetLastError() == WSAEINTR ? 0 : -1;
    for (ULONG i = 0; i < count; i++) {
        WSAPOLLFD* p = &b->pfds[i];
        if (!p->revents) continue;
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
        nl_reactor_dispatch(r, fd, events);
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
