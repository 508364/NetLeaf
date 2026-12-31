/* Linux/macOS Web 引擎共用，平台提供 pr_posix_engine_t 与 pr_dns_job_t。
 * 管道读端始终由引擎持有。控制线程只在 engine_lock 内写，关闭也用同一把锁；
 * 不允许在持锁时等待尚未退出的引擎线程。 */
static void pr_wake_open(pr_posix_engine_t* eng) {
    int fds[2];
    __atomic_store_n(&eng->wake_pipe[0], -1, __ATOMIC_RELAXED);
    __atomic_store_n(&eng->wake_pipe[1], -1, __ATOMIC_RELEASE);
    if (pipe(fds) < 0) goto fail;
    for (int i = 0; i < 2; ++i) {
        int fl = fcntl(fds[i], F_GETFL, 0);
        if (fl < 0 || fcntl(fds[i], F_SETFL, fl | O_NONBLOCK) < 0) {
            int err = errno;
            close(fds[0]); close(fds[1]);
            errno = err;
            goto fail;
        }
    }
    __atomic_store_n(&eng->wake_pipe[0], fds[0], __ATOMIC_RELEASE);
    __atomic_store_n(&eng->wake_pipe[1], fds[1], __ATOMIC_RELEASE);
    return;
fail:
    nl_log(NL_LOG_WARN, "Web: engine %d wake pipe unavailable (errno=%d)", eng->idx, errno);
}

static void pr_wake_locked(pr_posix_engine_t* eng) {
    int fd = __atomic_load_n(&eng->wake_pipe[1], __ATOMIC_ACQUIRE);
    if (fd <= 0) return; /* calloc 的空槽或初始化尚未完成 */
    char byte = 1;
    ssize_t n;
    do { n = write(fd, &byte, 1); } while (n < 0 && errno == EINTR);
    /* EAGAIN 表示已有唤醒待消费。 */
}

static void pr_wake_all(nl_web_server_t* s) {
    if (!s->engines || !s->engine_threads) return;
    pthread_mutex_lock(&s->engine_lock);
    for (int i = 0; i < s->engine_count; ++i)
        if (s->engine_threads[i]) pr_wake_locked(&s->engines[i]);
    pthread_mutex_unlock(&s->engine_lock);
}

static void pr_dns_and_wake_close(pr_posix_engine_t* eng) {
    if (eng->pr_dns_mu_init) {
        pthread_mutex_lock(&eng->pr_dns_mu);
        eng->pr_dns_stop = 1;
        pthread_cond_broadcast(&eng->pr_dns_cv);
        pthread_mutex_unlock(&eng->pr_dns_mu);
        if (eng->pr_dns_thr_started) pthread_join(eng->pr_dns_thr, NULL);
        eng->pr_dns_thr_started = 0;
        /* owner 已退出事件循环，解析线程也已 join，不再有队列生产者。 */
        pr_dns_job_t* lists[] = {eng->pr_dns_q_head, eng->pr_dns_done_head};
        for (int i = 0; i < 2; ++i) {
            pr_dns_job_t* job = lists[i];
            while (job) {
                pr_dns_job_t* next = job->next;
                if (job->fd >= 0) close(job->fd);
                free(job);
                job = next;
            }
        }
        eng->pr_dns_q_head = eng->pr_dns_q_tail = NULL;
        eng->pr_dns_done_head = eng->pr_dns_done_tail = NULL;
        pthread_cond_destroy(&eng->pr_dns_cv);
        pthread_mutex_destroy(&eng->pr_dns_mu);
        eng->pr_dns_mu_init = 0;
    }
    pthread_mutex_lock(&eng->server->engine_lock);
    for (int i = 1; i >= 0; --i) {
        int fd = __atomic_exchange_n(&eng->wake_pipe[i], -1, __ATOMIC_ACQ_REL);
        if (fd >= 0) close(fd);
    }
    pthread_mutex_unlock(&eng->server->engine_lock);
}
