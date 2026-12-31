/*
 * nl_reactor_posix.c - Linux epoll 与 macOS kqueue 后端
 */
#ifndef _GNU_SOURCE   /* c99 严格模式下暴露 pipe2/O_CLOEXEC */
#define _GNU_SOURCE
#endif

#include "nl_reactor_internal.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

#ifdef __APPLE__
#include <sys/event.h>
#else
#include <sys/epoll.h>
#endif

typedef struct reactor_posix_backend {
#ifdef __APPLE__
    int kqfd;
#else
    int epfd;
#endif
    int wake_read;
    int wake_write;
    int max_events;
    void* events;
} reactor_posix_backend_t;

static int set_nonblock(int fd) {
    int f = fcntl(fd, F_GETFL, 0);
    return f >= 0 ? fcntl(fd, F_SETFL, f | O_NONBLOCK) : -1;
}

static uint32_t native_events(uint32_t events) {
    uint32_t out = 0;
#ifdef __APPLE__
    (void)events;
#else
    if (events & NL_REACTOR_READ) out |= EPOLLIN;
    if (events & NL_REACTOR_WRITE) out |= EPOLLOUT;
#endif
    return out;
}

int nl_reactor_backend_init(nl_reactor_t* r) {
    reactor_posix_backend_t* b = (reactor_posix_backend_t*)calloc(1, sizeof(*b));
    if (!b) return -1;
    b->wake_read = b->wake_write = -1;
    b->max_events = 256;
#ifdef __APPLE__
    b->kqfd = kqueue();
    if (b->kqfd < 0) { free(b); return -1; }
    b->events = calloc((size_t)b->max_events, sizeof(struct kevent));
#else
    b->epfd = epoll_create1(EPOLL_CLOEXEC);
    if (b->epfd < 0) { free(b); return -1; }
    b->events = calloc((size_t)b->max_events, sizeof(struct epoll_event));
#endif
    if (!b->events) {
#ifdef __APPLE__
        close(b->kqfd);
#else
        close(b->epfd);
#endif
        free(b);
        return -1;
    }
    int p[2];
    int prc;
#ifdef __linux__
    prc = pipe2(p, O_CLOEXEC);
#else
    prc = pipe(p);
#endif
    if (prc != 0) {
#ifdef __APPLE__
        close(b->kqfd);
#else
        close(b->epfd);
#endif
        free(b->events);
        free(b);
        return -1;
    }
    b->wake_read = p[0];
    b->wake_write = p[1];
    r->backend = b;
    if (set_nonblock(p[0]) != 0 || set_nonblock(p[1]) != 0 ||
        nl_reactor_backend_add(r, (nl_reactor_fd_t)p[0], NL_REACTOR_READ) != 0) {
        nl_reactor_backend_destroy(r);
        return -1;
    }
    return 0;
}

void nl_reactor_backend_destroy(nl_reactor_t* r) {
    reactor_posix_backend_t* b = (reactor_posix_backend_t*)r->backend;
    if (!b) return;
#ifdef __APPLE__
    if (b->kqfd >= 0) close(b->kqfd);
#else
    if (b->epfd >= 0) close(b->epfd);
#endif
    if (b->wake_read >= 0) close(b->wake_read);
    if (b->wake_write >= 0) close(b->wake_write);
    free(b->events);
    free(b);
    r->backend = NULL;
}

int nl_reactor_backend_add(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events) {
    reactor_posix_backend_t* b = (reactor_posix_backend_t*)r->backend;
#ifdef __APPLE__
    struct kevent ev[2];
    int n = 0;
    void* tag = (void*)(uintptr_t)r->generation;
    if (events & NL_REACTOR_READ) {
        EV_SET(&ev[n], (uintptr_t)fd, EVFILT_READ, EV_ADD, 0, 0, tag);
        ++n;
    }
    if (events & NL_REACTOR_WRITE) {
        EV_SET(&ev[n], (uintptr_t)fd, EVFILT_WRITE, EV_ADD, 0, 0, tag);
        ++n;
    }
    return n == 0 ? 0 : kevent(b->kqfd, ev, n, NULL, 0, NULL);
#else
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = native_events(events) | EPOLLRDHUP;
    ev.data.u64 = ((uint64_t)r->generation << 32) | (uint32_t)fd;
    return epoll_ctl(b->epfd, EPOLL_CTL_ADD, (int)fd, &ev);
#endif
}

int nl_reactor_backend_mod(nl_reactor_t* r, nl_reactor_fd_t fd, uint32_t events) {
#ifdef __APPLE__
    (void)nl_reactor_backend_del(r, fd);
    return nl_reactor_backend_add(r, fd, events);
#else
    reactor_posix_backend_t* b = (reactor_posix_backend_t*)r->backend;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = native_events(events) | EPOLLRDHUP;
    ev.data.u64 = ((uint64_t)r->generation << 32) | (uint32_t)fd;
    return epoll_ctl(b->epfd, EPOLL_CTL_MOD, (int)fd, &ev);
#endif
}

int nl_reactor_backend_del(nl_reactor_t* r, nl_reactor_fd_t fd) {
    reactor_posix_backend_t* b = (reactor_posix_backend_t*)r->backend;
#ifdef __APPLE__
    struct kevent ev[2];
    EV_SET(&ev[0], (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    EV_SET(&ev[1], (uintptr_t)fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
    /* 未注册 READ 时也必须尝试摘除 WRITE，否则可写事件会不断唤醒。 */
    int rc = 0;
    for (int i = 0; i < 2; ++i)
        if (kevent(b->kqfd, &ev[i], 1, NULL, 0, NULL) < 0 && errno != ENOENT) rc = -1;
    return rc;
#else
    return epoll_ctl(b->epfd, EPOLL_CTL_DEL, (int)fd, NULL);
#endif
}

int nl_reactor_backend_wait(nl_reactor_t* r, int timeout_ms) {
    reactor_posix_backend_t* b = (reactor_posix_backend_t*)r->backend;
#ifdef __APPLE__
    struct timespec ts;
    struct timespec* pts = NULL;
    if (timeout_ms >= 0) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
        pts = &ts;
    }
    int n = kevent(b->kqfd, NULL, 0, (struct kevent*)b->events,
                   b->max_events, pts);
    if (n < 0) return errno == EINTR ? 0 : -1;
    for (int i = 0; i < n; i++) {
        struct kevent* ev = &((struct kevent*)b->events)[i];
        nl_reactor_fd_t fd = (nl_reactor_fd_t)ev->ident;
        if (fd == b->wake_read) {
            char buf[128];
            while (read(b->wake_read, buf, sizeof(buf)) > 0) { }
            continue;
        }
        uint32_t events = 0;
        if (ev->filter == EVFILT_READ) events |= NL_REACTOR_READ;
        if (ev->filter == EVFILT_WRITE) events |= NL_REACTOR_WRITE;
        if (ev->flags & (EV_ERROR | EV_EOF)) events |= NL_REACTOR_ERROR;
        nl_reactor_dispatch(r, fd, events, (uint32_t)(uintptr_t)ev->udata);
    }
#else
    int n = epoll_wait(b->epfd, (struct epoll_event*)b->events,
                       b->max_events, timeout_ms);
    if (n < 0) return errno == EINTR ? 0 : -1;
    for (int i = 0; i < n; i++) {
        struct epoll_event* ev = &((struct epoll_event*)b->events)[i];
        nl_reactor_fd_t fd = (nl_reactor_fd_t)(uint32_t)ev->data.u64;
        if (fd == b->wake_read) {
            char buf[128];
            while (read(b->wake_read, buf, sizeof(buf)) > 0) { }
            continue;
        }
        uint32_t events = 0;
        if (ev->events & EPOLLIN) events |= NL_REACTOR_READ;
        if (ev->events & EPOLLOUT) events |= NL_REACTOR_WRITE;
        if (ev->events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) events |= NL_REACTOR_ERROR;
        nl_reactor_dispatch(r, fd, events, (uint32_t)(ev->data.u64 >> 32));
    }
#endif
    return 0;
}

void nl_reactor_backend_wakeup(nl_reactor_t* r) {
    reactor_posix_backend_t* b = (reactor_posix_backend_t*)r->backend;
    if (!b || b->wake_write < 0) return;
    char c = 1;
    ssize_t n;
    do { n = write(b->wake_write, &c, 1); } while (n < 0 && errno == EINTR);
}

void nl_reactor_backend_drain_wakeup(nl_reactor_t* r) {
    reactor_posix_backend_t* b = (reactor_posix_backend_t*)r->backend;
    if (!b || b->wake_read < 0) return;
    char buf[128];
    while (read(b->wake_read, buf, sizeof(buf)) > 0) { }
}
