#include <ifaddrs.h>
#include <net/if.h>
#include "nl_web_bind.inc.c"

static int pr_select_interface(nl_web_server_t* s) {
    struct ifaddrs* list = NULL;
    if (getifaddrs(&list) != 0) return 0;
    int found = 0;
    for (struct ifaddrs* it = list; it && !found; it = it->ifa_next) {
        if (!it->ifa_addr || !(it->ifa_flags & IFF_UP) ||
            !pr_mac_matches(it->ifa_addr, s->bind_mac)) continue;
        for (struct ifaddrs* ip = list; ip; ip = ip->ifa_next) {
            if (!strcmp(it->ifa_name, ip->ifa_name) && pr_match_ip(s, ip->ifa_addr)) {
                found = 1;
                break;
            }
        }
    }
    freeifaddrs(list);
    return found;
}

static int nl_web_listen_addr(nl_web_server_t* s, struct sockaddr_storage* addr, socklen_t* len) {
    *addr = s->listen_addr;
    *len = addr->ss_family == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    return addr->ss_family;
}
