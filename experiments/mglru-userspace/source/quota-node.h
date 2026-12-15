// SPDX-License-Identifier: GPL-2.0
/* The two-node fixture pins its worker to the matching vCPU. Check
 * placement independently from the CPU affinity used to fault pages.
 */
static void node_placement(int nid, unsigned point)
{
	static const char *const names[] = {"inactive_anon", "inactive_file", "active_file", "active_anon"};
	char line[256], key[64], extra;
	FILE *f = fopen(CG "memory.numa_stat", "r");
	unsigned seen = 0;
	unsigned long n[2];

	check(f != NULL, "node stats");
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%63s N0=%lu N1=%lu %c", key, &n[0], &n[1], &extra) != 3)
			continue;
		for (unsigned k = 0; k < 4; k++) {
			if (strcmp(names[k], key))
				continue;
			printf("MIX_NODE point=%u class=%u nid=%d local=%lu remote=%lu\n",
			       point, k, nid, n[nid], n[1 - nid]);
			check(!(seen & (1U << k)) && n[nid] && !n[1 - nid], "node placement");
			seen |= 1U << k;
		}
	}
	check(seen == 15 && feof(f) && !ferror(f) && !fclose(f), "two-node stats");
}

static void node_bind_guards(int ctl, int cg, int nid)
{
	struct up_node_bind req = { .cgfd = cg, .nid = UINT32_MAX };

	check(ioctl(ctl, UP_PRE_BIND_PROACTIVE, &cg) < 0 && errno == EOPNOTSUPP, "implicit node");
	check(ioctl(ctl, UP_PRE_BIND_NODE, &req) < 0 && errno == EINVAL, "node range");
	req.nid = 2;
	check(ioctl(ctl, UP_PRE_BIND_NODE, &req) < 0 && errno == ENODEV, "node offline");
	req.nid = nid;
	req.reserved[1] = 1;
	check(ioctl(ctl, UP_PRE_BIND_NODE, &req) < 0 && errno == EINVAL, "reserved node");
}

static void node_guards(int ctl, int cg, int nid)
{
	struct up_node_bind req = { .cgfd = cg };

	node_bind_guards(ctl, cg, nid);
	req.nid = 1 - nid;
	check(ioctl(ctl, UP_PRE_BIND_NODE, &req) < 0 && errno == EAGAIN, "empty node");
	printf("MIX_NODE_GUARDS nid=%d rejected=5\n", nid);
}
