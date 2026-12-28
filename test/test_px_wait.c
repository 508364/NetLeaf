/*
 * test_px_wait.c - 统一 fd 等待（nl_px_wait_fd / nl_px_wait_two / nl_px_wait_many）
 * 回归测试，重点覆盖 fd >= FD_SETSIZE 的场景。
 *
 * 背景：POSIX select() 的 fd_set 是定长位图，FD_SET(fd) 在 fd >= FD_SETSIZE
 * （默认 1024）时越界写。本仓库曾多处直接 select(fd) 等待业务 fd；本测试
 * 用 fcntl(F_DUPFD) 把测试 fd 抬高到 1100+ 后调用统一等待接口，若实现退回
 * select 会触发越界/UB；正确实现走 poll 则行为正常。
 */
#ifndef _WIN32
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32

#include <sys/socket.h>
#include <sys/select.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

#include "common/nl_px_io.h"

static int g_total = 0;
static int g_fail = 0;

static void expect(const char* what, int ok) {
    g_total++;
    if (ok) {
        printf("  PASS: %s\n", what);
    } else {
        g_fail++;
        printf("  FAIL: %s\n", what);
    }
}

int main(void) {
    printf("=== PxWaitTest: unified fd wait ===\n");

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        printf("  FAIL: socketpair errno=%d\n", errno);
        return 1;
    }

    /* 把一端抬高到 FD_SETSIZE 之上（若系统上限允许） */
    int high = fcntl(sv[0], F_DUPFD, 1100);
    if (high >= 0) {
        close(sv[0]);
        sv[0] = high;
    }
    printf("  info: high fd = %d (FD_SETSIZE=%d)\n", sv[0], FD_SETSIZE);
    expect("测试 fd 已高于 FD_SETSIZE", sv[0] >= FD_SETSIZE);

    /* 1) 无数据：超时应返回 0 */
    expect("空闲读等待超时=0",
           nl_px_wait_fd(sv[0], NL_PX_WANT_READ, 30) == 0);

    /* 1b) timeout=0 是"立即探测"：无数据返回 0，有数据返回就绪。
     * MQTT/客户端非阻塞轮询依赖该语义（回归曾因 0 直接返回 0 而失败）。 */
    expect("零超时无数据=0", nl_px_wait_fd(sv[0], NL_PX_WANT_READ, 0) == 0);
    if (write(sv[1], "q", 1) == 1) {
        expect("零超时有数据=就绪",
               nl_px_wait_fd(sv[0], NL_PX_WANT_READ, 0) > 0);
        char zq = 0;
        ssize_t zr = read(sv[0], &zq, 1);
        expect("零超时读取成功", zr == 1 && zq == 'q');
    } else {
        expect("零超时前置写入", 0);
    }

    /* 2) 可写：应返回 >0 */
    expect("高 fd 可写等待就绪",
           nl_px_wait_fd(sv[0], NL_PX_WANT_WRITE, 200) > 0);

    /* 3) 写入一端后，高 fd 读就绪 */
    if (write(sv[1], "x", 1) != 1) {
        printf("  FAIL: write errno=%d\n", errno);
    }
    int r = nl_px_wait_fd(sv[0], NL_PX_WANT_READ, 200);
    expect("高 fd 读等待就绪", r > 0 && (r & NL_PX_WANT_READ));
    char b = 0;
    expect("高 fd 读取成功", read(sv[0], &b, 1) == 1 && b == 'x');

    /* 4) nl_px_wait_two：同时等待高 fd 与普通 fd */
    if (write(sv[1], "y", 1) != 1) {
        printf("  FAIL: write2 errno=%d\n", errno);
    }
    int o1 = 0, o2 = 0;
    int r2 = nl_px_wait_two(sv[0], NL_PX_WANT_READ, sv[1], NL_PX_WANT_WRITE,
                            200, &o1, &o2);
    expect("wait_two 返回就绪", r2 > 0);
    expect("wait_two 高 fd 读就绪", (o1 & NL_PX_WANT_READ) != 0);
    ssize_t nrd = read(sv[0], &b, 1);
    (void)nrd;

    /* 5) nl_px_wait_many：多条目，高 fd 位于首位 */
    nl_px_wait_item items[2];
    memset(items, 0, sizeof(items));
    items[0].fd = sv[0];
    items[0].want = NL_PX_WANT_READ;
    items[1].fd = sv[1];
    items[1].want = NL_PX_WANT_READ;   /* 两端都等读：此时均无数据 */
    expect("wait_many 空闲超时=0",
           nl_px_wait_many(items, 2, 30) == 0);
    expect("wait_many 超时后 ready 清零",
           items[0].ready == 0 && items[1].ready == 0);

    if (write(sv[1], "z", 1) != 1) {
        printf("  FAIL: write3 errno=%d\n", errno);
    }
    int rm = nl_px_wait_many(items, 2, 200);
    expect("wait_many 返回 >0", rm > 0);
    expect("wait_many 高 fd 读就绪", (items[0].ready & NL_PX_WANT_READ) != 0);
    expect("wait_many 未就绪项 ready=0", items[1].ready == 0);
    nrd = read(sv[0], &b, 1);
    (void)nrd;

    /* 6) 对端关闭：select 会报告可读；统一实现也应报告就绪，随后 read 得 0 */
    close(sv[1]);
    int rh = nl_px_wait_fd(sv[0], NL_PX_WANT_READ, 200);
    expect("对端关闭后高 fd 等待就绪", rh > 0);
    expect("对端关闭后读取返回 0", read(sv[0], &b, 1) == 0);

    close(sv[0]);

    printf("PxWaitTest: %d/%d PASS\n", g_total - g_fail, g_total);
    return g_fail ? 1 : 0;
}

#else /* _WIN32 */

#include "common/nl_px_io.h"
#include <winsock2.h>

int main(void) {
    /* Windows 侧的等待实现（WSAPoll）由 netleaf_core 编译；本机已通过
     * mingw 语法检查单独验证，完整回归在 Windows 实机运行。 */
    printf("PxWaitTest: skipped on Windows (WSAPoll path syntax-checked)\n");
    return 0;
}

#endif
