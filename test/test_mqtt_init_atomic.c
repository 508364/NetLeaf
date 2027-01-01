/* MQTT 客户端/服务端模块并发初始化与注册回归。 */
#include "netleaf_mqtt.h"
#include "netleaf_mqtt_server.h"
#include "netleaf_module.h"
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static LONG g_go = 0;
static int g_failed = 0;
static DWORD WINAPI worker(LPVOID arg) {
    (void)arg;
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE)) SwitchToThread();
    for (int i = 0; i < 64; i++) {
        if (nl_mqtt_init() != 0 || nl_mqtt_server_init() != 0 ||
            !nl_mqtt_is_available() || !nl_mqtt_server_is_available())
            __atomic_store_n(&g_failed, 1, __ATOMIC_RELAXED);
    }
    return 0;
}
#else
#include <pthread.h>
static int g_go = 0;
static int g_failed = 0;
static void* worker(void* arg) {
    (void)arg;
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE)) { }
    for (int i = 0; i < 64; i++) {
        if (nl_mqtt_init() != 0 || nl_mqtt_server_init() != 0 ||
            !nl_mqtt_is_available() || !nl_mqtt_server_is_available())
            __atomic_store_n(&g_failed, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void) {
    CHECK(!nl_mqtt_is_available() && !nl_mqtt_server_is_available());
    enum { N = 12 };
#ifdef _WIN32
    HANDLE th[N];
    for (int i = 0; i < N; i++) {
        th[i] = CreateThread(NULL, 0, worker, NULL, 0, NULL);
        CHECK(th[i] != NULL);
    }
    InterlockedExchange(&g_go, 1);
    for (int i = 0; i < N; i++) {
        CHECK(WaitForSingleObject(th[i], 10000) == WAIT_OBJECT_0);
        CloseHandle(th[i]);
    }
#else
    pthread_t th[N];
    for (int i = 0; i < N; i++) CHECK(pthread_create(&th[i], NULL, worker, NULL) == 0);
    __atomic_store_n(&g_go, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < N; i++) CHECK(pthread_join(th[i], NULL) == 0);
#endif
    CHECK(!__atomic_load_n(&g_failed, __ATOMIC_RELAXED));
    CHECK(nl_mqtt_is_available() && nl_mqtt_server_is_available());
    nl_module_info_t* mqtt = nl_module_get_info(NL_MODULE_MQTT);
    nl_module_info_t* server = nl_module_get_info(NL_MODULE_MQTT_SERVER);
    CHECK(mqtt != NULL && server != NULL && mqtt != server);
    CHECK(mqtt->name && server->name &&
          strcmp(mqtt->name, "mqtt") == 0 && strcmp(server->name, "mqtt_server") == 0);
    CHECK(nl_module_get_info_by_name("mqtt") == mqtt);
    CHECK(nl_module_get_info_by_name("mqtt_server") == server);
    CHECK(nl_module_get_info(NL_MODULE_CUSTOM) == NULL);
    puts("PASS: concurrent MQTT client/server initialization and distinct module registration");
    return 0;
}
