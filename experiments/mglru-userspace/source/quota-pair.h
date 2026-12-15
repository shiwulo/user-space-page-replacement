// SPDX-License-Identifier: GPL-2.0
/* Two node-specific daemons. The controller observes complete log records
 * and keeps both live through the same memory.reclaim write.
 */
static const char *const pair_logs[2] = { "/quota-0.log", "/quota-1.log" };

static unsigned staged_in(const char *path, int side, int scope)
{
	char line[1024];
	unsigned staged = 0, retired = 0, done = 0;
	int node = -1, nid = scope && !split_nodes ? 0 : side;
	FILE *f = fopen(path, "r");

	check(f != NULL, "pair log");
	while (fgets(line, sizeof(line), f)) {
		unsigned gen;

		if (!strchr(line, '\n'))
			break;
		if (sscanf(line, scope ? "QD_SCOPE nid=%d" : "QD_NODE nid=%d", &node) == 1) {
			check(node == nid, "pair node");
		} else if (sscanf(line, "QD_STAGED gen=%u", &gen) == 1) {
			check(node == nid && gen == staged + 1 && gen <= 2U + shift_heat + renewal && staged == done,
			      "pair generation");
			staged++;
		} else if (sscanf(line, "QD_RETIRE gen=%u", &gen) == 1) {
			check(retired == done && gen == retired + 1 && staged == gen &&
			      gen <= 1U + shift_heat + renewal && strstr(line, " reason=timer "),
			      "pair premature retirement");
			retired++;
		} else if (sscanf(line, "QD_DONE gen=%u", &gen) == 1) {
			check(gen == done + 1 && retired == gen, "pair idle completion");
			done++;
		} else if (!strncmp(line, "QD_STOP ", 8)) {
			check(0, "pair premature stop");
		}
	}
	check(!ferror(f) && !fclose(f), "pair log read");
	return staged;
}

static unsigned ticket_staged(int side, int scope)
{
	return staged_in(pair_logs[side], side, scope);
}

static unsigned pair_staged(int nid)
{
	return ticket_staged(nid, 0);
}

static void pair_wave(int ctl, int cg, int first, int asymmetric)
{
	int second = 1 - first;
	uint64_t start = stamp_ns();
	pid_t a = launch_quota(asymmetric ? "proactive-aa-full" : "proactive-half", 1, first, pair_logs[first]);

	/* Do not wait for the idle refresh before starting the peer. Each
	 * daemon refreshes after 1400 ms, starting at bind, not log output.
	 */
	while (!pair_staged(first)) {
		check(stamp_ns() - start < UINT64_C(500000000), "pair first bind");
		usleep(2000);
	}
	pid_t b = launch_quota("proactive-half", 1, second, pair_logs[second]);

	for (;;) {
		unsigned n = pair_staged(first), m = pair_staged(second);

		/* The first timer refresh cannot end before ~2800 ms. Leave
		 * at least half a second for the checks and pressure write.
		 */
		check(stamp_ns() - start < UINT64_C(2200000000), "pair refresh skew");
		if (n == 2 && m == 2)
			break;
		usleep(5000);
	}
	for (unsigned i = 0; i < 2; i++) {
		struct up_node_bind req = { .cgfd = cg, .nid = i ? second : first };

		check(ioctl(ctl, UP_PRE_BIND_NODE, &req) == -1 && errno == EBUSY, "pair duplicate");
	}
	check(pair_staged(first) == 2 && pair_staged(second) == 2, "pair live");
	check(sched_getcpu() == 0, "pair CPU");
	printf("MIX_PAIR first=%d busy=2\n", first);
	int saved = proactive_send();
	unsigned long current = value(CG "memory.current");
	/* Send both stops before joining either task or printing serial data. */
	int stop_a = kill(a, SIGTERM);
	int stop_b = kill(b, SIGTERM);

	check(!stop_a && !stop_b, "pair stop");
	report_quota(a, current, pair_logs[first]);
	report_quota(b, current, pair_logs[second]);
	errno = saved;
	check(!saved, "pair memory.reclaim");
	wait_idle();
	proactive_counts(1);
}
