#define _GNU_SOURCE
#include "../src/common/nl_reactor_win32.c"
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static int pairs[270][2];
static int seen[270];
static void ready(nl_reactor_t* r, nl_reactor_fd_t fd, void* data, uint32_t events) {
    int i = (int)(intptr_t)data;
    CHECK(fd == pairs[i][0] && (events & NL_REACTOR_READ));
    char c;
    CHECK(recv((int)fd, &c, 1, MSG_DONTWAIT) == 1 && c == 'x');
    seen[i]++;
    if (i == 0) {
        CHECK(!nl_reactor_del(r, fd));
        CHECK(!nl_reactor_del(r, pairs[1][0]));
        /* 重注册同一个 fd：不能把上一批就绪事件交给新 watch。 */
        CHECK(!nl_reactor_add(r, pairs[1][0], NL_REACTOR_READ, ready, (void*)(intptr_t)1));
        for (int k = 255; k < 270; ++k)
            CHECK(!nl_reactor_add(r, pairs[k][0], NL_REACTOR_READ, ready, (void*)(intptr_t)k));
    }
}

int main(void) {
    nl_reactor_t* r = NULL;
    CHECK(!nl_reactor_create(&r, 8));
    CHECK(nl_reactor_add(r, INVALID_SOCKET, NL_REACTOR_READ, ready, NULL) == NL_REACTOR_FAIL);
    for (int i = 0; i < 270; ++i) {
        CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pairs[i]));
        if (i < 255) CHECK(!nl_reactor_add(r, pairs[i][0], NL_REACTOR_READ, ready, (void*)(intptr_t)i));
    }
    for (int i = 0; i < 270; ++i) CHECK(write(pairs[i][1], "x", 1) == 1);
    CHECK(!nl_reactor_run_once(r, 500));
    CHECK(seen[0] == 1 && !seen[1] && !seen[255]);
    for (int i = 2; i < 255; ++i) CHECK(seen[i] == 1);
    CHECK(!nl_reactor_run_once(r, 500));
    for (int i = 0; i < 270; ++i) CHECK(seen[i] == 1);
    for (int i = 1; i < 269; ++i) CHECK(!nl_reactor_del(r, pairs[i][0]));
    CHECK(!nl_reactor_mod(r, pairs[269][0], NL_REACTOR_READ));
    CHECK(write(pairs[269][1], "x", 1) == 1);
    CHECK(!nl_reactor_run_once(r, 500) && seen[269] == 2);
    CHECK(!nl_reactor_del(r, pairs[269][0]));
    CHECK(!nl_reactor_run_once(r, 0));
    CHECK(((reactor_win_backend_t*)r->backend)->used == 1);
    for (int i = 0; i < 270; ++i) { close(pairs[i][0]); close(pairs[i][1]); }
    nl_reactor_destroy(r);
    puts("PASS: first watch, callback remove/re-add, growth, tail registration");
    return 0;
}
