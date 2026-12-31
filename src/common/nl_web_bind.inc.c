/* 由各平台 Web 实现包含；网卡枚举由平台提供，只在 start 时运行。 */
static int pr_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int nl_web_set_bind_mac(nl_web_server_t* s, const char* mac) {
    if (!s || __atomic_load_n(&s->running, __ATOMIC_ACQUIRE)) return NL_EINVAL;
    if (!mac) { s->has_mac = 0; return NL_OK; }
    if (strlen(mac) != 17 || (mac[2] != ':' && mac[2] != '-')) return NL_EINVAL;
    unsigned char bytes[6];
    int any = 0;
    for (int i = 0; i < 6; ++i) {
        int h = pr_hex_digit(mac[3*i]), l = pr_hex_digit(mac[3*i+1]);
        if (h < 0 || l < 0 || (i < 5 && mac[3*i+2] != mac[2])) return NL_EINVAL;
        bytes[i] = (unsigned char)(h*16+l);
        any |= bytes[i];
    }
    if (!any || (bytes[0] & 1)) return NL_EINVAL;
    memcpy(s->bind_mac, bytes, sizeof(bytes));
    s->has_mac = 1;
    return NL_OK;
}

int nl_web_set_bind_address(nl_web_server_t* s, const char* ip) {
    if (!s || __atomic_load_n(&s->running, __ATOMIC_ACQUIRE)) return NL_EINVAL;
    if (!ip) { s->bind_family = 0; return NL_OK; }
    unsigned char raw[16] = {0};
    int af = AF_INET;
    if (inet_pton(AF_INET, ip, raw) != 1) {
        if (inet_pton(AF_INET6, ip, raw) != 1) return NL_EINVAL;
        af = AF_INET6;
    }
    memcpy(s->bind_ip, raw, sizeof(raw));
    s->bind_family = af;
    return NL_OK;
}

static int pr_match_ip(nl_web_server_t* s, const struct sockaddr* a) {
    if (!a || a->sa_family != s->listen_addr.ss_family) return 0;
    if (a->sa_family == AF_INET) {
        const struct sockaddr_in* v4 = (const struct sockaddr_in*)a;
        if (!v4->sin_addr.s_addr || (s->bind_family && memcmp(s->bind_ip, &v4->sin_addr, 4))) return 0;
        ((struct sockaddr_in*)&s->listen_addr)->sin_addr = v4->sin_addr;
    } else {
        const struct sockaddr_in6* v6 = (const struct sockaddr_in6*)a;
        if (IN6_IS_ADDR_UNSPECIFIED(&v6->sin6_addr) || (s->bind_family && memcmp(s->bind_ip, &v6->sin6_addr, 16))) return 0;
        struct sockaddr_in6* dst = (struct sockaddr_in6*)&s->listen_addr;
        dst->sin6_addr = v6->sin6_addr;
        dst->sin6_scope_id = v6->sin6_scope_id;
    }
    return 1;
}

static int pr_select_interface(nl_web_server_t* s);

/* 严格双栈必须确认内核确实允许 IPv4 映射，不能只凭 IPv6 bind 成功。 */
static int pr_listener_v6(intptr_t fd, int mode) {
    int only = mode == NL_PX_LISTEN_V6;
    int rc = setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&only, sizeof(only));
    if (mode != NL_PX_LISTEN_ALL) return 1;
    socklen_t len = sizeof(only);
    if (rc == 0 && getsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, (char*)&only, &len) == 0 && !only)
        return 1;
    nl_log(NL_LOG_ERROR, "Web: strict IPv4 + IPv6 listener requires IPV6_V6ONLY=0");
    return 0;
}

static int pr_prepare_listener(nl_web_server_t* s) {
    int mode = nl_px_listen_mode_resolve(s->listen_mode);
    if (s->bind_family || s->has_mac) {
        int requested = s->bind_family == AF_INET6 ? NL_PX_LISTEN_V6 : NL_PX_LISTEN_V4;
        if (s->bind_family && s->listen_mode >= 0 && s->listen_mode != requested) goto mismatch;
        if (s->has_mac && (s->listen_mode == NL_PX_LISTEN_DUAL || s->listen_mode == NL_PX_LISTEN_ALL)) goto mismatch;
        if (s->bind_family || mode < 0 || mode == NL_PX_LISTEN_DUAL || mode == NL_PX_LISTEN_ALL) mode = requested;
    }
    memset(&s->listen_addr, 0, sizeof(s->listen_addr));
    if (mode == NL_PX_LISTEN_V6 || mode == NL_PX_LISTEN_DUAL || mode == NL_PX_LISTEN_ALL) {
        struct sockaddr_in6* a = (struct sockaddr_in6*)&s->listen_addr;
        a->sin6_family = AF_INET6;
        a->sin6_port = htons((unsigned short)s->port);
        if (s->bind_family) memcpy(&a->sin6_addr, s->bind_ip, 16);
    } else {
        struct sockaddr_in* a = (struct sockaddr_in*)&s->listen_addr;
        a->sin_family = AF_INET;
        a->sin_port = htons((unsigned short)s->port);
        if (s->bind_family) memcpy(&a->sin_addr, s->bind_ip, 4);
        else if (mode < 0) a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        mode = NL_PX_LISTEN_V4;
    }
    if (s->has_mac && !pr_select_interface(s)) {
        nl_log(NL_LOG_ERROR, "Web: no usable local address for selected MAC (port=%d)", s->port);
        return NL_ERROR;
    }
    s->active_mode = mode;
    return NL_OK;
mismatch:
    nl_log(NL_LOG_ERROR, "Web: bind address or MAC conflicts with listen mode (port=%d)", s->port);
    return NL_EINVAL;
}
