// SPDX-License-Identifier: GPL-2.0
/* Diagnostic boots only. One stack and at most 16 observations per
 * call site. No addresses, PFNs or swap keys in the event payload.
 * Call only outside LRU, page-table, registry and notifier spinlocks.
 */
#ifdef CONFIG_UPAGER_MGLRU
static DEFINE_STATIC_KEY_FALSE(ub_trace_paths);

static int __init ub_trace_paths_setup(char *arg)
{
	if (!strcmp(arg, "1")) {
		static_branch_enable(&ub_trace_paths);
		pr_info("UP_PATH enabled=1 limit=16\n");
	}
	return 1;
}
__setup("upager_reclaim_trace=", ub_trace_paths_setup);

#define ub_path(when, fmt, ...) do {						\
	if (static_branch_unlikely(&ub_trace_paths) && (when)) {			\
		static atomic_t remaining = ATOMIC_INIT(16);			\
		int left = atomic_dec_if_positive(&remaining);			\
										\
		if (left >= 0) {						\
			pr_info("UP_PATH fn=%s sample=%d " fmt "\n",		\
				__func__, 16 - left, ##__VA_ARGS__);		\
			if (left == 15)						\
				dump_stack();					\
		}								\
	}									\
} while (0)
#else
#define ub_path(when, fmt, ...) do { } while (0)
#endif
