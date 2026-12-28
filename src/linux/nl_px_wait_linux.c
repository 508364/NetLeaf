/*
 * nl_px_wait_linux.c - Linux 平台 fd 等待实现（poll）
 *
 * 平台专属实现：Linux 走 poll()，无 FD_SETSIZE 上限。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "common/nl_px_wait_posix.inc.c"