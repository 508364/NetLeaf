/*
 * 编码模块公共层。
 *
 * 原 Linux/macOS/Windows 三份 netleaf_encoding_*.c 中，编码探测、中文
 * 判断/转换和 HTML/JSON/TOML/Vue/内联/日志转换包装完全同构；现统一
 * 收敛到本文件。平台文件只保留：
 *   - nl_encoding_convert() 的真实转码后端；
 *   - nl_encoding_console_output() 的控制台行为；
 *   - nl_encoding_get_system_default() 的系统编码查询。
 */
#include "netleaf.h"
#include "netleaf_encoding_common.h"

#include <stdlib.h>
#include <string.h>

/* TSan 同类修复（5k）：console_output 等入口可被多线程并发调用，
 * init/cleanup/查询对标志的读写改为原子（幂等置位，语义不变）。 */
static int g_encoding_module_loaded = 0;

int nl_encoding_needs_conversion(const char* input, size_t input_len) {
    for (size_t i = 0; i < input_len; i++) {
        if ((unsigned char)input[i] > 127) {
            return 1;
        }
    }
    return 0;
}

void nl_encoding_module_init(void) {
    __atomic_store_n(&g_encoding_module_loaded, 1, __ATOMIC_RELEASE);
}

static void encoding_module_cleanup(void) {
    __atomic_store_n(&g_encoding_module_loaded, 0, __ATOMIC_RELEASE);
}

static char* encoding_copy(const char* input, size_t len) {
    char* result = (char*)malloc(len + 1);
    if (result) {
        memcpy(result, input, len);
        result[len] = '\0';
    }
    return result;
}

/* 从 UTF-8 文本转到目标编码；纯 ASCII 输入直接复制，避免后端调用。 */
static char* encoding_convert_utf8(const char* input, size_t len,
                                   const char* target_encoding) {
    nl_encoding_module_init();
    if (!nl_encoding_needs_conversion(input, len)) {
        return encoding_copy(input, len);
    }
    return nl_encoding_convert(input, len, "UTF-8", target_encoding);
}

static int is_valid_utf8(const char* input, size_t len) {
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)input[i];

        if (c < 0x80) {
            i++;
        } else if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= len) return 0;
            if ((input[i + 1] & 0xC0) != 0x80) return 0;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= len) return 0;
            if ((input[i + 1] & 0xC0) != 0x80 ||
                (input[i + 2] & 0xC0) != 0x80) return 0;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= len) return 0;
            if ((input[i + 1] & 0xC0) != 0x80 ||
                (input[i + 2] & 0xC0) != 0x80 ||
                (input[i + 3] & 0xC0) != 0x80) return 0;
            i += 4;
        } else {
            return 0;
        }
    }
    return 1;
}

static int is_valid_gbk(const char* input, size_t len) {
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)input[i];

        if (c < 0x80) {
            i++;
        } else {
            if (i + 1 >= len) return 0;
            unsigned char c2 = (unsigned char)input[i + 1];

            if ((c >= 0x81 && c <= 0xFE) &&
                (c2 >= 0x40 && c2 <= 0xFE && c2 != 0x7F)) {
                i += 2;
            } else {
                return 0;
            }
        }
    }
    return 1;
}

static int is_valid_big5(const char* input, size_t len) {
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)input[i];

        if (c < 0x80) {
            i++;
        } else {
            if (i + 1 >= len) return 0;
            unsigned char c2 = (unsigned char)input[i + 1];

            if ((c >= 0x81 && c <= 0xFE) && (c2 >= 0x40 && c2 <= 0xFE)) {
                i += 2;
            } else {
                return 0;
            }
        }
    }
    return 1;
}

NL_API const char* nl_encoding_detect(const char* input, size_t input_len) {
    if (!input || input_len == 0) {
        return NULL;
    }

    int has_non_ascii = 0;
    for (size_t i = 0; i < input_len; i++) {
        if ((unsigned char)input[i] > 127) {
            has_non_ascii = 1;
            break;
        }
    }

    if (!has_non_ascii) {
        return "US-ASCII";
    }
    if (is_valid_utf8(input, input_len)) {
        return "UTF-8";
    }
    if (is_valid_gbk(input, input_len)) {
        return "GBK";
    }
    if (is_valid_big5(input, input_len)) {
        return "Big5";
    }
    return "UTF-8";
}

NL_API char* nl_encoding_html_convert(const char* html, size_t html_len,
                                      const char* target_encoding) {
    return encoding_convert_utf8(html, html_len, target_encoding);
}

NL_API char* nl_encoding_json_convert(const char* json, size_t json_len,
                                      const char* target_encoding) {
    return encoding_convert_utf8(json, json_len, target_encoding);
}

NL_API char* nl_encoding_toml_convert(const char* toml, size_t toml_len,
                                      const char* target_encoding) {
    return encoding_convert_utf8(toml, toml_len, target_encoding);
}

NL_API char* nl_encoding_vue_convert(const char* vue_code, size_t vue_len,
                                     const char* target_encoding) {
    return encoding_convert_utf8(vue_code, vue_len, target_encoding);
}

NL_API char* nl_encoding_inline_convert(const char* code, size_t code_len,
                                        const char* target_encoding) {
    return encoding_convert_utf8(code, code_len, target_encoding);
}

NL_API char* nl_encoding_log_convert(const char* log, size_t log_len,
                                     const char* target_encoding) {
    return encoding_convert_utf8(log, log_len, target_encoding);
}

NL_API int nl_encoding_is_module_loaded(void) {
    return __atomic_load_n(&g_encoding_module_loaded, __ATOMIC_ACQUIRE);
}

NL_API void nl_encoding_unload_module(void) {
    encoding_module_cleanup();
}

NL_API int nl_encoding_is_simplified_chinese(const char* input, size_t input_len) {
    if (!input || input_len == 0) return 0;

    for (size_t i = 0; i < input_len; i++) {
        unsigned char c = (unsigned char)input[i];
        if (c >= 0xE4 && c <= 0xE9) {
            unsigned char c2 = (i + 1 < input_len)
                               ? (unsigned char)input[i + 1] : 0;
            if ((c == 0xE4 && c2 >= 0xB8) ||
                (c >= 0xE5 && c <= 0xE8) ||
                (c == 0xE9 && c2 <= 0x8A)) {
                return 1;
            }
        }
    }
    return 0;
}

NL_API int nl_encoding_is_traditional_chinese(const char* input, size_t input_len) {
    if (!input || input_len == 0) return 0;

    for (size_t i = 0; i < input_len; i++) {
        unsigned char c = (unsigned char)input[i];
        if (c >= 0xE6 && c <= 0xE9) {
            unsigned char c2 = (i + 1 < input_len)
                               ? (unsigned char)input[i + 1] : 0;
            if ((c == 0xE6 && c2 >= 0xB0) ||
                (c == 0xE7) || (c == 0xE8) ||
                (c == 0xE9 && c2 >= 0x8C)) {
                return 1;
            }
        }
    }
    return 0;
}

NL_API char* nl_encoding_chinese_convert(const char* input, size_t input_len,
                                         int to_traditional) {
    nl_encoding_module_init();
    if (!input || input_len == 0) {
        return NULL;
    }

    if (to_traditional) {
        if (!nl_encoding_is_simplified_chinese(input, input_len)) {
            return encoding_copy(input, input_len);
        }
    } else {
        if (!nl_encoding_is_traditional_chinese(input, input_len)) {
            return encoding_copy(input, input_len);
        }
    }

    if (to_traditional) {
        char* gbk = nl_encoding_convert(input, input_len, "UTF-8", "GBK");
        if (!gbk) return NULL;

        char* big5 = nl_encoding_convert(gbk, strlen(gbk), "GBK", "Big5");
        free(gbk);
        if (!big5) return NULL;

        char* utf8 = nl_encoding_convert(big5, strlen(big5), "Big5", "UTF-8");
        free(big5);
        return utf8;
    } else {
        char* big5 = nl_encoding_convert(input, input_len, "UTF-8", "Big5");
        if (!big5) return NULL;

        char* gbk = nl_encoding_convert(big5, strlen(big5), "Big5", "GBK");
        free(big5);
        if (!gbk) return NULL;

        char* utf8 = nl_encoding_convert(gbk, strlen(gbk), "GBK", "UTF-8");
        free(gbk);
        return utf8;
    }
}
