/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_J8_BOOT_TRACE_H
#define _LINUX_J8_BOOT_TRACE_H

#include <linux/init.h>

#ifdef J8_START_KERNEL_TRACE
void __init j8_boot_checkpoint(const char *stage);
#else
static inline void j8_boot_checkpoint(const char *stage) {}
#endif

#endif
