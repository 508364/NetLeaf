/*
 * nl_sockopt.h - socket 选项设置（平台无关，三平台共用）
 *
 * 第112轮合并同类项：三引擎 netleaf_{linux,macos,windows}.c 各自内嵌一份
 * set_* 实现（L/M 逐字同构、W 因 SOCKET 类型与 setsockopt 缓冲签名差异而
 * 异构），收敛为单份实现，引擎调用点经 #define 别名零改动接回（同 legacy
 * 解析收敛先例）。fd 类型统一走 netleaf.h 的 nl_sock_t。
 */
#ifndef NL_SOCKOPT_H
#define NL_SOCKOPT_H

#include "../include/netleaf.h"   /* nl_sock_t（Windows 下已带 winsock2.h） */

/* 第108轮（P0-1 护栏）：客户端发送超时默认值（毫秒），可 -D 覆盖。
 * 非阻塞 fd 不受影响（EAGAIN 立即返回），仅"临时切阻塞发送"路径生效
 * （101/CONNECT/首包 EAGAIN 补发、legacy write_full）——对端完全停滞时
 * 单次 send 最多阻塞该时长，防止引擎/worker 线程被彻底卡死（外部压测 P0：
 * 慢客户端可卡死全服务 3.3s）。正常慢速传输不受影响（缓冲有进展即返回）。 */
#ifndef NL_SEND_TIMEOUT_MS
#define NL_SEND_TIMEOUT_MS 10000
#endif

/* 非阻塞 / 恢复阻塞（POSIX=fcntl，Windows=ioctlsocket FIONBIO） */
int nl_sock_set_nonblocking(nl_sock_t fd);
int nl_sock_set_blocking(nl_sock_t fd);

/* 监听/连接常规选项（SO_REUSEADDR / SO_REUSEPORT / TCP_NODELAY /
 * SO_KEEPALIVE+细分 / SO_SNDBUF+SO_RCVBUF / SO_BROADCAST） */
int nl_sock_set_reuseaddr(nl_sock_t fd);
int nl_sock_set_reuseport(nl_sock_t fd);
int nl_sock_set_tcp_nodelay(nl_sock_t fd, int enable);
int nl_sock_set_tcp_keepalive(nl_sock_t fd, int enable, int idle, int interval, int count);
int nl_sock_set_buffer_sizes(nl_sock_t fd, int sndbuf, int rcvbuf);
int nl_sock_set_broadcast(nl_sock_t fd, int enable);

/* 发送超时（SO_SNDTIMEO；POSIX=timeval，Windows=DWORD 毫秒） */
int nl_sock_set_send_timeout(nl_sock_t fd, int ms);

#endif /* NL_SOCKOPT_H */
