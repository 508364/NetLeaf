#define _GNU_SOURCE
#include "netleaf.h"
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#expr); return 1; } } while(0)
#ifdef NL_TEST_FAKE_MAC
#include <net/if.h>
#include <ifaddrs.h>
#include <netpacket/packet.h>
/* 只替换测试进程的网卡清单，不要求 CI 存在特定物理网卡。bind/connect 仍为真实系统调用。 */
static struct ifaddrs entries[4];
int getifaddrs(struct ifaddrs** out) {
    static struct sockaddr_ll link = {.sll_family=AF_PACKET,.sll_halen=6,.sll_addr={2,0,0,0,0,10}};
    static struct sockaddr_in v4 = {.sin_family=AF_INET}, other = {.sin_family=AF_INET};
    static struct sockaddr_in6 v6 = {.sin6_family=AF_INET6};
    inet_pton(AF_INET,"127.0.0.2",&v4.sin_addr);
    inet_pton(AF_INET,"127.0.0.1",&other.sin_addr);
    inet_pton(AF_INET6,"::1",&v6.sin6_addr);
    struct sockaddr* addrs[] = {(void*)&link,(void*)&other,(void*)&v4,(void*)&v6};
    for(int i=0;i<4;i++) {
        entries[i].ifa_addr=addrs[i]; entries[i].ifa_name=i==1?"other":"chosen";
        entries[i].ifa_flags=IFF_UP; entries[i].ifa_next=i==3?NULL:&entries[i+1];
    }
    *out=entries;
    return 0;
}
void freeifaddrs(struct ifaddrs* list) { (void)list; }
#endif

static int port_for(int af) {
    struct sockaddr_storage addr={0};
    int fd=socket(af,SOCK_STREAM,0);
    if(fd<0) return 0;
    socklen_t n=af==AF_INET?sizeof(struct sockaddr_in):sizeof(struct sockaddr_in6);
    addr.ss_family=af;
    if(af==AF_INET) ((struct sockaddr_in*)&addr)->sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    else ((struct sockaddr_in6*)&addr)->sin6_addr=in6addr_loopback;
    int port=0;
    if(!bind(fd,(void*)&addr,n) && !getsockname(fd,(void*)&addr,&n))
        port=ntohs(af==AF_INET?((struct sockaddr_in*)&addr)->sin_port:((struct sockaddr_in6*)&addr)->sin6_port);
    close(fd);
    return port;
}

static int reaches(const char* ip,int port) {
    struct sockaddr_storage addr={0};
    int af=strchr(ip,':')?AF_INET6:AF_INET;
    addr.ss_family=af;
    if(af==AF_INET) {
        struct sockaddr_in* a=(void*)&addr; a->sin_port=htons(port);inet_pton(af,ip,&a->sin_addr);
    } else {
        struct sockaddr_in6* a=(void*)&addr; a->sin6_port=htons(port);inet_pton(af,ip,&a->sin6_addr);
    }
    int fd=socket(af,SOCK_STREAM,0);
    if(fd<0)return -1;
    struct timeval tv={2,0};
    setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));
    setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));
    int ok=0;
    if(!connect(fd,(void*)&addr,af==AF_INET?sizeof(struct sockaddr_in):sizeof(struct sockaddr_in6))) {
        const char req[]="GET /bind HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
        char buf[1024]={0};size_t used=0;ok=-1;
        if(send(fd,req,sizeof(req)-1,0)==sizeof(req)-1) {
            while(used<sizeof(buf)-1) {
                ssize_t r=recv(fd,buf+used,sizeof(buf)-1-used,0);
                if(r<=0)break;
                used+=r;
                if(strstr(buf,"\r\n\r\nbind-ok")){ok=1;break;}
            }
        }
    }
    close(fd);return ok;
}

int main(void) {
    unsetenv("NETLEAF_LISTEN_MODE");unsetenv("NETLEAF_LISTEN_IPV6");
    int port=port_for(AF_INET);CHECK(port);
    nl_web_server_t* s=nl_web_create(port);CHECK(s);
    nl_web_add_route(s,"/bind","bind-ok","text/plain");
    CHECK(nl_web_set_engine_threads(s,1)==NL_OK);
    CHECK(nl_web_set_bind_address(s,"300.1.2.3")==NL_EINVAL);
    CHECK(nl_web_set_bind_mac(s,"00:00:00:00:00:00")==NL_EINVAL);
    CHECK(nl_web_set_bind_mac(s,"02:00:00:00:00:GG")==NL_EINVAL);
    CHECK(nl_web_set_bind_mac(s,"02:00:00:00:00:EF")==NL_OK);
    CHECK(nl_web_start(s)!=NL_OK);
    CHECK(nl_web_set_bind_mac(s,NULL)==NL_OK);
    CHECK(nl_web_start(s)==NL_OK);
    CHECK(reaches("127.0.0.1",port)==1);
    CHECK(reaches("127.0.0.2",port)==0);
    CHECK(nl_web_set_bind_address(s,"0.0.0.0")==NL_EINVAL);
    CHECK(nl_web_set_bind_mac(s,NULL)==NL_EINVAL);
    CHECK(nl_web_set_listen_mode(s,NL_WEB_LISTEN_V6)==NL_EINVAL);
    nl_web_stop(s);nl_web_destroy(s);
    puts("PASS default IPv4 loopback / invalid MAC / running config guard");
#ifdef __linux__
    port=port_for(AF_INET);CHECK(port);s=nl_web_create(port);CHECK(s);
    nl_web_add_route(s,"/bind","bind-ok","text/plain");
#ifdef NL_TEST_FAKE_MAC
    CHECK(nl_web_set_bind_mac(s,"02-00-00-00-00-0A")==NL_OK);
    CHECK(nl_web_set_bind_address(s,"127.0.0.1")==NL_OK);
    CHECK(nl_web_start(s)!=NL_OK);
    CHECK(nl_web_set_bind_address(s,NULL)==NL_OK);
#else
    CHECK(nl_web_set_bind_address(s,"127.0.0.2")==NL_OK);
#endif
    CHECK(nl_web_start(s)==NL_OK);
    CHECK(reaches("127.0.0.2",port)==1);CHECK(reaches("127.0.0.1",port)==0);
    nl_web_stop(s);nl_web_destroy(s);
    puts("PASS selected IPv4 / address isolation");
#endif
    port=port_for(AF_INET6);
    if(!port){puts("SKIP IPv6 not available");return 0;}
    s=nl_web_create(port);CHECK(s);nl_web_add_route(s,"/bind","bind-ok","text/plain");
    CHECK(nl_web_set_bind_address(s,"::1")==NL_OK);
    CHECK(nl_web_set_listen_mode(s,NL_WEB_LISTEN_V4)==NL_OK);
    CHECK(nl_web_start(s)!=NL_OK);
    CHECK(nl_web_set_listen_mode(s,NL_WEB_LISTEN_V6)==NL_OK);
#ifdef NL_TEST_FAKE_MAC
    CHECK(nl_web_set_bind_mac(s,"02:00:00:00:00:0a")==NL_OK);
#endif
    CHECK(nl_web_start(s)==NL_OK);CHECK(reaches("::1",port)==1);
    CHECK(reaches("127.0.0.1",port)==0);
    nl_web_stop(s);nl_web_destroy(s);puts("PASS IPv6 isolation");
#ifndef NL_TEST_FAKE_MAC
    /* 端口仅在测试期间开放，客户端始终走回环。 */
    for (int env=0; env<2; ++env) {
        port=port_for(AF_INET6);CHECK(port);
        s=nl_web_create(port);CHECK(s);
        nl_web_add_route(s,"/bind","bind-ok","text/plain");
        if (env) CHECK(setenv("NETLEAF_LISTEN_MODE","all",1)==0);
        else {
            CHECK(nl_web_set_listen_mode(s,NL_WEB_LISTEN_ALL)==NL_OK);
            CHECK(nl_web_set_bind_address(s,"127.0.0.1")==NL_OK);
            CHECK(nl_web_start(s)==NL_EINVAL);
            CHECK(nl_web_set_bind_address(s,NULL)==NL_OK);
            CHECK(nl_web_set_bind_mac(s,"02:00:00:00:00:0a")==NL_OK);
            CHECK(nl_web_start(s)==NL_EINVAL);
            CHECK(nl_web_set_bind_mac(s,NULL)==NL_OK);
        }
        CHECK(nl_web_set_engine_threads(s,env?1:2)==NL_OK);
        CHECK(nl_web_start(s)==NL_OK);
        CHECK(reaches("127.0.0.1",port)==1);
        CHECK(reaches("::1",port)==1);
#ifdef __linux__
        CHECK(reaches("127.0.0.2",port)==1);
#endif
        nl_web_stop(s);nl_web_destroy(s);
        unsetenv("NETLEAF_LISTEN_MODE");
    }
    puts("PASS same-port IPv4 + IPv6 via API and environment");
    /* 只占用 IPv6 端口：严格模式必须失败，不得改用仍空闲的 IPv4。 */
    int busy=socket(AF_INET6,SOCK_STREAM,0),one=1;CHECK(busy>=0);
    CHECK(!setsockopt(busy,IPPROTO_IPV6,IPV6_V6ONLY,&one,sizeof(one)));
    struct sockaddr_in6 a={0};a.sin6_family=AF_INET6;a.sin6_addr=in6addr_loopback;
    socklen_t len=sizeof(a);
    CHECK(!bind(busy,(void*)&a,len) && !listen(busy,1) && !getsockname(busy,(void*)&a,&len));
    port=ntohs(a.sin6_port);s=nl_web_create(port);CHECK(s);
    CHECK(nl_web_set_listen_mode(s,NL_WEB_LISTEN_ALL)==NL_OK);
    CHECK(nl_web_start(s)!=NL_OK);
    CHECK(reaches("127.0.0.1",port)==0);
    CHECK(nl_web_set_listen_mode(s,NL_WEB_LISTEN_DUAL)==NL_OK);
    nl_web_add_route(s,"/bind","bind-ok","text/plain");
    CHECK(nl_web_start(s)==NL_OK && reaches("127.0.0.1",port)==1);
    nl_web_stop(s);nl_web_destroy(s);close(busy);
    puts("PASS strict refusal and compatible IPv4 fallback");
#endif
    return 0;
}
