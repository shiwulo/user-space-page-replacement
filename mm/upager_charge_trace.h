/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MM_UPAGER_CHARGE_TRACE_H
#define MM_UPAGER_CHARGE_TRACE_H

#include <linux/jump_label.h>

#ifdef CONFIG_UPAGER_MGLRU
DECLARE_STATIC_KEY_FALSE(upager_trace_max);
#endif

#endif
