/*
 * Linux legacy/worker access-log connection ownership regression test.
 *
 * Covers: sequential requests on one keep-alive connection, accepted fd
 * reuse after close, and multiple workers consuming interleaved connections.
 * Every unique path must produce exactly one access line with its own exact
 * response byte count and client source port.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "netleaf.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define MAX_EXPECTED 256
#define WORKER_CLIENTS 16
#define REQUESTS_PER_CLIENT 8

typedef struct {
    char line[2300];
} expected_log_t;

static expected_log_t g_expected[MAX_EXPECTED];
static int g_expected_count;
static int g_failures;
static pthread_mutex_t g_expected_lock = PTHREAD_MUTEX_INITIALIZER;

static void check(int cond, const char* msg) {
    if (cond) {
        printf("  [PASS] %s\n", msg);
    } else {
        printf("  [FAIL] %s\n", msg);
        g_failures++;
    }
}

static void response_handler(const char* path, nl_http_method_t method,
                             const char* body, size_t body_size,
                             char** response, size_t* response_len,
                             void* userdata) {
    (void)method;
    (void)body;
    (void)body_size;
    (void)userdata;
    size_t path_len = strlen(path);
    const char* head_fmt =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: %zu\r\n"
        "Connection: keep-alive\r\n\r\n";
    int head_len = snprintf(NULL, 0, head_fmt, path_len);
    if (head_len < 0) {
        *response = NULL;
        *response_len = 0;
        return;
    }
    *response_len = (size_t)head_len + path_len;
    *response = (char*)malloc(*response_len + 1);
    if (!*response) {
        *response_len = 0;
        return;
    }
    snprintf(*response, *response_len + 1, head_fmt, path_len);
    memcpy(*response + head_len, path, path_len);
    (*response)[*response_len] = '\0';
}

static int write_all(int fd, const char* buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int read_response(int fd, char* out, size_t cap, size_t* response_len) {
    size_t used = 0;
    size_t body_len = 0;
    for (;;) {
        if (used + 1 >= cap) return -1;
        ssize_t n = recv(fd, out + used, 1, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n != 1) return -1;
        used++;
        out[used] = '\0';
        if (used >= 4 && memcmp(out + used - 4, "\r\n\r\n", 4) == 0) break;
    }
    const char* cl = strstr(out, "Content-Length: ");
    if (!cl || sscanf(cl, "Content-Length: %zu", &body_len) != 1) return -1;
    while (used < cap - 1) {
        const char* body = strstr(out, "\r\n\r\n");
        if (body && used - (size_t)(body + 4 - out) == body_len) break;
        ssize_t n = recv(fd, out + used, cap - 1 - used, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        used += (size_t)n;
        out[used] = '\0';
    }
    *response_len = used;
    return 0;
}

static int connect_client(int port, unsigned* source_port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(0x7f000001);
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    socklen_t len = sizeof(addr);
    if (getsockname(fd, (struct sockaddr*)&addr, &len) != 0) {
        close(fd);
        return -1;
    }
    *source_port = (unsigned)ntohs(addr.sin_port);
    return fd;
}

static int one_request(int fd, const char* path, unsigned source_port,
                       int close_after) {
    char req[1024];
    char resp[4096];
    int req_len = snprintf(req, sizeof(req),
                           "GET %s HTTP/1.1\r\nHost: localhost\r\n%s\r\n",
                           path, close_after ? "Connection: close\r\n" : "");
    size_t response_len = 0;
    if (req_len <= 0 || (size_t)req_len >= sizeof(req) ||
        write_all(fd, req, (size_t)req_len) != 0 ||
        read_response(fd, resp, sizeof(resp), &response_len) != 0) {
        return -1;
    }
    const char* body = strstr(resp, "\r\n\r\n");
    if (!body || strncmp(resp, "HTTP/1.1 200 ", 13) != 0 ||
        strcmp(body + 4, path) != 0) {
        return -1;
    }
    pthread_mutex_lock(&g_expected_lock);
    if (g_expected_count >= MAX_EXPECTED) {
        pthread_mutex_unlock(&g_expected_lock);
        return -1;
    }
    expected_log_t* e = &g_expected[g_expected_count++];
    snprintf(e->line, sizeof(e->line), "GET %s -> 200, %zuB <- 127.0.0.1:%u",
             path, response_len, source_port);
    pthread_mutex_unlock(&g_expected_lock);
    return 0;
}

static nl_server_t* start_server(int port, int workers) {
    nl_server_t* server = nl_server_create(NL_PROTO_HTTP, port);
    if (!server) return NULL;
    nl_server_set_handler(server, response_handler, NULL);
    if (workers) {
        nl_server_set_concurrency(server, workers);
        if (nl_server_start_workers(server) != NL_OK) {
            nl_server_destroy(server);
            return NULL;
        }
    }
    if (nl_server_start(server) != NL_OK) {
        nl_server_destroy(server);
        return NULL;
    }
    return server;
}

static char* read_log_file(const char* path) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (size < 0) {
        fclose(fp);
        return NULL;
    }
    char* text = (char*)calloc((size_t)size + 1, 1);
    if (text && fread(text, 1, (size_t)size, fp) != (size_t)size) {
        free(text);
        text = NULL;
    }
    fclose(fp);
    return text;
}

static int line_occurrences(const char* text, const char* expected) {
    int count = 0;
    size_t len = strlen(expected);
    const char* p = text;
    while ((p = strstr(p, expected)) != NULL) {
        if ((p == text || p[-1] == ' ') &&
            (p[len] == '\n' || p[len] == '\0')) {
            count++;
        }
        p += len;
    }
    return count;
}

static void verify_logs(const char* path, int before, const char* label) {
    nl_log_flush();
    nl_log_close_file();
    char* text = read_log_file(path);
    check(text != NULL, label);
    if (!text) return;
    int mismatches = 0;
    int access_lines = 0;
    for (int i = before; i < g_expected_count; i++) {
        if (line_occurrences(text, g_expected[i].line) != 1) {
            fprintf(stderr, "missing or duplicated access log: %s\n",
                    g_expected[i].line);
            mismatches++;
        }
    }
    const char* p = text;
    while ((p = strstr(p, " -> 200, ")) != NULL) {
        access_lines++;
        p += 9;
    }
    check(mismatches == 0,
          "each path, response length and source port matches once");
    check(access_lines == g_expected_count - before,
          "no duplicated, stale or cross-connection access lines");
    free(text);
}

static void test_keepalive(int port, const char* log_path) {
    printf("\n-- same keep-alive connection --\n");
    remove(log_path);
    nl_log_set_level(NL_LOG_INFO);
    nl_log_set_callback(NULL, NULL);
    check(nl_log_set_file(log_path, 0, 0) == NL_OK, "open keep-alive log sink");
    nl_server_t* server = start_server(port, 0);
    check(server != NULL, "start legacy server");
    if (!server) return;
    unsigned source_port = 0;
    int fd = connect_client(port, &source_port);
    check(fd >= 0, "connect keep-alive client");
    int before = g_expected_count;
    int ok = fd >= 0;
    for (int i = 0; ok && i < 20; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/ka/%02d", i);
        ok = one_request(fd, path, source_port, 0) == 0;
    }
    check(ok && g_expected_count - before == 20,
          "20 sequential responses stay on the same connection");
    if (fd >= 0) close(fd);
    usleep(20000);
    nl_server_stop(server);
    nl_server_destroy(server);
    verify_logs(log_path, before, "read keep-alive access log");
}

static void test_fd_reuse(int port, const char* log_path) {
    printf("\n-- closed fd reuse --\n");
    remove(log_path);
    check(nl_log_set_file(log_path, 0, 0) == NL_OK, "open fd-reuse log sink");
    nl_server_t* server = start_server(port, 0);
    check(server != NULL, "restart legacy server");
    if (!server) return;
    int before = g_expected_count;
    int ok = 1;
    for (int i = 0; i < 40; i++) {
        unsigned source_port = 0;
        int fd = connect_client(port, &source_port);
        char path[64];
        snprintf(path, sizeof(path), "/fd/%02d", i);
        if (fd < 0 || one_request(fd, path, source_port, 1) != 0) {
            ok = 0;
            if (fd >= 0) close(fd);
            break;
        }
        close(fd);
    }
    check(ok && g_expected_count - before == 40,
          "40 short connections complete while accepted fds are recycled");
    usleep(20000);
    nl_server_stop(server);
    nl_server_destroy(server);
    verify_logs(log_path, before, "read fd-reuse access log");
}

typedef struct {
    int port;
    int id;
    int ok;
} worker_client_t;

static void* worker_client(void* arg) {
    worker_client_t* c = (worker_client_t*)arg;
    unsigned source_port = 0;
    int fd = connect_client(c->port, &source_port);
    if (fd < 0) return NULL;
    c->ok = 1;
    for (int i = 0; i < REQUESTS_PER_CLIENT; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/worker/%02d/%02d", c->id, i);
        if (one_request(fd, path, source_port, 0) != 0) {
            c->ok = 0;
            break;
        }
    }
    close(fd);
    return NULL;
}

static void test_worker_interleave(int port, const char* log_path) {
    printf("\n-- worker queue interleaving --\n");
    remove(log_path);
    check(nl_log_set_file(log_path, 0, 0) == NL_OK, "open worker log sink");
    nl_server_t* server = start_server(port, 4);
    check(server != NULL, "start four-worker server");
    if (!server) return;
    int before = g_expected_count;
    worker_client_t clients[WORKER_CLIENTS];
    pthread_t threads[WORKER_CLIENTS];
    int started = 0;
    memset(clients, 0, sizeof(clients));
    for (int i = 0; i < WORKER_CLIENTS; i++) {
        clients[i].port = port;
        clients[i].id = i;
        if (pthread_create(&threads[i], NULL, worker_client, &clients[i]) == 0)
            started++;
    }
    int ok = (started == WORKER_CLIENTS);
    for (int i = 0; i < started; i++) {
        pthread_join(threads[i], NULL);
        if (!clients[i].ok) ok = 0;
    }
    check(ok && g_expected_count - before == WORKER_CLIENTS * REQUESTS_PER_CLIENT,
          "16 clients x 8 requests complete across four workers");
    usleep(20000);
    nl_server_stop(server);
    nl_server_destroy(server);
    verify_logs(log_path, before, "read worker access log");
}

int main(void) {
    const char* log_path = "test_legacy_access_log.out";
    remove(log_path);
    printf("=== LegacyAccessLogIsolationTest ===\n");
    test_keepalive(19170, log_path);
    test_fd_reuse(19171, log_path);
    test_worker_interleave(19172, log_path);
    nl_log_close_file();
    remove(log_path);
    printf("\n=== %s (%d failure(s), %d access lines checked) ===\n",
           g_failures ? "FAILED" : "ALL PASS", g_failures, g_expected_count);
    return g_failures ? 1 : 0;
}
