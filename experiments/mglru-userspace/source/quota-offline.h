// SPDX-License-Identifier: GPL-2.0
/* Run only inside a fresh guest. Preserve the old directory descriptor and
 * both offers across removal so a name match cannot stand in for identity.
 */
static int scope_offline(int ctl, int cg[2], struct dual_worker w[2], unsigned gone)
{
	struct up_quad_reply q[2] = {};
	struct up_proactive_result r;
	struct up_batch_offer offer[UP_QUAD_WINDOWS];
	struct stat old, fresh;
	int fd[2];
	unsigned live = 1 - gone;
	char pid[32];

	for (unsigned i = 0; i < 2; i++) {
		fd[i] = scope_bind(ctl, cg[i], UP_PRE_BIND_SCOPE);
		check(fd[i] >= 0 && read(fd[i], offer, sizeof(offer)) == sizeof(offer),
		      "sibling offer");
		for (unsigned j = 0; j < UP_QUAD_WINDOWS; j++) {
			check(offer[j].limit >= 384 && offer[j].count >= 384, "scope capacity");
			q[i].masks[j].seq = offer[j].seq;
			memset(q[i].masks[j].mask, 0xff, 6 * sizeof(__u64));
		}
		for (unsigned b = 1; b <= 512; b++) {
			q[i].age[b] = q[i].age_anon[b] = (b + 1) / 2;
			if (b >= 2) {
				q[i].anon[b] = b / 2;
				q[i].file[b] = b - b / 2;
			}
		}
	}
	check(!fstat(cg[gone], &old), "old identity");
	snprintf(pid, sizeof(pid), "%d", w[gone].pid);
	control("/sys/fs/cgroup/cgroup.procs", pid);
	check(!rmdir(scope_group[gone]) && !mkdir(scope_group[gone], 0755) &&
	      !stat(scope_group[gone], &fresh) && old.st_ino != fresh.st_ino, "recreate group");
	check(write(fd[gone], &q[gone], sizeof(q[0])) < 0 && errno == ESTALE,
	      "offline old offer");
	check(ioctl(fd[gone], UP_PRE_PROACTIVE_RETIRE, &r) < 0 && errno == EINVAL &&
	      !close(fd[gone]), "uncommitted old offer");
	check(write(fd[live], &q[gone], sizeof(q[0])) < 0 && errno == ESTALE,
	      "wrong sibling sequence");
	check(write(fd[live], &q[live], sizeof(q[0])) == sizeof(q[0]), "surviving offer");
	int replacement = open(scope_group[gone], O_DIRECTORY | O_RDONLY | O_CLOEXEC);

	check(replacement >= 0 && scope_bind(ctl, replacement, UP_PRE_BIND_SCOPE) < 0 &&
	      errno == EAGAIN && !close(replacement), "empty replacement");
	check(!ioctl(fd[live], UP_PRE_PROACTIVE_RETIRE, &r) && !r.base.quad.tri.base.count &&
	      !r.base.calls && !close(fd[live]), "survivor retire");
	const struct up_pre_stats *stats[] = { &r.base.quad.tri.base.anon, &r.base.quad.tri.base.file,
					       &r.base.quad.tri.active, &r.base.quad.active_anon };
	for (unsigned i = 0; i < 4; i++)
		check(stats[i]->selected == 1536 && stats[i]->queued == 1536 &&
		      !stats[i]->taken && !r.proactive[i], "survivor balance");
	printf("MIX_OFFLINE removed=%u old=%llu fresh=%llu stale=2 empty=11 survivor=%u seq0=%llu seq1=%llu queued=6144\n",
	       gone, (unsigned long long)old.st_ino, (unsigned long long)fresh.st_ino,
	       live, (unsigned long long)q[0].masks[0].seq, (unsigned long long)q[1].masks[0].seq);
	for (unsigned i = 0; i < 2; i++) {
		signal_fd(w[i].resume);
		check(join(w[i].pid) && !close(cg[i]), "offline content");
		printf("MIX_SCOPE_READ side=%u data_ok=1\n", i);
	}
	check(!close(ctl) && !rmdir(SCOPE_B), "offline cleanup");
	return 0;
}
