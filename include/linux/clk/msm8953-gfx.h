/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_CLK_MSM8953_GFX_H
#define _LINUX_CLK_MSM8953_GFX_H

#if defined(CONFIG_ARCH_MSM8953) && defined(CONFIG_COMMON_CLK_MSM)
void msm8953_gfx_trace_power(void);
#else
static inline void msm8953_gfx_trace_power(void) {}
#endif

#endif
