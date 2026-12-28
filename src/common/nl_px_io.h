/*
 * nl_px_io.h - 平台 IO 抽象（socket 收发 + 统一代理泵）
 *
 * 反代引擎三平台此前各写了一份逐行相同的 "先补发余量、再读新数据并转发"
 * 逻辑，仅 EAGAIN 判定不同。这里只抽象两个最小动作（收/发），
 * 泵送状态机（含半包余量前移、旁路喂解析器）由公共层统一实现。
 *
 * 语义约定（与反代会话层一致）：
 *   recv_some/send_some 返回 >0 字节数；0 = 对端关闭；NL_PX_IO_WANT = 暂不可用；
 *   NL_PX_IO_ERR = 硬错误。
 */
#ifndef NL_PX_IO_H
#define NL_PX_IO_H

#include <stddef.h>
#include <stdint.h>

/* Windows 共享库导出（与 nl_proxy_core.h 同机制）：核心库以 NL_EXPORTS 编译，
 * 直接消费本头的扩展/测试按 dllimport 引用。 */
#ifndef NL_API
    #ifdef _WIN32
        #ifdef NL_EXPORTS
            #define NL_API __declspec(dllexport)
        #else
            #define NL_API __declspec(dllimport)
        #endif
    #else
        #define NL_API
    #endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define NL_PX_IO_WANT (-2)
#define NL_PX_IO_ERR  (-1)

/* ---------------- 统一 fd 等待（消除 FD_SETSIZE 越界） ----------------
 *
 * 背景：POSIX 的 select() 用 fd_set 位图，FD_SET(fd) 在 fd >= FD_SETSIZE
 * （Linux glibc/musl 默认 1024）时写越界——是栈/堆内存破坏，不是简单失败。
 * 本库的连接槽位上限为 min(4096, nproc*64)，单进程 fd 数可轻易超过 1024，
 * 因此把业务 fd 直接喂给 FD_SET 的地方都可能是真实缺陷。
 *
 * 本接口在 POSIX 用 poll()（无 fd 数值上限）；Windows 上小句柄沿用
 * select()（与既有行为一致），仅当句柄值 >= FD_SETSIZE 时改用 WSAPoll。
 *
 * 返回语义：
 *   >0 = 就绪（NL_PX_WANT_* 位掩码）
 *    0 = 超时
 *   <0 = 等待本身出错（如 EBADF/EINVAL）；EINTR 在内部重试，不消耗超时预算
 * timeout_ms < 0 表示无限等待（TLS2/TLS3 的阻塞握手需要）。
 * 注意 nl_px_wait_fd 只等待单个 fd，返回值可直接当"就绪/未就绪"布尔；
 * 需要区分超时与错误时用 nl_px_wait_two 的返回值。
 */
#define NL_PX_WANT_READ  1
#define NL_PX_WANT_WRITE 2

/* 等待单个 fd 就绪。want 为 NL_PX_WANT_READ / NL_PX_WANT_WRITE 的组合。 */
NL_API int nl_px_wait_fd(intptr_t fd, int want, int timeout_ms);

/* 同时等待两个 fd 就绪（任一 fd < 0 表示忽略该侧）。
 * out1/out2 可为 NULL；非 NULL 时写入该侧就绪的 NL_PX_WANT_* 位掩码。 */
NL_API int nl_px_wait_two(intptr_t fd1, int want1, intptr_t fd2, int want2,
                          int timeout_ms, int* out1, int* out2);

/* 一次等待任意多个 fd（事件循环批量等待用，替代受 FD_SETSIZE 限制的
 * select 位图）。items 由调用方提供并持有，ready 由实现写入。
 * 返回：>0 就绪条目数，0 超时，<0 等待出错。
 * n == 0 时等价于纯超时休眠（timeout_ms < 0 表示无限等待）。 */
typedef struct nl_px_wait_item {
    intptr_t fd;
    int      want;    /* NL_PX_WANT_READ / NL_PX_WANT_WRITE 组合 */
    int      ready;   /* 输出：NL_PX_WANT_* 位掩码，0 表示未就绪 */
} nl_px_wait_item;

NL_API int nl_px_wait_many(nl_px_wait_item* items, size_t n, int timeout_ms);

typedef struct nl_px_io_ops {
    int (*recv_some)(intptr_t fd, char* buf, int cap);
    int (*send_some)(intptr_t fd, const char* buf, int len);
} nl_px_io_ops;

/* 读到新数据时的回调（旁路解析 / 刷新活跃时间；data 只读，不得修改） */
typedef void (*nl_px_on_bytes)(void* ud, const char* data, size_t len);

/*
 * 非阻塞泵一次：
 *   1) 先补发上次未发完的 remain 字节（半包时把余量前移到 buf[0]）；
 *   2) 再从 from 读新数据，立即转发到 to；
 *   3) 读到的新数据同步交给 on_bytes（可为 NULL）。
 * 返回 1 = 可继续（暂不可用 / 已读满），0 = 对端 EOF，-1 = 错误。
 * remain 由调用方按连接持有，初始为 0。
 */
int nl_px_pump(const nl_px_io_ops* io, intptr_t from, intptr_t to,
               char* buf, size_t cap, int* remain,
               nl_px_on_bytes on_bytes, void* ud);

#ifdef __cplusplus
}
#endif

#endif /* NL_PX_IO_H */
