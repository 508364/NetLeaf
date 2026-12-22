/*
 * 平台编码实现共用辅助接口。
 *
 * 仅用于 netleaf_core 内部：各平台 netleaf_encoding_*.c 保留真实差异的
 * 转码后端、控制台输出和系统默认编码查询；纯逻辑公共部分在
 * nl_encoding_common.c 中维护。
 */
#ifndef NETLEAF_ENCODING_COMMON_H
#define NETLEAF_ENCODING_COMMON_H

#include <stddef.h>

int nl_encoding_needs_conversion(const char* input, size_t input_len);
void nl_encoding_module_init(void);

#endif /* NETLEAF_ENCODING_COMMON_H */
