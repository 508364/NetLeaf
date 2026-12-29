/*
 * POSIX 编码平台实现（Linux / Android / macOS 共用）。
 *
 * 真实转码后端按平台由 CMake 选择：
 *   - src/common/nl_encoding_iconv.c      Linux/macOS：iconv + nl_langinfo
 *   - src/android/encoding/netleaf_encoding_bionic.c Android（minSdk 21）：Bionic 回退
 *
 * 纯逻辑部分（编码探测、中文判断/转换、响应转换包装）在
 * src/common/nl_encoding_common.c；Windows 保留自己的 Win32 转码后端。
 */
#ifdef _WIN32
#error "This file should only be compiled on POSIX platforms"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netleaf.h"
#include "netleaf_encoding_backend.h"
#include "netleaf_encoding_common.h"

static void* create_iconv(const char* from, const char* to) {
    return nl_encoding_backend_open(from, to);
}

static int do_convert(void* cd, const char* input, size_t input_len,
                      char** output, size_t* output_len) {
    return nl_encoding_backend_convert(cd, input, input_len, output, output_len);
}

// 控制台输出（自动转换编码）
NL_API void nl_encoding_console_output(const char* text, const char* encoding) {
    nl_encoding_module_init();

    if (!text || !encoding) return;

    if (!nl_encoding_needs_conversion(text, strlen(text))) {
        printf("%s", text);
        return;
    }

    const char* console_enc = nl_encoding_get_system_default();
    char* converted = nl_encoding_convert(text, strlen(text), encoding, console_enc);
    if (converted) {
        printf("%s", converted);
        free(converted);
    } else {
        printf("%s", text);
    }
}

NL_API char* nl_encoding_convert(const char* input, size_t input_len,
                                 const char* source_encoding, const char* target_encoding) {
    if (!input || !source_encoding || !target_encoding) {
        return NULL;
    }

    // 智能优化：仅对非ASCII字符进行转码，减少性能开销
    if (!nl_encoding_needs_conversion(input, input_len)) {
        char* result = (char*)malloc(input_len + 1);
        if (result) {
            memcpy(result, input, input_len);
            result[input_len] = '\0';
        }
        return result;
    }

    if (strcmp(source_encoding, target_encoding) == 0) {
        char* result = (char*)malloc(input_len + 1);
        if (result) {
            memcpy(result, input, input_len);
            result[input_len] = '\0';
        }
        return result;
    }

    void* cd = create_iconv(source_encoding, target_encoding);
    if (!cd) {
        return NULL;
    }

    char* output = NULL;
    size_t output_len = 0;

    if (do_convert(cd, input, input_len, &output, &output_len) == 0) {
        return output;
    }

    return NULL;
}

NL_API const char* nl_encoding_get_system_default(void) {
    const char* lang = getenv("LANG");
    if (lang) {
        if (strstr(lang, "UTF-8") || strstr(lang, "utf-8")) {
            return "UTF-8";
        } else if (strstr(lang, "GBK") || strstr(lang, "gbk")) {
            return "GBK";
        } else if (strstr(lang, "GB2312") || strstr(lang, "gb2312")) {
            return "GB2312";
        } else if (strstr(lang, "BIG5") || strstr(lang, "big5")) {
            return "Big5";
        }
    }

    const char* codeset = nl_encoding_backend_default_codeset();
    if (codeset) {
        return codeset;
    }

    return "UTF-8";
}
