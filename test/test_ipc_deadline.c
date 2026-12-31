#define _POSIX_C_SOURCE 200809L
#include "netleaf_ipc.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL at %d: %s\n",__LINE__,#x); return 1; } } while (0)
typedef struct {
    nl_ipc_t* listener;
    void* conn;
    int limit, rc;
    char byte;
    size_t size;
} request;

static void* consume(void* arg) {
    request* r = arg;
    if (!r->listener) r->rc = nl_ipc_recv_timeout(r->conn, &r->byte, 1, &r->size, r->limit);
    else if (r->limit < 0) r->rc = nl_ipc_accept(r->listener, &r->conn);
    else r->rc = nl_ipc_accept_timeout(r->listener, &r->conn, r->limit);
    return NULL;
}

int main(void) {
    char path[96];
#ifdef __APPLE__
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {0};
    socklen_t len = sizeof(addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(fd >= 0 && !bind(fd, (void*)&addr, len) && !getsockname(fd, (void*)&addr, &len));
    snprintf(path, sizeof(path), "127.0.0.1:%d", ntohs(addr.sin_port));
    close(fd);
#else
    char dir[] = "/tmp/nlipc-XXXXXX";
    CHECK(mkdtemp(dir));
    snprintf(path, sizeof(path), "%s/s", dir);
#endif
    nl_ipc_t* server = nl_ipc_create(path);
    nl_ipc_t* client = nl_ipc_create(path);
    CHECK(server && client && !nl_ipc_listen(server));
    void* tx = NULL;
    CHECK(nl_ipc_accept_timeout(server, &tx, 0) == -1 && !tx);
    pthread_t th[2];
    struct timespec pause = {0, 30000000};
    request r[2] = {{.listener=server,.limit=250},{.listener=server,.limit=250}};
    for (int i=0;i<2;i++) CHECK(!pthread_create(&th[i], NULL, consume, &r[i]));
    nanosleep(&pause,NULL);
    CHECK(!nl_ipc_connect_timeout(client, &tx, 500));
    for (int i=0;i<2;i++) CHECK(!pthread_join(th[i],NULL));
    CHECK((r[0].rc==0) + (r[1].rc==0) == 1);
    void* rx = r[0].rc==0 ? r[0].conn : r[1].conn;
    char b; size_t n = 0;
    CHECK(nl_ipc_recv_timeout(rx, &b, 1, &n, 0)==-1);
    for (int i=0;i<2;i++) {
        r[i]=(request){.conn=rx,.limit=250};
        CHECK(!pthread_create(&th[i],NULL,consume,&r[i]));
    }
    nanosleep(&pause,NULL);
    CHECK(!nl_ipc_send_timeout(tx,"x",1,0));
    for (int i=0;i<2;i++) CHECK(!pthread_join(th[i],NULL));
    CHECK((r[0].rc==0) + (r[1].rc==0) == 1);
    request* winner = r[0].rc==0 ? &r[0] : &r[1];
    CHECK(winner->size==1 && winner->byte=='x');
    CHECK(!nl_ipc_close(tx)); n=99;
    CHECK(!nl_ipc_recv(rx,&b,1,&n) && !n);
    CHECK(!nl_ipc_close(rx));
    r[0]=(request){.listener=server,.limit=-1};
    CHECK(!pthread_create(&th[0],NULL,consume,&r[0]));
    nanosleep(&pause,NULL);
    CHECK(!nl_ipc_accept_timeout(client,&tx,500));
    CHECK(!pthread_join(th[0],NULL) && !r[0].rc);
    /* 接收端不读，写入量远大于本地套接字缓冲；不能一直等待可写。 */
    const size_t big = 16u * 1024 * 1024;
    char* payload = calloc(1,big);
    CHECK(payload);
    CHECK(nl_ipc_send_timeout(tx,payload,big,80)==-1);
    free(payload);
    CHECK(!nl_ipc_close(tx) && !nl_ipc_close(r[0].conn));
    nl_ipc_destroy(client);nl_ipc_destroy(server);
#ifndef __APPLE__
    unlink(path);rmdir(dir);
#endif
    puts("PASS IPC: zero-time probe, competing accept/recv, EOF, blocking accept, write timeout");
    return 0;
}
