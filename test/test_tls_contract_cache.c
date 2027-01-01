#define _GNU_SOURCE
#include "netleaf.h"
#include "../src/common/nl_proxy_core.h"
#include "../src/common/nl_ws_tls.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL %d: %s\n",__LINE__,#x); return 1; } } while (0)
static int auto_load_calls, warnings, failed;
static int fake_accept(int sock, const char* c, const char* k, const char** a) {
    (void)sock; (void)c; (void)k; (void)a; return 0;
}
static int fake_read(void* c, void* b, int n) { (void)c; (void)b; (void)n; return 0; }
static int fake_write(void* c, const void* b, int n) { (void)c; (void)b; (void)n; return 0; }
static void fake_free(void* c) { (void)c; }
static void* fake_wrap(int s, const char* h, const char** a) { (void)s; (void)h; (void)a; return NULL; }
static void* fake_wrap_nb(int s, const char* h, const char** a) { (void)s; (void)h; (void)a; return NULL; }
static int fake_handshake(void* c, int s, int* w) { (void)c; (void)s; (void)w; return 1; }
static const char* fake_alpn(void* c) { (void)c; return NULL; }
static int fake_block_handshake(int s, const char* h) { (void)s; (void)h; return 0; }
static void* as_void(void (*f)(void)) {
    union { void (*f)(void); void* p; } u; u.f = f; return u.p;
}

int nl_extension_is_loaded(const char* id) {
    (void)id;
#ifdef NL_TEST_CONTRACT_FAILURE
    return 0;
#else
    return 1;
#endif
}
int nl_extension_auto_load(void) { __atomic_add_fetch(&auto_load_calls,1,__ATOMIC_RELAXED); return 0; }
void* nl_extension_get_func_by_id(const char* lib, const char* name) {
    (void)lib;
#ifdef NL_TEST_CONTRACT_FAILURE
    return NULL;
#else
    if (!strcmp(name,"nlh_tls_conn_accept")) return as_void((void(*)(void))fake_accept);
    if (!strcmp(name,"nlh_tls_conn_read")) return as_void((void(*)(void))fake_read);
    if (!strcmp(name,"nlh_tls_conn_write")) return as_void((void(*)(void))fake_write);
    if (!strcmp(name,"nlh_tls_conn_free")) return as_void((void(*)(void))fake_free);
    if (!strcmp(name,"nlh_tls_conn_wrap")) return as_void((void(*)(void))fake_wrap);
    if (!strcmp(name,"nlh_tls_conn_wrap_nb")) return as_void((void(*)(void))fake_wrap_nb);
    if (!strcmp(name,"nlh_tls_conn_handshake")) return as_void((void(*)(void))fake_handshake);
    if (!strcmp(name,"nlh_tls_conn_alpn")) return as_void((void(*)(void))fake_alpn);
    if (!strcmp(name,"nl_tls_handshake")) return as_void((void(*)(void))fake_block_handshake);
    return NULL;
#endif
}
static void count_warn(nl_log_level_t level, const char* msg, void* ud) {
    (void)ud;
    if (level == NL_LOG_WARN && strstr(msg,"wss: https extension TLS contract unavailable"))
        __atomic_add_fetch(&warnings,1,__ATOMIC_RELAXED);
}
static pthread_barrier_t start;
static void* worker(void* arg) {
    (void)arg;
    pthread_barrier_wait(&start);
    for (int i=0;i<3000;++i) {
        nl_px_tls_api api;
        int ok = nl_px_tls_contract_get(&api);
        if (__atomic_load_n(&auto_load_calls,__ATOMIC_RELAXED) < 0) __atomic_store_n(&failed,1,__ATOMIC_RELAXED);
#ifdef NL_TEST_CONTRACT_FAILURE
        if (ok != 0 || api.conn_wrap != NULL || nl_ws_tls_load() != -1 ||
            !nl_px_tls_contract_missing()[0]) __atomic_store_n(&failed,1,__ATOMIC_RELAXED);
#else
        if (!ok || api.version != NL_PX_TLS_CONTRACT_VERSION || api.client_impl != 1 ||
            api.conn_wrap != fake_wrap || api.conn_wrap_nb != fake_wrap_nb ||
            api.conn_read != fake_read || api.conn_write != fake_write ||
            api.conn_free != fake_free || api.conn_handshake != fake_handshake ||
            api.conn_alpn != fake_alpn || api.handshake != fake_block_handshake ||
            nl_ws_tls_load() != 0 || nl_px_tls_contract_missing()[0]) {
            __atomic_store_n(&failed,1,__ATOMIC_RELAXED);
        }
#endif
    }
    return NULL;
}
int main(void) {
    nl_log_set_callback(count_warn,NULL);
    pthread_t ts[8];
    CHECK(!pthread_barrier_init(&start,NULL,8));
    for (int i=0;i<8;i++) CHECK(!pthread_create(&ts[i],NULL,worker,NULL));
    for (int i=0;i<8;i++) CHECK(!pthread_join(ts[i],NULL));
    pthread_barrier_destroy(&start);
    CHECK(!__atomic_load_n(&failed,__ATOMIC_RELAXED));
#ifdef NL_TEST_CONTRACT_FAILURE
    CHECK(__atomic_load_n(&warnings,__ATOMIC_RELAXED)==1);
    CHECK(__atomic_load_n(&auto_load_calls,__ATOMIC_RELAXED)>0);
    puts("PASS: concurrent failing TLS contract probe cached without duplicate warning");
#else
    CHECK(__atomic_load_n(&warnings,__ATOMIC_RELAXED)==0);
    CHECK(__atomic_load_n(&auto_load_calls,__ATOMIC_RELAXED)>=0);
    puts("PASS: concurrent TLS contract probe publishes a coherent immutable table");
#endif
    nl_log_set_callback(NULL,NULL);
    return 0;
}
