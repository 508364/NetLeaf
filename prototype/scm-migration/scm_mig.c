/* SCM_RIGHTS 跨进程连接迁移原型（机制验证，非产品代码）
 * 父进程 A：echo 服务，accept 连接并处理若干轮
 * 子进程 B：通过 socketpair 接收 A 传来的连接 fd + 状态 blob，接管继续 echo
 * 验证点：1) A close 后连接不断（B 持有）2) B 能继续读写 3) 状态随 fd 同包到达 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <signal.h>
#include <time.h>

#define PORT 19801

/* ---- A 侧：传 fd + 状态 ---- */
static int send_fd_state(int channel, int fd, const char* state) {
    struct msghdr msg;
    struct iovec iov;
    char cbuf[CMSG_SPACE(sizeof(int))];
    memset(&msg, 0, sizeof(msg));
    iov.iov_base = (void*)state;
    iov.iov_len = strlen(state) + 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
    if (sendmsg(channel, &msg, 0) < 0) { perror("sendmsg"); return -1; }
    return 0;
}

/* ---- B 侧：收 fd + 状态 ---- */
static int recv_fd_state(int channel, int* fd_out, char* state, size_t state_cap) {
    struct msghdr msg;
    struct iovec iov;
    char cbuf[CMSG_SPACE(sizeof(int))];
    memset(&msg, 0, sizeof(msg));
    iov.iov_base = state;
    iov.iov_len = state_cap - 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    ssize_t n = recvmsg(channel, &msg, 0);
    if (n <= 0) { perror("recvmsg"); return -1; }
    state[n < (ssize_t)state_cap ? n : (ssize_t)state_cap - 1] = '\0';
    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    if (!cmsg || cmsg->cmsg_type != SCM_RIGHTS) { fprintf(stderr, "no cmsg\n"); return -1; }
    memcpy(fd_out, CMSG_DATA(cmsg), sizeof(int));
    return 0;
}

static int set_nb(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    int sp[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) < 0) { perror("socketpair"); return 1; }

    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }

    if (pid == 0) {
        /* ===== B 进程：等 A 传 fd，epoll 接管 ===== */
        close(sp[0]);
        printf("[B] waiting for fd...\n"); fflush(stdout);
        int n_mig = 0;
        /* 第一轮：接收 A 主动传来的迁移 fd（每连接一条消息） */
        int epfd = epoll_create1(0);
        struct pollfd pctl = { .fd = sp[1], .events = POLLIN };
        char buf[4096];
        /* 先收 2 个迁移 fd（原型固定 2 连接） */
        for (int i = 0; i < 2; i++) {
            int cfd = -1;
            if (recv_fd_state(sp[1], &cfd, buf, sizeof(buf)) < 0) return 1;
            printf("[B] received fd=%d state=\"%s\"\n", cfd, buf); fflush(stdout);
            struct epoll_event ev = { .events = EPOLLIN, .data.fd = cfd };
            epoll_ctl(epfd, EPOLL_CTL_ADD, cfd, &ev);
            n_mig++;
        }
        /* 接管：echo 循环 3 秒 */
        int64_t t_end = time(NULL) + 3;
        int handled = 0;
        while (time(NULL) < t_end) {
            struct epoll_event evs[16];
            int n = epoll_wait(epfd, evs, 16, 200);
            for (int i = 0; i < n; i++) {
                ssize_t r = recv(evs[i].data.fd, buf, sizeof(buf), 0);
                if (r > 0) {
                    send(evs[i].data.fd, buf, (size_t)r, MSG_NOSIGNAL);
                    handled++;
                } else if (r == 0) {
                    close(evs[i].data.fd);
                    epoll_ctl(epfd, EPOLL_CTL_DEL, evs[i].data.fd, NULL);
                }
            }
        }
        printf("[B] done: migrated=%d handled_after_migration=%d\n", n_mig, handled);
        fflush(stdout);
        return 0;
    }

    /* ===== A 进程：echo 服务，处理 2 轮后迁移 ===== */
    close(sp[1]);
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_port = htons(PORT); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(lfd, (struct sockaddr*)&a, sizeof(a)) < 0 || listen(lfd, 8) < 0) { perror("bind/listen"); return 1; }
    printf("[A] listening on %d\n", PORT); fflush(stdout);

    int cfd[2];
    for (int i = 0; i < 2; i++) {
        cfd[i] = accept(lfd, NULL, NULL);
        set_nb(cfd[i]);
        int nd = 1;
        setsockopt(cfd[i], IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
    }
    /* 第一阶段：A 正常 echo 0.5s（覆盖客户端的 ping），随后迁移 */
    int a_handled = 0;
    char buf[4096];
    int64_t t_phase1 = time(NULL) + 1;
    while (time(NULL) < t_phase1) {
        for (int i = 0; i < 2; i++) {
            ssize_t r = recv(cfd[i], buf, sizeof(buf), 0);
            if (r > 0) { send(cfd[i], buf, (size_t)r, MSG_NOSIGNAL); a_handled++; }
        }
        usleep(10000);
    }
    printf("[A] phase1 handled=%d, migrating fds...\n", a_handled); fflush(stdout);
    /* 迁移：fd + 状态 blob 同包发给 B，A 关闭自己的 fd */
    for (int i = 0; i < 2; i++) {
        char state[64];
        snprintf(state, sizeof(state), "conn[%d] seq=42 slot=%d", i, i);
        if (send_fd_state(sp[0], cfd[i], state) < 0) return 1;
        close(cfd[i]);          /* A 释放——socket 不死，B 已持有 */
        printf("[A] sent fd[%d] and closed\n", i); fflush(stdout);
    }
    close(sp[0]);
    close(lfd);
    printf("[A] phase1 done, exiting (B takes over)\n"); fflush(stdout);
    return 0;
}
