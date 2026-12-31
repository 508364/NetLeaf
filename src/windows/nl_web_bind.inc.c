#include <iphlpapi.h>
#include "../common/nl_web_bind.inc.c"

static int pr_select_interface(nl_web_server_t* s) {
    ULONG size = 15000;
    for (int attempt = 0; attempt < 3; ++attempt) {
        IP_ADAPTER_ADDRESSES* list = malloc(size);
        if (!list) return 0;
        ULONG rc = GetAdaptersAddresses(s->listen_addr.ss_family,
            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
            NULL, list, &size);
        if (rc == NO_ERROR) {
            for (IP_ADAPTER_ADDRESSES* it = list; it; it = it->Next) {
                if (it->OperStatus != IfOperStatusUp || it->PhysicalAddressLength != 6 ||
                    memcmp(it->PhysicalAddress, s->bind_mac, 6)) continue;
                for (IP_ADAPTER_UNICAST_ADDRESS* ip = it->FirstUnicastAddress; ip; ip = ip->Next) {
                    if (pr_match_ip(s, ip->Address.lpSockaddr)) { free(list); return 1; }
                }
            }
        }
        free(list);
        if (rc != ERROR_BUFFER_OVERFLOW) break;
    }
    return 0;
}
