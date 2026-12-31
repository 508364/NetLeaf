/* 仅用于 Linux 上验证 Windows reactor 的槽管理，不参与库构建。 */
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>
typedef unsigned long u_long;
typedef int SOCKET;
typedef int WSADATA;
typedef unsigned int ULONG;
typedef struct pollfd WSAPOLLFD;
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR (-1)
#define closesocket close
#define ioctlsocket ioctl
#define WSAStartup(version,data) ((void)(data),0)
#define WSACleanup() ((void)0)
#define WSAPoll poll
#define WSAGetLastError() errno
#define WSAEINTR EINTR
