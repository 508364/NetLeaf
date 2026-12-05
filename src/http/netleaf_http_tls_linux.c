#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/types.h>
#include <pthread.h>

/*
 * Linux 平台 HTTPS（TLS）适配层。
 *
 * 设计（第207轮去重后）：纯逻辑段（客户端收发/请求、TLS 后端宏、
 * H1/H2 会话、连接处理体、注册器、短名转发）已抽到
 * src/http/netleaf_http_tls_common.inc.c（文本 include，三平台共用），
 * 本文件只保留平台专属部分：
 *   - 系统 include 与平台宏（句柄/线程/锁/send/recv/strdup）
 *   - 连接线程入口（pthread 签名）与 accept 循环
 *   - nlh_tls_server_create / start / stop（socket 与线程生命周期）
 *
 * CMake 层：netleaf_https 目标仅编译本文件，链接 netleaf_tls3/tls2。
 */

/* TLS 后端别名（NL_HTTPS_USE_TLS3 切换 tls3 / tls2） */
#include "http/nl_http_tls_backend.h"

/* 平台句柄/线程/锁宏：须在 include internal.h 前定义（同 netleaf_http_linux.c） */
#define NL_HTTPS_SOCK     int
#define NL_HTTPS_CLOSOBJ(s) close(s)
#define NL_HTTPS_INVALID  (-1)
#define NL_HTTPS_SOCK_VALID(s) ((s) >= 0)
#define NL_HTTP_THREAD    pthread_t
#define NL_HTTP_MUTEX     pthread_mutex_t
#define NL_HTTP_MUTEX_INIT(m)    pthread_mutex_init(m, NULL)
#define NL_HTTP_MUTEX_DESTROY(m) pthread_mutex_destroy(m)
#define NL_HTTP_MUTEX_LOCK(m)    pthread_mutex_lock(m)
#define NL_HTTP_MUTEX_UNLOCK(m)  pthread_mutex_unlock(m)

/* 收发/句柄/字符串宏（供公共实现抹平平台差异） */
#define NL_HTTPS_TO_INT(s)       (s)                 /* TLS 底层用 int 句柄，POSIX 本就是 int */
#define NL_HTTPS_STRDUP(s)       strdup(s)
#define NL_HTTPS_SEND(s, b, l)   ((int)send((s), (b), (l), 0))
#define NL_HTTPS_RECV(s, b, l)   ((int)recv((s), (b), (l), 0))

/* 内部库源码构建：调用原长名实现体不产生 deprecated 告警 */
#define NL_HTTP_INTERNAL_BUILD
#include "netleaf_http.h"
#include "http/netleaf_http_internal.h"
/* 第206轮 WSS：101 构造与帧解析/构造的公共纯逻辑（internal 符号，
 * 本目标 CMake 自编一份 nl_ws_frame.c，不经 core 导出） */
#include "common/nl_ws_frame.h"
#include "http/nl_http_tls_ws.h"

/* 平台无关实现（三平台共用文本 include） */
#include "http/netleaf_http_tls_common.inc.c"

/* ---- 连接线程入口（pthread 签名；处理体在公共文件） ---- */
static void* nlh_tls_conn_thread(void* arg) {
    (void)nl_log_set_source_ext("https");   /* 本线程日志行首输出 [https] */
    nlh_tls_conn_args_t* args = (nlh_tls_conn_args_t*)arg;
    NL_HTTPS_SOCK sock = args->sock;
    nlh_tls_server_t* srv = args->srv;
    free(args);

    nlh_tls_conn_process(srv, sock);
    return NULL;
}

static void* nlh_tls_server_thread(void* arg) {
    (void)nl_log_set_source_ext("https");   /* 本线程日志行首输出 [https] */
    nlh_tls_server_t* srv = (nlh_tls_server_t*)arg;

    while (srv->running) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_sock = accept(srv->fd, (struct sockaddr*)&client_addr, &client_len);
        if (client_sock < 0) {
            /* stop() 用 shutdown() 唤醒本线程后 accept 返回错误；
             * 未在停止中则视为瞬时错误(EINTR 等)，继续等待 */
            if (!srv->running) break;
            continue;
        }
        /* H2 需要：新连接禁用 Nagle，否则小帧/响应头会被 TCP缓冲 40ms 拖慢 */
        int _nd = 1;
        setsockopt(client_sock, IPPROTO_TCP, TCP_NODELAY, &_nd, sizeof(_nd));
        nlh_tls_conn_args_t* args = malloc(sizeof(nlh_tls_conn_args_t));
        if (!args) { close(client_sock); continue; }
        args->sock = client_sock;
        args->srv = srv;
        pthread_t th;
        if (pthread_create(&th, NULL, nlh_tls_conn_thread, args) != 0) {
            free(args);
            close(client_sock);
        } else {
            pthread_detach(th);
        }
    }
    return NULL;
}

nlh_tls_server_t* nlh_tls_server_create(int port, const nl_http_tls_server_cfg_t* cfg) {
    if (!NL_HTTPS_TLS_is_available()) return NULL;
    if (!cfg || !cfg->cert_file || !cfg->key_file) return NULL;

    nlh_tls_server_t* srv = calloc(1, sizeof(nlh_tls_server_t));
    if (!srv) return NULL;

    srv->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (srv->fd < 0) { free(srv); return NULL; }

    int opt = 1;
    setsockopt(srv->fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)port);

    if (bind(srv->fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(srv->fd); free(srv); return NULL;
    }
    if (listen(srv->fd, SOMAXCONN) < 0) {
        close(srv->fd); free(srv); return NULL;
    }

    srv->port = port;
    srv->enable_http2 = 1;
    srv->cert_file = strdup(cfg->cert_file);
    srv->key_file  = strdup(cfg->key_file);
    srv->key_pass  = cfg->key_pass ? strdup(cfg->key_pass) : NULL;
    srv->client_auth = cfg->client_auth;
    if (!srv->cert_file || !srv->key_file) {
        nlh_tls_server_destroy(srv);
        return NULL;
    }
    return srv;
}

int nlh_tls_server_start(nlh_tls_server_t* srv) {
    if (!srv || srv->running) return -1;
    srv->running = 1;
    if (pthread_create(&srv->thread, NULL, nlh_tls_server_thread, srv) != 0) {
        srv->running = 0;
        return -1;
    }
    return 0;
}

void nlh_tls_server_stop(nlh_tls_server_t* srv) {
    if (!srv || !srv->running) return;
    srv->running = 0;
    /* POSIX 上 close() 不会唤醒阻塞中的 accept()（曾致 pthread_join 永久
     * 阻塞）；shutdown(SHUT_RDWR) 会让 accept 立即返回错误，之后再 close
     * 回收描述符 */
    shutdown(srv->fd, SHUT_RDWR);
    pthread_join(srv->thread, NULL);
    close(srv->fd);
    srv->fd = -1;
}
