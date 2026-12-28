/*
 * nl_px_wait_macos.c - macOS 平台 fd 等待实现（poll）
 *
 * 平台专属实现：macOS 走 poll()，无 FD_SETSIZE 上限。
 */
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#include "common/nl_px_wait_posix.inc.c"