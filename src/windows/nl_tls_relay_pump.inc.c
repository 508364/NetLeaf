/* Windows HTTP/1.1 TLS 中继，调用方持 pr_loop_cs，双端均非阻塞。
 * 复用 pr_remain 作为下游偏移，pr_up_pend_len 表示剩余长度。
 * 不提交引用槽内缓冲的 OVERLAPPED 写；每次只按实际发送量推进。 */
static int pr_tls_relay_step_win(nl_web_server_t* s, int idx) {
    nl_px_tls_api api;
    void* conn = s->pr_tls_nb[idx];
    SOCKET cfd = s->pr_fd_client[idx], ufd = s->pr_fd_upstream[idx];
    if (!conn || cfd == INVALID_SOCKET || !ufd || ufd == INVALID_SOCKET ||
        !nl_px_tls_contract_get(&api) || !api.conn_read || !api.conn_write) goto fail;
    int progressed = 0;
    int* off = &s->pr_tls_pend_off[idx];
    int* len = &s->pr_tls_pend_len[idx];
    int* pending = &s->pr_up_pend_len[idx];
    int* sent = &s->pr_remain[idx];
    char* pb = pr_tls_relay_pend_win(s, idx);
    if (!pb) goto fail;
    if (!s->pr_up_pend[idx]) {
        s->pr_up_pend[idx] = (char*)malloc(PR_PROXY_BUF_SZ);
        if (!s->pr_up_pend[idx]) goto fail;
    }
    char* out = s->pr_up_pend[idx];
    /* 每轮至多读取一个客户端块；TLS WANT 后用完全相同的指针和长度重试。 */
    for (int pass = 0; pass < 2; ++pass) {
        while (*off < *len) {
            int n = api.conn_write(conn, pb + *off, *len - *off);
            if (n < 0 || n > *len - *off) goto fail;
            if (!n) goto retry;
            *off += n;
            progressed = 1;
        }
        *off = *len = 0;
        if (pass) goto retry; /* 客户端刚提供了数据，下一轮继续读取后续上传块 */
        /* 限制持锁工作量。排空上一块前不能再次 conn_read。 */
        for (int blocks = 0; ; ) {
            if (*pending) {
                int n = send(cfd, out + *sent, *pending, 0);
                if (n == SOCKET_ERROR) {
                    int err = WSAGetLastError();
                    if (err == WSAEWOULDBLOCK || err == WSAEINTR) goto retry;
                    goto fail;
                }
                if (n <= 0 || n > *pending) goto fail;
                *pending -= n;
                *sent += n;
                progressed = 1;
                if (*pending) goto retry;
                *sent = 0;
            }
            if (blocks++ == 4) goto retry;
            int n = api.conn_read(conn, out, PR_PROXY_BUF_SZ);
            if (n < 0 || n > PR_PROXY_BUF_SZ) goto fail;
            if (!n) {
                char byte;
                int peek = recv(ufd, &byte, 1, MSG_PEEK);
                if (!peek) goto fail;
                if (peek < 0) {
                    int err = WSAGetLastError();
                    if (err != WSAEWOULDBLOCK && err != WSAEINTR) goto fail;
                }
                break;
            }
            *pending = n;
            progressed = 1;
        }
        /* 客户端探针在途时不能并发 recv 同一 socket；等探针完成回调再消费。 */
        if (s->pr_tls_probe_cli_active && s->pr_tls_probe_cli_active[idx]) break;
        int got = recv(cfd, pb, NL_TLS_RELAY_BUF_WIN, 0);
        if (got == 0) goto fail;
        if (got < 0) {
            int err = WSAGetLastError();
            if (err != WSAEWOULDBLOCK && err != WSAEINTR) goto fail;
            break;
        }
        *len = got;
        progressed = 1;
    }
    if (progressed) s->pr_last_active_ms[idx] = pr_pool_now_ms();
    pr_tls_set_want(s, idx, 1);
    /* 客户端探针先挂；上游探针提交失败可能同步回收槽位，之后不再访问槽数据。 */
    pr_tls_relay_probe_cli_win(s, idx);
    pr_tls_relay_probe_win(s, idx);
    return 0;
retry:
    if (progressed) s->pr_last_active_ms[idx] = pr_pool_now_ms();
    pr_tls_set_want(s, idx, 2);
    return 0;
fail:
    pr_tls_relay_close_win(s, idx);
    return 1;
}
