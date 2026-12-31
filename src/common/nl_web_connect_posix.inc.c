/* 只尝试配置主机的解析结果。单候选直接移交引擎；多候选仅短等快速拒绝，
 * 例如 localhost 的 IPv6 候选失败后仍能使用 IPv4。 */
static int pr_nb_connect(const char* host, int port, int* out_fd) {
    *out_fd = -1;
    if (!host || !*host || port <= 0 || port > 65535) return -1;
    char service[16];
    snprintf(service, sizeof(service), "%d", port);
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    if (getaddrinfo(host, service, &hints, &res) != 0 || !res) return -1;
    int rc = -1;
    int64_t deadline = pr_pool_now_ms() + 50;
    for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
        int fd = -1;
        int r = pr_nb_connect_addr(ai->ai_addr, ai->ai_addrlen, &fd);
        if (r < 0) continue;
        if (r == 1 && ai->ai_next) {
            int64_t left = deadline - pr_pool_now_ms();
            int ready = left > 0 ? nl_px_wait_fd(fd, NL_PX_WANT_WRITE, (int)left) : 0;
            if (ready != 0) {
                int err = 0;
                socklen_t len = sizeof(err);
                if (ready < 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) || err) {
                    close(fd);
                    continue;
                }
                r = 0;
            }
        }
        *out_fd = fd;
        rc = r;
        break;
    }
    freeaddrinfo(res);
    return rc;
}
