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

/* 原实现全程只 printf、零断言，任何模块失效都返回 0 —— CTest 恒通过。 */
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
    printf("=== Test 1: Core ===\n");
    const char* ver = nl_version_string();
    printf("version: %s\n", ver ? ver : "(null)");
    CHECK(ver != NULL && ver[0] != '\0', "nl_version_string 非空");
    nl_modules_init();
    printf("modules_init OK\n");

    printf("\n=== Test 2: Lang ===\n");
    printf("version: %s\n", nl_lang_version());
    CHECK(nl_lang_validate_code("zh_cn") != 0, "zh_cn 合法");
    CHECK(nl_lang_validate_code("zz_bad") == 0, "非法语言码被拒");
    nl_lang_set("zh_cn");
    printf("lang set to: %s\n", nl_lang_get());

    printf("\n=== Test 3: Autocomplete ===\n");
    printf("available: %d\n", nl_autocomplete_is_available());
    printf("version: %s\n", nl_autocomplete_version());

    printf("\n=== Test 4: Autoroute ===\n");
    printf("available: %d\n", nl_autoroute_is_available());
    printf("version: %s\n", nl_autoroute_version());
    int lv = nl_levenshtein_distance("kitten", "sitting");
    printf("levenshtein(kitten,sitting): %d\n", lv);
    CHECK(lv == 3, "levenshtein=3");

    printf("\n=== Test 5: ErrorPage ===\n");
    printf("available: %d\n", nl_errorpage_is_available());
    printf("version: %s\n", nl_errorpage_version());
    const char* msg = nl_errorpage_status_message(404);
    printf("status 404: %s\n", msg ? msg : "(null)");
    CHECK(msg != NULL && msg[0] != '\0', "404 状态短语非空");

    printf("\n=== Test 6: Vue ===\n");
    printf("available: %d\n", nl_vue_is_available());
    printf("version: %s\n", nl_vue_version());
    const char* url = nl_vue_get_cdn_url(NL_VUE_CDN_UNPKG, NULL);
    printf("cdn url: %s\n", url ? url : "(null)");
    CHECK(url != NULL && url[0] != '\0', "CDN URL 非空");

    printf("\n=== Test 7: IPC ===\n");
    printf("available: %d\n", nl_ipc_is_available());
    printf("version: %s\n", nl_ipc_version());

    printf("\n=== Test 8: LinkAgg ===\n");
    printf("available: %d\n", nl_lagg_is_available());
    printf("version: %s\n", nl_lagg_version());
    int vid = nl_lagg_validate_id_format("123.456");
    printf("validate id: %d\n", vid);
    CHECK(vid == 0, "lagg id 格式合法");

    printf("\n=== Test 9: MQTT ===\n");
#ifdef HAVE_NETLEAF_MQTT
    /* g_mqtt_available 仅在 nl_mqtt_init() 内置 1，须先初始化再断言可用 */
    nl_mqtt_init();
    printf("available: %d\n", nl_mqtt_is_available());
    printf("version: %s\n", nl_mqtt_version());
    CHECK(nl_mqtt_is_available() != 0, "MQTT 模块可用");
#else
    printf("(MQTT module not built)\n");
#endif

    printf("\n=== Test 10: MQTT Server ===\n");
#ifdef HAVE_NETLEAF_MQTT_SERVER
    /* 同上：g_mqtt_server_available 由 nl_mqtt_server_init() 置位 */
    nl_mqtt_server_init();
    printf("available: %d\n", nl_mqtt_server_is_available());
    printf("version: %s\n", nl_mqtt_server_version());
    CHECK(nl_mqtt_server_is_available() != 0, "MQTT Server 模块可用");
#else
    printf("(MQTT Server module not built)\n");
#endif

    printf("\nALL TESTS PASSED! (%d failed)\n", g_fail);
    return g_fail ? 1 : 0;
}
