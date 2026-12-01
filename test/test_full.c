#include <stdio.h>
#include "netleaf.h"
#include "netleaf_lang.h"
#include "netleaf_autocomplete.h"
#include "netleaf_autoroute.h"
#include "netleaf_errorpage.h"
#include "netleaf_vue.h"
#include "netleaf_ipc.h"
#include "netleaf_linkagg.h"
#ifdef HAVE_NETLEAF_MQTT
#include "netleaf_mqtt.h"
#endif
#ifdef HAVE_NETLEAF_MQTT_SERVER
#include "netleaf_mqtt_server.h"
#endif

/* 原实现全程只 printf、零断言，任何模块失效都返回 0 —— CTest 恒通过。
 * 这里对关键返回值加判定，失败累计到非零退出码。 */
static int g_fail = 0;
#define CHECK(cond, msg)                                        \
    do {                                                        \
        if (!(cond)) {                                          \
            printf("  FAIL: %s (%s)\n", (msg), #cond);          \
            g_fail++;                                           \
        } else {                                                \
            printf("  ok: %s\n", (msg));                        \
        }                                                       \
    } while (0)

int main(void) {
    printf("Test 1: Core\n");
    nl_modules_init();
    const char* ver = nl_version_string();
    printf("  version: %s\n", ver ? ver : "(null)");
    CHECK(ver != NULL && ver[0] != '\0', "nl_version_string 非空");

    printf("\nTest 2: Lang\n");
    CHECK(nl_lang_validate_code("zh_cn") != 0, "nl_lang_validate_code(zh_cn) 合法");
    nl_lang_set("zh_cn");
    printf("  lang: %s\n", nl_lang_get());
    CHECK(nl_lang_get() != NULL, "nl_lang_get 非空");

    printf("\nTest 3: Autocomplete\n");
    printf("  available: %d\n", nl_autocomplete_is_available());

    printf("\nTest 4: Autoroute\n");
    printf("  available: %d\n", nl_autoroute_is_available());
    CHECK(nl_levenshtein_distance("kitten", "sitting") == 3, "levenshtein(kitten,sitting)=3");

    printf("\nTest 5: ErrorPage\n");
    printf("  available: %d\n", nl_errorpage_is_available());
    CHECK(nl_errorpage_status_message(404) != NULL, "404 状态短语非空");

    printf("\nTest 6: Vue\n");
    printf("  available: %d\n", nl_vue_is_available());

    printf("\nTest 7: IPC\n");
    printf("  available: %d\n", nl_ipc_is_available());

    printf("\nTest 8: LinkAgg\n");
    printf("  available: %d\n", nl_lagg_is_available());
    CHECK(nl_lagg_validate_id_format("123.456") == 0, "lagg id 格式合法");

    printf("\nTest 9: JSON/TOML\n");
    const char* json_str = "{\"name\":\"NetLeaf\"}";
    nl_status_t err;
    void* json = nl_json_parse(json_str, &err, NULL, NULL);
    printf("  json parse: %p\n", json);
    CHECK(json != NULL, "nl_json_parse 解析合法 JSON");
    if (json) {
        CHECK(nl_json_has_key(json, "name") != 0, "JSON 含 name 键");
        nl_json_destroy(json);
    }

    printf("\nTest 10: Encoding\n");
    const char* enc = nl_encoding_detect("hello", 5);
    printf("  detected: %s\n", enc ? enc : "(null)");
    CHECK(enc != NULL, "nl_encoding_detect 有结果");

    printf("\nTest 11: System Info\n");
    const char* os = nl_sys_info_get_os_name();
    printf("  os: %s\n", os ? os : "(null)");
    CHECK(os != NULL, "nl_sys_info_get_os_name 非空");

    printf("\nTest 12: Web Server\n");
    /* 端口避开 test_all(18923)/bench(18925-18927)/engine(18881+)，
     * 避免 ctest -j 并行时撞车 */
    nl_web_server_t* server = nl_web_create(18924);
    printf("  server: %p\n", (void*)server);
    CHECK(server != NULL, "nl_web_create 成功");

    if (server) {
        printf("Test 13: Web Server Operations\n");
        nl_web_set_encoding(server, "UTF-8");
        nl_web_add_route(server, "/test", "<h1>Test</h1>", "text/html");
        int count = nl_web_get_route_count(server);
        printf("  routes: %d\n", count);
        CHECK(count >= 1, "路由已注册");
        nl_web_stop(server);
        nl_web_destroy(server);
        printf("  web server stopped and destroyed\n");
    }

    printf("\nTest 14: MQTT\n");
#ifdef HAVE_NETLEAF_MQTT
    printf("  available: %d\n", nl_mqtt_is_available());
    printf("  version: %s\n", nl_mqtt_version());
#else
    printf("  (MQTT module not built)\n");
#endif

    printf("\nTest 15: MQTT Server\n");
#ifdef HAVE_NETLEAF_MQTT_SERVER
    printf("  available: %d\n", nl_mqtt_server_is_available());
    printf("  version: %s\n", nl_mqtt_server_version());
#else
    printf("  (MQTT Server module not built)\n");
#endif

    printf("\nALL TESTS COMPLETED! (%d failed)\n", g_fail);
    return g_fail ? 1 : 0;
}
