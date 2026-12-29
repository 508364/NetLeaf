#ifndef _WIN32
#error "This file should only be compiled on Windows"
#endif

#include "netleaf.h"
#include "common/netleaf_encoding_common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <winnls.h>

static int get_codepage_from_encoding(const char* encoding) {
    if (!encoding) return CP_UTF8;

    if (strcmp(encoding, "UTF-8") == 0 || strcmp(encoding, "utf-8") == 0) {
        return CP_UTF8;
    } else if (strcmp(encoding, "GBK") == 0 || strcmp(encoding, "gbk") == 0) {
        return 936;
    } else if (strcmp(encoding, "GB2312") == 0 || strcmp(encoding, "gb2312") == 0) {
        return 936;
    } else if (strcmp(encoding, "GB18030") == 0 || strcmp(encoding, "gb18030") == 0) {
        return 54936;
    } else if (strcmp(encoding, "Big5") == 0 || strcmp(encoding, "big5") == 0) {
        return 950;
    } else if (strcmp(encoding, "ISO-8859-1") == 0 || strcmp(encoding, "iso-8859-1") == 0) {
        return 28591;
    } else if (strcmp(encoding, "US-ASCII") == 0 || strcmp(encoding, "us-ascii") == 0) {
        return 20127;
    } else if (strcmp(encoding, "UTF-16") == 0 || strcmp(encoding, "utf-16") == 0) {
        return 1200;
    }

    return CP_UTF8;
}

// 控制台输出（自动转换编码）
NL_API void nl_encoding_console_output(const char* text, const char* encoding) {
    nl_encoding_module_init();

    if (!text || !encoding) return;

    // 如果只有ASCII字符，直接输出
    if (!nl_encoding_needs_conversion(text, strlen(text))) {
        printf("%s", text);
        fflush(stdout);
        return;
    }

    // 获取控制台编码
    UINT console_cp = GetConsoleOutputCP();
    const char* console_enc = NULL;

    switch (console_cp) {
        case 936: console_enc = "GBK"; break;
        case 950: console_enc = "Big5"; break;
        case 65001: console_enc = "UTF-8"; break;
        default: console_enc = "GBK";
    }

    // 转换编码后输出
    char* converted = nl_encoding_convert(text, strlen(text), encoding, console_enc);
    if (converted) {
        printf("%s", converted);
        free(converted);
    } else {
        printf("%s", text);
    }
    fflush(stdout);
}

NL_API char* nl_encoding_convert(const char* input, size_t input_len,
                                 const char* source_encoding, const char* target_encoding) {
    if (!input || !source_encoding || !target_encoding) {
        return NULL;
    }

    // 智能优化：仅对非ASCII字符进行转码
    if (!nl_encoding_needs_conversion(input, input_len)) {
        char* result = (char*)malloc(input_len + 1);
        if (result) {
            memcpy(result, input, input_len);
            result[input_len] = '\0';
        }
        return result;
    }

    // 源编码和目标编码相同，直接复制
    if (strcmp(source_encoding, target_encoding) == 0) {
        char* result = (char*)malloc(input_len + 1);
        if (result) {
            memcpy(result, input, input_len);
            result[input_len] = '\0';
        }
        return result;
    }

    int src_cp = get_codepage_from_encoding(source_encoding);
    int dst_cp = get_codepage_from_encoding(target_encoding);

    // 统一走 源代码页 -> UTF-16 -> 目标代码页；三个原分支逻辑相同，
    // 仅比较对象不同，收敛为单一路径。
    int wchar_len = MultiByteToWideChar(src_cp, 0, input, (int)input_len, NULL, 0);
    if (wchar_len == 0) {
        return NULL;
    }

    wchar_t* wbuffer = (wchar_t*)malloc((wchar_len + 1) * sizeof(wchar_t));
    if (!wbuffer) {
        return NULL;
    }

    if (MultiByteToWideChar(src_cp, 0, input, (int)input_len,
                            wbuffer, wchar_len) == 0) {
        free(wbuffer);
        return NULL;
    }

    int dst_len = WideCharToMultiByte(dst_cp, 0, wbuffer, wchar_len,
                                      NULL, 0, NULL, NULL);
    if (dst_len == 0) {
        free(wbuffer);
        return NULL;
    }

    char* output = (char*)malloc(dst_len + 1);
    if (!output) {
        free(wbuffer);
        return NULL;
    }

    if (WideCharToMultiByte(dst_cp, 0, wbuffer, wchar_len,
                            output, dst_len, NULL, NULL) == 0) {
        free(wbuffer);
        free(output);
        return NULL;
    }

    free(wbuffer);
    output[dst_len] = '\0';
    return output;
}

NL_API const char* nl_encoding_get_system_default(void) {
    UINT cp = GetACP();

    switch (cp) {
        case 936:
            return "GBK";
        case 950:
            return "Big5";
        case 65001:
            return "UTF-8";
        case 20127:
            return "US-ASCII";
        case 28591:
            return "ISO-8859-1";
        case 54936:
            return "GB18030";
        default:
            return "GBK";
    }
}
