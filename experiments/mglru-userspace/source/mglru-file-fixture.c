// SPDX-License-Identifier: GPL-2.0
/* Isolated, disposable KVM guest test for userspace MGLRU file eviction
 * (mglru-file-cold0 / mglru-file-cold1) and UP_PRE_MGLRU_{APPLY,RESULT} controls.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/upager_batch.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define CG "/sys/fs/cgroup/pagerlab/"

enum {
	PAGE = 4096,
	TEST_PAGES = 64,
	HALF_PAGES = 32,
	TEST_LEN = TEST_PAGES * PAGE,
	DAEMON_REGION_FD = 3,
	SAMPLE_ROUNDS = 5,
	EVICT_BATCH = 8,
};

static void check(int ok, const char *why)
{
	if (!ok) {
		perror(why);
		exit(2);
	}
}

static void fail_msg(const char *msg)
{
	fprintf(stderr, "mglru-file-fixture FAIL: %s\n", msg);
	fflush(stderr);
	exit(1);
}

static void control(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n = (ssize_t)strlen(value);

	check(fd >= 0 && write(fd, value, (size_t)n) == n, path);
	close(fd);
}

static int join_child(pid_t pid)
{
	int status;

	check(waitpid(pid, &status, 0) == pid, "waitpid");
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static unsigned long counter(const char *path, const char *key)
{
	FILE *f = fopen(path, "r");
	char name[128];
	unsigned long value;

	check(f != NULL, path);
	while (fscanf(f, "%127s %lu", name, &value) == 2) {
		if (!strcmp(name, key)) {
			fclose(f);
			return value;
		}
	}
	fprintf(stderr, "missing counter %s\n", key);
	exit(2);
}

static uint64_t resident_mask(unsigned char *area)
{
	unsigned char vec[TEST_PAGES];
	uint64_t mask = 0;

	check(!mincore(area, TEST_LEN, vec), "mincore");
	for (unsigned i = 0; i < TEST_PAGES; i++)
		if (vec[i] & 1)
			mask |= UINT64_C(1) << i;
	return mask;
}

static unsigned char tag(size_t i)
{
	return (unsigned char)(1 + (i / PAGE * 13 + i / 251) % 251);
}

/* Surround an anonymous mapping with PROT_NONE guards so adjacent VMAs never merge. */
static unsigned char *alloc_guarded_anon(size_t len, void **guard_base, size_t *guard_len)
{
	size_t total = len + 2 * (size_t)PAGE;
	unsigned char *base = mmap(NULL, total, PROT_NONE,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	check(base != MAP_FAILED, "guard mmap");
	unsigned char *p = mmap(base + PAGE, len, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	check(p == base + PAGE, "anon mmap");
	*guard_base = base;
	*guard_len = total;
	return p;
}

static unsigned char *map_file_slice(int disk, off_t off, size_t len)
{
	unsigned char *p = mmap(NULL, len, PROT_READ, MAP_SHARED, disk, off);

	check(p != MAP_FAILED && !madvise(p, len, MADV_RANDOM), "file mmap");
	return p;
}

static void touch_pair(unsigned char *anon, unsigned char *file, off_t file_off,
		       unsigned char *scratch)
{
	for (size_t i = 0; i < TEST_LEN; i++)
		anon[i] = tag((size_t)file_off + i);
	for (size_t i = 0; i < TEST_LEN; i++)
		check(((volatile unsigned char *)file)[i] == tag((size_t)file_off + i), "file touch");
	check(resident_mask(anon) == UINT64_MAX && resident_mask(file) == UINT64_MAX, "resident");
	/* Drain per-CPU folio_batch onto memcg LRU lists without touching test PTEs. */
	check(!madvise(scratch, PAGE, MADV_COLD), "drain");
}

static int lift_fd_above(int fd, int min_fd)
{
	if (fd >= min_fd)
		return fd;
	int moved = fcntl(fd, F_DUPFD_CLOEXEC, min_fd);
	check(moved >= min_fd, "dupfd above target");
	close(fd);
	return moved;
}

/* Hand off stdin=0, stdout=1, region=DAEMON_REGION_FD with FD_CLOEXEC cleared,
 * immune to any fd reuse/collision with closed parent descriptors (e.g. ctl=3).
 */
static void handoff_daemon_fds(int in_fd, int out_fd, int reg_fd,
			       int close1, int close2, int close3, int close4)
{
	if (close1 >= 0)
		close(close1);
	if (close2 >= 0)
		close(close2);
	if (close3 >= 0)
		close(close3);
	if (close4 >= 0)
		close(close4);

	in_fd = lift_fd_above(in_fd, DAEMON_REGION_FD + 1);
	out_fd = lift_fd_above(out_fd, DAEMON_REGION_FD + 1);
	reg_fd = lift_fd_above(reg_fd, DAEMON_REGION_FD + 1);

	check(dup2(in_fd, 0) == 0, "dup2 stdin");
	check(dup2(out_fd, 1) == 1, "dup2 stdout");
	check(dup2(reg_fd, DAEMON_REGION_FD) == DAEMON_REGION_FD, "dup2 rfd");
	close(in_fd);
	close(out_fd);
	close(reg_fd);

	check(fcntl(0, F_GETFD) == 0 && fcntl(1, F_GETFD) == 0 &&
	      fcntl(DAEMON_REGION_FD, F_GETFD) == 0, "verify inherited fds");
}

static int create_bound_region(int ctl, unsigned char *anon, unsigned char *file)
{
	int rfd = ioctl(ctl, UP_PRE_REGION_CREATE);
	struct up_anon_region reg = { .start = (uintptr_t)anon, .pages = TEST_PAGES, .reserved = 0 };

	check(rfd >= 0, "region create");
	check(!ioctl(rfd, UP_PRE_REGION_SET, &reg), "region set anon");
	reg.start = (uintptr_t)file;
	check(!ioctl(rfd, UP_PRE_REGION_FILE_SET, &reg), "region set file");
	return rfd;
}

static void read_daemon_line(FILE *in, char *buf, size_t cap)
{
	check(fgets(buf, (int)cap, in) != NULL, "daemon eof");
	size_t len = strlen(buf);
	check(len > 0 && buf[len - 1] == '\n', "daemon partial line");
	buf[len - 1] = '\0';
}

/* Parse comma-separated slot list (file slots encoded as UP_MGLRU_PAGES + idx). */
static int parse_file_slots(const char *s, unsigned expected_count,
			    uint64_t *mask_out, unsigned *parsed_out)
{
	uint64_t mask = 0;
	unsigned n = 0;

	if (!strcmp(s, "-")) {
		*mask_out = 0;
		*parsed_out = 0;
		return expected_count == 0 ? 0 : -1;
	}
	const char *p = s;
	while (*p) {
		char *end = NULL;
		unsigned long slot;

		errno = 0;
		slot = strtoul(p, &end, 10);
		if (errno || end == p || (*end != ',' && *end != '\0'))
			return -1;
		if (slot < UP_MGLRU_PAGES || slot >= UP_MGLRU_PAGES + TEST_PAGES)
			return -1;
		unsigned idx = (unsigned)(slot - UP_MGLRU_PAGES);
		if (mask & (UINT64_C(1) << idx))
			return -1;
		mask |= UINT64_C(1) << idx;
		n++;
		if (*end == '\0')
			break;
		p = end + 1;
		if (*p == '\0')
			return -1;
	}
	*mask_out = mask;
	*parsed_out = n;
	return n == expected_count ? 0 : -1;
}

/* Independent region fd negative controls for UP_PRE_MGLRU_APPLY and UP_PRE_MGLRU_RESULT. */
static void run_apply_negatives(int ctl, int disk, unsigned char *scratch)
{
	void *guard = NULL;
	size_t guard_len = 0;
	unsigned char *anon = alloc_guarded_anon(TEST_LEN, &guard, &guard_len);
	unsigned char *file = map_file_slice(disk, TEST_LEN, TEST_LEN);
	struct up_mglru_epoch *ep = calloc(1, sizeof(*ep));
	struct up_mglru_result res, res2;
	struct up_mglru_apply req;
	uint32_t nid = 0;

	check(ep != NULL, "alloc neg epoch");
	touch_pair(anon, file, TEST_LEN, scratch);

	int rfd = create_bound_region(ctl, anon, file);

	/* RESULT and APPLY before ENABLE must fail with -EACCES. */
	check(ioctl(rfd, UP_PRE_MGLRU_RESULT, &res) == -1 && errno == EACCES,
	      "result before enable");
	memset(&req, 0, sizeof(req));
	req.seq = 1;
	req.count = 1;
	req.slot[0] = UP_MGLRU_PAGES;
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &req) == -1 && errno == EACCES,
	      "apply before enable");

	check(!ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid), "neg enable");

	/* RESULT before any APPLY must fail with -EAGAIN (both before and after EPOCH). */
	check(ioctl(rfd, UP_PRE_MGLRU_RESULT, &res) == -1 && errno == EAGAIN,
	      "result before epoch");

	struct up_mglru_query q = {
		.data = (uintptr_t)ep,
		.bytes = sizeof(*ep),
		.reserved = 0,
	};
	check(!ioctl(rfd, UP_PRE_MGLRU_EPOCH, &q) && ep->seq == 1, "neg epoch 1");
	check(ioctl(rfd, UP_PRE_MGLRU_RESULT, &res) == -1 && errno == EAGAIN,
	      "result before apply");

	/* Parameter errors: all must fail with -EINVAL and leave seq=1 unconsumed. */
	/* 1. count == 0 */
	memset(&req, 0, sizeof(req));
	req.seq = 1;
	req.count = 0;
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &req) == -1 && errno == EINVAL, "apply count 0");

	/* 2. count > UP_MGLRU_BATCH (33) */
	memset(&req, 0, sizeof(req));
	req.seq = 1;
	req.count = UP_MGLRU_BATCH + 1;
	for (unsigned i = 0; i < UP_MGLRU_BATCH; i++)
		req.slot[i] = (uint16_t)(UP_MGLRU_PAGES + i);
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &req) == -1 && errno == EINVAL, "apply count >32");

	/* 3. reserved != 0 */
	memset(&req, 0, sizeof(req));
	req.seq = 1;
	req.count = 1;
	req.reserved = 1;
	req.slot[0] = UP_MGLRU_PAGES;
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &req) == -1 && errno == EINVAL, "apply reserved");

	/* 4. out-of-range anon slot (64 >= TEST_PAGES) */
	memset(&req, 0, sizeof(req));
	req.seq = 1;
	req.count = 1;
	req.slot[0] = TEST_PAGES;
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &req) == -1 && errno == EINVAL, "apply oob anon");

	/* 5. out-of-range file slot (UP_MGLRU_PAGES + 64) */
	memset(&req, 0, sizeof(req));
	req.seq = 1;
	req.count = 1;
	req.slot[0] = UP_MGLRU_PAGES + TEST_PAGES;
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &req) == -1 && errno == EINVAL, "apply oob file");

	/* 6. out-of-range >= 2 * UP_MGLRU_PAGES */
	memset(&req, 0, sizeof(req));
	req.seq = 1;
	req.count = 1;
	req.slot[0] = 2 * UP_MGLRU_PAGES;
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &req) == -1 && errno == EINVAL, "apply oob max");

	/* 7. duplicate slot */
	memset(&req, 0, sizeof(req));
	req.seq = 1;
	req.count = 2;
	req.slot[0] = UP_MGLRU_PAGES + 1;
	req.slot[1] = UP_MGLRU_PAGES + 1;
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &req) == -1 && errno == EINVAL, "apply duplicate");

	/* 8. non-zero trailing slot beyond count */
	memset(&req, 0, sizeof(req));
	req.seq = 1;
	req.count = 1;
	req.slot[0] = UP_MGLRU_PAGES + 1;
	req.slot[1] = 1;
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &req) == -1 && errno == EINVAL, "apply trailing");

	/* 9. wrong seq (0 and 2) -> -ESTALE */
	memset(&req, 0, sizeof(req));
	req.seq = 0;
	req.count = 1;
	req.slot[0] = UP_MGLRU_PAGES;
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &req) == -1 && errno == ESTALE, "apply seq 0");

	req.seq = 2;
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &req) == -1 && errno == ESTALE, "apply seq 2");

	/* Rejected APPLY calls must not have populated RESULT or consumed seq=1. */
	check(ioctl(rfd, UP_PRE_MGLRU_RESULT, &res) == -1 && errno == EAGAIN,
	      "result still eagain");

	/* 10. One valid APPLY consumes seq=1; RESULT matches and is repeatable. */
	uint64_t before = resident_mask(file);
	check(before == UINT64_MAX, "neg before mask");
	memset(&req, 0, sizeof(req));
	req.seq = 1;
	req.count = 1;
	req.slot[0] = UP_MGLRU_PAGES;
	check(!ioctl(rfd, UP_PRE_MGLRU_APPLY, &req), "apply valid 1");

	memset(&res, 0xa5, sizeof(res));
	memset(&res2, 0x5a, sizeof(res2));
	check(!ioctl(rfd, UP_PRE_MGLRU_RESULT, &res), "result valid 1");
	check(!ioctl(rfd, UP_PRE_MGLRU_RESULT, &res2), "result repeat 1");
	check(res.seq == 1 && res.count == 1 && res.reserved == 0 &&
	      res.isolated == 1 && res.reclaimed == 1 && res.pageout == 0 && res.recent == 0 &&
	      !memcmp(&res, &res2, sizeof(res)), "result fields");
	uint64_t after = resident_mask(file);
	check((before & ~after) == UINT64_C(1), "neg evicted bit 0");

	/* 11. Re-sending APPLY with already-consumed seq=1 -> -ESTALE. */
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &req) == -1 && errno == ESTALE, "apply replay");

	/* 12. Epoch 2 + touch file[1] before APPLY -> kernel reports recent=1, isolated=0, reclaimed=0. */
	check(!ioctl(rfd, UP_PRE_MGLRU_EPOCH, &q) && ep->seq == 2, "neg epoch 2");
	__asm__ volatile("" ::: "memory");
	check(((volatile unsigned char *)file)[PAGE] == tag(TEST_LEN + PAGE), "touch recent");
	__asm__ volatile("" ::: "memory");
	memset(&req, 0, sizeof(req));
	req.seq = 2;
	req.count = 1;
	req.slot[0] = UP_MGLRU_PAGES + 1;
	check(!ioctl(rfd, UP_PRE_MGLRU_APPLY, &req), "apply recent");
	check(!ioctl(rfd, UP_PRE_MGLRU_RESULT, &res), "result recent");
	check(res.seq == 2 && res.count == 1 && res.isolated == 0 &&
	      res.reclaimed == 0 && res.pageout == 0 && res.recent == 1 &&
	      (resident_mask(file) & (UINT64_C(1) << 1)), "recent guard");

	/* 13. After REVOKE, APPLY -> -ESTALE. */
	check(!ioctl(rfd, UP_PRE_MGLRU_REVOKE), "neg revoke");
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &req) == -1 && errno == ESTALE, "apply revoked");

	printf("MGLRU_APPLY_NEG result_pre_enable=1 apply_pre_enable=1 result_pre_epoch=1 "
	       "result_pre_apply=1 count_zero=1 count_over=1 bad_reserved=1 oob_anon=1 "
	       "oob_file=1 oob_max=1 dup_slot=1 trailing_nonzero=1 bad_seq_zero=1 "
	       "bad_seq_future=1 result_still_eagain=1 apply_ok=1 result_repeat=1 "
	       "evicted_one=1 replay_estale=1 recent_blocked=1 revoke_estale=1\n");
	fflush(stdout);

	close(rfd);
	free(ep);
	munmap(file, TEST_LEN);
	munmap(guard, guard_len);
}

int main(int argc, char **argv)
{
	check(argc == 2 && (!strcmp(argv[1], "mglru-file-cold0") ||
			    !strcmp(argv[1], "mglru-file-cold1")), "usage");
	const char *mode = argv[1];
	int cold1 = !strcmp(mode, "mglru-file-cold1");
	unsigned hot_start = cold1 ? 0 : HALF_PAGES;
	uint64_t cold_mask = cold1 ? UINT64_C(0xffffffff00000000) : UINT64_C(0x00000000ffffffff);
	uint64_t hot_mask = ~cold_mask;

	cpu_set_t cpus;
	unsigned char *scratch = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
				      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check(scratch != MAP_FAILED, "scratch");
	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	check(!sched_setaffinity(0, sizeof(cpus), &cpus), "pin cpu0");
	*(volatile unsigned char *)scratch = 1;

	/* Owner enters non-root target cgroup before touching working set and enabling MGLRU. */
	control(CG "cgroup.procs", "0");

	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	int disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	check(ctl >= 0 && disk >= 0, "open devices");

	/* Primary working set: 64 private anon + 64 read-only MAP_SHARED /dev/vdb pages. */
	void *guard1 = NULL;
	size_t guard1_len = 0;
	unsigned char *anon = alloc_guarded_anon(TEST_LEN, &guard1, &guard1_len);
	unsigned char *file = map_file_slice(disk, 0, TEST_LEN);
	touch_pair(anon, file, 0, scratch);

	int rfd = create_bound_region(ctl, anon, file);
	uint32_t nid = 0;
	check(!ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid), "mglru enable");

	/* Launch upager-mglrud with two pipes + inherited region fd across exec. */
	int to_daemon[2], from_daemon[2];
	check(!pipe2(to_daemon, O_CLOEXEC) && !pipe2(from_daemon, O_CLOEXEC), "pipes");

	pid_t daemon = fork();
	check(daemon >= 0, "fork daemon");
	if (!daemon) {
		/* Keep daemon out of pagerlab cgroup so its own allocations do not skew memcg stats. */
		control("/sys/fs/cgroup/cgroup.procs", "0");
		handoff_daemon_fds(to_daemon[0], from_daemon[1], rfd,
				   to_daemon[1], from_daemon[0], disk, ctl);
		execl("/bin/upager-mglrud", "upager-mglrud",
		      "--region-fd", "3", "--swappiness", "0", "--batch", "8", NULL);
		perror("execl upager-mglrud");
		_exit(127);
	}
	close(to_daemon[0]);
	close(from_daemon[1]);

	FILE *d_in = fdopen(to_daemon[1], "w");
	FILE *d_out = fdopen(from_daemon[0], "r");
	check(d_in != NULL && d_out != NULL, "fdopen pipes");

	char line[1024];
	read_daemon_line(d_out, line, sizeof(line));
	printf("MGLRU_%s\n", line);
	fflush(stdout);
	check(!strcmp(line, "READY status=ok window=4 swappiness=0 batch=8 slots=16384"),
	      "daemon ready");

	/* Run 5 sample epochs; before samples 2..5 repeatedly touch only the hot half of file. */
	for (unsigned round = 1; round <= SAMPLE_ROUNDS; round++) {
		if (round > 1) {
			__asm__ volatile("" ::: "memory");
			for (unsigned i = hot_start; i < hot_start + HALF_PAGES; i++) {
				size_t off = (size_t)i * PAGE;
				check(((volatile unsigned char *)file)[off] == tag(off),
				      "touch hot half");
			}
			__asm__ volatile("" ::: "memory");
		}
		check(fputs("sample\n", d_in) != EOF && !fflush(d_in), "send sample");
		read_daemon_line(d_out, line, sizeof(line));
		printf("MGLRU_%s\n", line);
		fflush(stdout);
		if (strncmp(line, "SAMPLE status=ok errno=0 ", 25) != 0)
			fail_msg("sample did not return status=ok");
	}

	/* Snapshot resident bitmaps right before evict. */
	uint64_t file_before = resident_mask(file);
	uint64_t anon_before = resident_mask(anon);

	check(fputs("evict\n", d_in) != EOF && !fflush(d_in), "send evict");
	read_daemon_line(d_out, line, sizeof(line));
	printf("MGLRU_%s\n", line);
	fflush(stdout);

	uint64_t file_after = resident_mask(file);
	uint64_t anon_after = resident_mask(anon);
	uint64_t file_evicted = file_before & ~file_after;
	uint64_t anon_evicted = anon_before & ~anon_after;

	/* Parse EVICT response strictly. */
	char status[32] = "", slots_str[512] = "";
	int err = -1, rereads = -1;
	uint64_t ev_epoch = 0;
	unsigned count = 0, iso = 0, po = 0, rec = 0, recent = 0, confirmed = 0, rejected = 0;
	int matched = sscanf(line,
			     "EVICT status=%31s errno=%d epoch=%" SCNu64 " count=%u slots=%511s "
			     "isolated=0x%x pageout=0x%x reclaimed=0x%x recent=0x%x "
			     "confirmed=%u rejected=%u rereads=%d",
			     status, &err, &ev_epoch, &count, slots_str,
			     &iso, &po, &rec, &recent, &confirmed, &rejected, &rereads);

	uint64_t nominated_mask = 0;
	unsigned parsed_slots = 0;
	int slots_ok = (matched == 12) &&
		       (parse_file_slots(slots_str, count, &nominated_mask, &parsed_slots) == 0);

	unsigned evicted_count = (unsigned)__builtin_popcountll(file_evicted);
	printf("MGLRU_CHECK mode=%s cold_mask=%016" PRIx64 " hot_mask=%016" PRIx64
	       " nominated=%016" PRIx64 " file_before=%016" PRIx64 " file_after=%016" PRIx64
	       " file_evicted=%016" PRIx64 " anon_evicted=%016" PRIx64 " evicted_count=%u\n",
	       mode, cold_mask, hot_mask, nominated_mask, file_before, file_after,
	       file_evicted, anon_evicted, evicted_count);
	fflush(stdout);

	/* Quit daemon cleanly before checking/failing so logs remain complete. */
	check(fputs("quit\n", d_in) != EOF && !fflush(d_in), "send quit");
	read_daemon_line(d_out, line, sizeof(line));
	printf("MGLRU_%s\n", line);
	fflush(stdout);
	fclose(d_in);
	fclose(d_out);
	check(join_child(daemon), "daemon exit");

	/* Strict positive progress and cold-half-only eviction verification. */
	if (matched != 12 || !slots_ok)
		fail_msg("malformed EVICT line or slots");
	if (strcmp(status, "ok") != 0 || err != 0 || ev_epoch != SAMPLE_ROUNDS)
		fail_msg("EVICT status/epoch mismatch");
	if (count == 0 || count > EVICT_BATCH)
		fail_msg("EVICT count out of range (must make positive progress)");
	uint32_t full_mask = count >= 32 ? 0xffffffffU : (1U << count) - 1U;
	if (iso != full_mask || rec != full_mask || po != 0 || recent != 0)
		fail_msg("EVICT masks do not match exact clean reclaim");
	if (confirmed != count || rejected != 0)
		fail_msg("EVICT confirmed/rejected mismatch");
	if (file_before != UINT64_MAX || anon_before != UINT64_MAX)
		fail_msg("pre-evict working set not fully resident");
	if (nominated_mask != file_evicted)
		fail_msg("mincore evicted bitmap != nominated slots");
	if ((file_evicted & hot_mask) != 0 || (file_evicted & cold_mask) != file_evicted)
		fail_msg("eviction touched hot half or escaped cold half");
	if (anon_evicted != 0)
		fail_msg("anonymous pages evicted under swappiness=0");

	/* Read back every byte of both regions and confirm refaulted file data integrity. */
	for (size_t i = 0; i < TEST_LEN; i++)
		check(anon[i] == tag(i) && file[i] == tag(i), "readback");
	check(resident_mask(file) == UINT64_MAX && resident_mask(anon) == UINT64_MAX,
	      "post-readback resident");

	/* Run independent APPLY/RESULT negative controls on a separate region fd. */
	run_apply_negatives(ctl, disk, scratch);

	unsigned long oom = counter(CG "memory.events", "oom_kill");
	printf("MGLRU_COMPLETE mode=%s data_ok=1 oom=%lu\n", mode, oom);
	fflush(stdout);
	check(oom == 0, "oom_kill");

	close(rfd);
	munmap(file, TEST_LEN);
	munmap(guard1, guard1_len);
	munmap(scratch, PAGE);
	close(disk);
	close(ctl);
	return 0;
}
