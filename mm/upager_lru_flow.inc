// SPDX-License-Identifier: GPL-2.0
/* Direct calls in vmscan only. The inline LRU wrappers have other callers. */
enum up_flow_event {
	UF_FILL, UF_DRAIN, UF_ISOLATE, UF_FAILED, UF_COLD, UF_CONTENDED,
	UF_SPECIAL, UF_SINGLE, UF_WALK, UF_ADJACENT, UF_FOREIGN, UF_LARGE,
	UF_COUNT
};

#ifdef CONFIG_UPAGER_MGLRU
static DEFINE_STATIC_KEY_FALSE(up_flow_enabled);
static DEFINE_MUTEX(up_flow_mutex);
static atomic64_t up_flow_cgid = ATOMIC64_INIT(0);
static atomic64_t up_flow_counts[UF_COUNT];
static bool up_flow_closed;

static int __init up_flow_setup(char *arg)
{
	if (!strcmp(arg, "1"))
		static_branch_enable(&up_flow_enabled);
	return 1;
}
__setup("upager_lru_flow=", up_flow_setup);

/* Take no additional folio or css references. The caller is still in the
 * original LRU or PTE critical section. Only the debugfs reader may sleep.
 */
static noinline void up_flow_record(struct lruvec *lruvec, struct folio *folio,
				    enum up_flow_event event, unsigned int adjacent)
{
	struct mem_cgroup *memcg = lruvec_memcg(lruvec);
	u64 id, owner;

	if (!memcg || mem_cgroup_is_root(memcg) || !folio_is_file_lru(folio))
		return;
	rcu_read_lock();
	if (READ_ONCE(up_flow_closed))
		goto out;

	id = cgroup_id(memcg->css.cgroup);
	owner = atomic64_read(&up_flow_cgid);
	if (!owner)
		owner = atomic64_cmpxchg(&up_flow_cgid, 0, id);
	if (owner && owner != id) {
		atomic64_inc(&up_flow_counts[UF_FOREIGN]);
		goto out;
	}
	if (folio_test_large(folio))
		atomic64_inc(&up_flow_counts[UF_LARGE]);
	atomic64_inc(&up_flow_counts[event]);
	if (adjacent)
		atomic64_add(adjacent, &up_flow_counts[UF_ADJACENT]);
out:
	rcu_read_unlock();
}

static int up_flow_show(struct seq_file *m, void *v)
{
	static char line[512];
	static const char * const names[UF_COUNT] = {
		"fill_add", "drain_del", "isolate_del", "failed", "cold",
		"contended", "special", "single", "walk", "adjacent", "foreign", "large"
	};
	int i, len;

	mutex_lock(&up_flow_mutex);
	if (!up_flow_closed) {
		WRITE_ONCE(up_flow_closed, true);
		synchronize_rcu();
		len = scnprintf(line, sizeof(line), "UP_LRU_FLOW cgid=%llu",
				(u64)atomic64_read(&up_flow_cgid));
		for (i = 0; i < UF_COUNT; i++)
			len += scnprintf(line + len, sizeof(line) - len, " %s=%llu",
					 names[i], (u64)atomic64_read(&up_flow_counts[i]));
		scnprintf(line + len, sizeof(line) - len, "\n");
		pr_info("%s", line);
	}
	seq_puts(m, line);
	mutex_unlock(&up_flow_mutex);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(up_flow);
#endif

static __always_inline bool up_flow_return(struct lruvec *lruvec, struct folio *folio,
					   enum up_flow_event event, bool result,
					   unsigned int adjacent)
{
#ifdef CONFIG_UPAGER_MGLRU
	if (static_branch_unlikely(&up_flow_enabled))
		up_flow_record(lruvec, folio, event, adjacent);
#endif
	return result;
}
