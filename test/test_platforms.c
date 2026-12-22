/*
 * 扩展系统平台识别回归测试（平台无关）。
 *
 * 覆盖：Android 独立平台字段、all 标签包含 Android、仅声明 Linux 的扩展
 * 不被 Android 识别、find_by_platform 与模块平台支持判断。
 */
#include "netleaf.h"
#include "netleaf_module.h"
#include "nl_util.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

static void check(int cond, const char* msg) {
    if (cond) {
        printf("  [PASS] %s\n", msg);
    } else {
        printf("  [FAIL] %s\n", msg);
        g_failures++;
    }
}

static nl_extension_info_t ext_all = {
    .library_name = "Test All",
    .library_id = "test_all_platforms",
    .version = "1.0.0",
    .author = "test",
    .description = "platform test",
    .platforms = "all",
    .capabilities = NL_CAP_DYNAMIC
};

static nl_extension_info_t ext_linux_only = {
    .library_name = "Test Linux",
    .library_id = "test_linux_only",
    .version = "1.0.0",
    .author = "test",
    .description = "platform test",
    .platforms = "Linux",
    .capabilities = NL_CAP_DYNAMIC
};

static nl_extension_info_t ext_android = {
    .library_name = "Test Android",
    .library_id = "test_android_only",
    .version = "1.0.0",
    .author = "test",
    .description = "platform test",
    .platforms = "Android",
    .capabilities = NL_CAP_DYNAMIC
};

int main(void) {
    printf("=== AndroidPlatformMetadataTest ===\n");

    check(nl_extension_register(&ext_all) == 0, "register all-platform extension");
    check(nl_extension_register(&ext_linux_only) == 0, "register Linux-only extension");
    check(nl_extension_register(&ext_android) == 0, "register Android-only extension");

    check(nl_extension_supports_platform("test_all_platforms", "android") != 0,
          "all tag includes Android");
    check(nl_extension_supports_platform("test_linux_only", "android") == 0,
          "Linux-only declaration does not imply Android");
    check(nl_extension_supports_platform("test_android_only", "android") != 0,
          "explicit Android declaration is recognized");
    check(nl_extension_supports_platform("test_android_only", "linux") == 0,
          "Android-only declaration does not imply Linux");

    nl_extension_info_t* found[8];
    int n = nl_extension_find_by_platform("android", found, 8);
    check(n == 2, "find_by_platform(android) returns all + Android-only");
    int saw_all = 0, saw_android = 0, saw_linux = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(found[i]->library_id, "test_all_platforms") == 0) saw_all = 1;
        if (strcmp(found[i]->library_id, "test_android_only") == 0) saw_android = 1;
        if (strcmp(found[i]->library_id, "test_linux_only") == 0) saw_linux = 1;
    }
    check(saw_all && saw_android && !saw_linux,
          "Android platform filter excludes Linux-only extension");

    check(NL_PARSE_PLATFORMS_ANDROID("Windows,Linux,MacOS,Android") != 0,
          "platform macro recognizes Android");
    check(NL_PARSE_PLATFORMS_ANDROID("all") == 0,
          "platform macro reserves all semantics to parser");

    char libdir[1024];
    check(nl_shared_lib_dir(libdir, sizeof(libdir)) &&
          libdir[0] != '\0',
          "nl_shared_lib_dir locates the core library directory");

    nl_extension_unregister("test_all_platforms");
    nl_extension_unregister("test_linux_only");
    nl_extension_unregister("test_android_only");

    printf("\n=== %s (%d failure(s)) ===\n",
           g_failures ? "FAILED" : "ALL PASS", g_failures);
    return g_failures ? 1 : 0;
}
