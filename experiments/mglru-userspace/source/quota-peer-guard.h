// SPDX-License-Identifier: GPL-2.0
/* Isolated, idle two-node guest. No daemon and no reclaim request. */
#include <sys/stat.h>

static int peer_bind(int ctl, int cg, int nid)
{
	struct up_node_bind req = { .cgfd = cg, .nid = nid };

	return ioctl(ctl, UP_PRE_BIND_NODE, &req);
}

static void peer_busy(int ctl, int cg, int nid, const char *why)
{
	check(peer_bind(ctl, cg, nid) == -1 && errno == EBUSY, why);
}

static int peer_open(int ctl, int cg, int nid, int commit, uint64_t *last)
{
	struct up_batch_offer q[UP_QUAD_WINDOWS];
	struct up_quad_reply reply = {};
	int fd = peer_bind(ctl, cg, nid);

	check(fd >= 0 && read(fd, q, sizeof(q)) == sizeof(q), "peer offers");
	check(q[0].seq > *last, "peer sequence reuse");
	for (unsigned i = 0; i < UP_QUAD_WINDOWS; i++) {
		check(q[i].seq == q[0].seq + i && q[i].count == 512 && q[i].limit == 384,
		      "peer offer shape");
		reply.masks[i].seq = q[i].seq;
		for (unsigned j = 0; j < 6; j++)
			reply.masks[i].mask[j] = UINT64_MAX;
	}
	*last = q[UP_QUAD_WINDOWS - 1].seq;
	if (commit) {
		/* Keep all nominations live, unlike an all-zero table. */
		reply.anon[1] = 1;
		for (unsigned i = 1; i <= 512; i++)
			reply.age[i] = reply.age_anon[i] = (i + 1) / 2;
		check(write(fd, &reply, sizeof(reply)) == sizeof(reply), "peer commit");
	}
	return fd;
}

static void peer_retire(int fd)
{
	struct up_proactive_result r, again;
	const struct up_quad_result *q = &r.base.quad;
	const struct up_pre_stats *s[] = {
		&q->tri.base.anon, &q->tri.base.file, &q->tri.active, &q->active_anon
	};

	check(!ioctl(fd, UP_PRE_PROACTIVE_RETIRE, &r) &&
	      !ioctl(fd, UP_PRE_PROACTIVE_RETIRE, &again) &&
	      !memcmp(&r, &again, sizeof(r)) && !q->tri.base.count &&
	      !q->tri.base.overflow && !r.base.calls, "peer stable retirement");
	for (unsigned i = 0; i < 4; i++)
		check(s[i]->selected == 1536 && s[i]->queued == 1536 && !s[i]->dropped &&
		      !s[i]->taken && !s[i]->isolated && !s[i]->reclaimed && !s[i]->fallback &&
		      !s[i]->kswapd && !s[i]->direct && !r.proactive[i], "peer idle totals");
}

static void peer_guards(int ctl, int cg)
{
	static const char other[] = "/sys/fs/cgroup/peer-guard-empty";
	uint64_t last = 0;
	int sibling;

	check(!mkdir(other, 0755), "peer sibling");
	sibling = open(other, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	check(sibling >= 0 && peer_bind(ctl, sibling, 1) == -1 && errno == EAGAIN,
	      "empty sibling baseline");
	for (int first = 0; first < 2; first++) {
		int second = 1 - first;
		int a = peer_open(ctl, cg, first, 1, &last);

		peer_busy(ctl, cg, first, "same node, only one live");
		peer_busy(ctl, sibling, second, "other memcg");
		int b = peer_open(ctl, cg, second, 0, &last);

		check(!close(b), "close uncommitted peer first");
		peer_busy(ctl, cg, first, "original survived");
		b = peer_open(ctl, cg, second, 1, &last);
		int alias = dup(a);

		check(alias >= 0 && !close(a), "close original descriptor");
		peer_busy(ctl, cg, first, "dup owns live ticket");
		check(!close(alias), "close primary first");
		peer_busy(ctl, cg, second, "promoted peer");
		a = peer_open(ctl, cg, first, 1, &last);
		peer_retire(b);
		peer_busy(ctl, cg, second, "retired fd still counts");
		check(!close(b), "close retired primary");
		peer_busy(ctl, cg, first, "promotion after retire");
		b = peer_open(ctl, cg, second, 1, &last);
		check(!close(b), "close committed peer first");
		peer_busy(ctl, cg, first, "primary still live");
		peer_retire(a);
		peer_busy(ctl, cg, second, "last retired fd still counts");
		check(!close(a), "last put");
		printf("MIX_PEER_GUARD first=%d binds=5 busy=9 retired=2 last=%llu\n",
		       first, (unsigned long long)last);
	}
	check(peer_bind(ctl, sibling, 0) == -1 && errno == EAGAIN, "peer slots released");
	check(!close(sibling) && !rmdir(other), "remove peer sibling");
}
