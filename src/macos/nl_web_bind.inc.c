#include <net/if_dl.h>
static int pr_mac_matches(const struct sockaddr* a, const unsigned char* mac) {
    const struct sockaddr_dl* dl = (const struct sockaddr_dl*)a;
    return a->sa_family == AF_LINK && dl->sdl_alen == 6 && !memcmp(LLADDR(dl), mac, 6);
}
#include "../common/nl_web_bind_posix.inc.c"
