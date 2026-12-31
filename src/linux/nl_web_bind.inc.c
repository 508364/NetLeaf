#include <netpacket/packet.h>
static int pr_mac_matches(const struct sockaddr* a, const unsigned char* mac) {
    const struct sockaddr_ll* ll = (const struct sockaddr_ll*)a;
    return a->sa_family == AF_PACKET && ll->sll_halen == 6 && !memcmp(ll->sll_addr, mac, 6);
}
#include "../common/nl_web_bind_posix.inc.c"
