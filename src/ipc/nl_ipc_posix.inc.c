/* POSIX socket IPC：先尝试非阻塞操作。就绪仅表示可以重试，多个消费者
 * 同时醒来时不能假设数据或连接仍然存在。负数无限等待，零只尝试一次。 */
static long long nl_ipc_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int ipc_wait_again(int fd, int want, long long deadline) {
    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return 0;
    if (!deadline) return 0;
    int ms = -1;
    if (deadline > 0) {
        long long remaining = deadline - nl_ipc_now_ms();
        if (remaining <= 0) return 0;
        ms = (int)remaining;
    }
    return nl_px_wait_fd(fd, want, ms) > 0;
}

NL_IPC_API int nl_ipc_accept_timeout(nl_ipc_t* ipc, void** conn, int timeout_ms) {
    if (!ipc || !conn) return -1;
    if (!__atomic_load_n(&ipc->listening, __ATOMIC_ACQUIRE))
        return nl_ipc_connect_timeout(ipc, conn, timeout_ms);
    if (ipc->server_fd < 0) return -1;
    long long deadline = timeout_ms > 0 ? nl_ipc_now_ms() + timeout_ms : timeout_ms;
    int fd;
    do {
        fd = accept(ipc->server_fd, NULL, NULL);
        if (fd >= 0) break;
    } while (ipc_wait_again(ipc->server_fd, NL_PX_WANT_READ, deadline));
    if (fd < 0) return -1;
    /* BSD 可能继承监听端 O_NONBLOCK；普通 API 仍返回阻塞连接。 */
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ((flags & O_NONBLOCK) && fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0)) {
        close(fd);
        return -1;
    }
    nl_ipc_conn_t* c = (nl_ipc_conn_t*)calloc(1, sizeof(*c));
    if (!c) { close(fd); return -1; }
    c->sock_fd = fd;
    *conn = c;
    return 0;
}

NL_IPC_API int nl_ipc_accept(nl_ipc_t* ipc, void** conn) {
    return nl_ipc_accept_timeout(ipc, conn, -1);
}

NL_IPC_API int nl_ipc_send_timeout(void* conn, const void* data, size_t len, int timeout_ms) {
    if (!conn || !data || !len) return -1;
    int fd = ((nl_ipc_conn_t*)conn)->sock_fd;
    long long deadline = timeout_ms > 0 ? nl_ipc_now_ms() + timeout_ms : timeout_ms;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, (const char*)data + sent, len - sent, MSG_DONTWAIT);
        if (n > 0) {
            sent += (size_t)n;
            if (sent < len && deadline >= 0 && (!deadline || nl_ipc_now_ms() >= deadline)) return -1;
        } else if (!n || !ipc_wait_again(fd, NL_PX_WANT_WRITE, deadline)) return -1;
    }
    return 0;
}

NL_IPC_API int nl_ipc_recv_timeout(void* conn, void* buf, size_t len, size_t* out_len, int timeout_ms) {
    if (!conn || !buf || !len) return -1;
    int fd = ((nl_ipc_conn_t*)conn)->sock_fd;
    long long deadline = timeout_ms > 0 ? nl_ipc_now_ms() + timeout_ms : timeout_ms;
    do {
        ssize_t n = recv(fd, buf, len, MSG_DONTWAIT);
        if (n >= 0) {
            if (out_len) *out_len = (size_t)n;
            return 0;
        }
    } while (ipc_wait_again(fd, NL_PX_WANT_READ, deadline));
    return -1;
}

NL_IPC_API int nl_ipc_recv(void* conn, void* buf, size_t len, size_t* out_len) {
    return nl_ipc_recv_timeout(conn, buf, len, out_len, -1);
}
