// SPDX-License-Identifier: GPL-2.0
/* Isolated guest only. Compare idle snapshots around real MMU notifications.
 * The child inherits the ring fd but neither registered mapping. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "upager_ring.h"

enum { PAGE = 4096, PAGES = 64, LEN = PAGE * PAGES, OFFSET = 16 * 1024 * 1024 };

#define CHECK(expr) do { \
	if (!(expr)) { \
		fprintf(stderr, "access-scope line %d failed %s (errno %d)\n", \
			__LINE__, #expr, errno); \
		exit(1); \
	} \
} while (0)

static unsigned char tag(size_t pos)
{
	return 1 + (pos / PAGE * 13 + pos / 251) % 251;
}

static void expect(int fd, char stage)
{
	char byte;

	CHECK(read(fd, &byte, 1) == 1 && byte == stage);
}

static void signal_stage(int fd, char stage)
{
	CHECK(write(fd, &stage, 1) == 1);
}

/* Only generation is an output, and it can legitimately start at zero. */
static uint64_t query(int fd, struct up_ring_scope input, int error)
{
	struct up_ring_scope out = input;
	int rc = ioctl(fd, UP_RING_CHECK_SCOPE, &out);

	if (error)
		CHECK(rc == -1 && errno == error);
	else {
		CHECK(!rc);
		input.generation = out.generation;
	}
	CHECK(!memcmp(&out, &input, sizeof(out)));
	return out.generation;
}

static uint64_t snapshot(struct up_ring_client *r, struct up_ring_scope *q)
{
	struct up_mglru_epoch epoch;

	CHECK(!up_ring_refresh(r, &epoch));
	CHECK(epoch.seq == ++q->seq && epoch.nid == 0);
	CHECK(epoch.pages[0] == PAGES && epoch.pages[1] == PAGES);
	CHECK(up_ring_last_batch_full(r) == (epoch.seq == 1));
	/* slot_since is cleared on missing PA, alias, replacement or full
	 * refresh. Require every anon endpoint to retain its first identity. */
	for (unsigned i = 0; i < PAGES; i++)
		CHECK(up_ring_slot_since(r, epoch.seq, i) == 1);
	return query(up_ring_fd(r), *q, 0);
}

static void child(int fd, int input, int output, struct up_ring_scope q)
{
	struct up_ring_client *r = up_ring_attach(fd, NULL);
	struct pollfd p = { .fd = fd, .events = POLLIN };
	struct up_ring_scope bad;
	uint64_t token;

	CHECK(r && q.owner_tgid == (uint64_t)getppid());
	token = snapshot(r, &q);
	bad = q;
	bad.owner_tgid = getpid();
	query(fd, bad, ESTALE);
	bad = q;
	bad.anon_start += PAGE;
	query(fd, bad, ESTALE);
	bad = q;
	bad.file_start += PAGE;
	query(fd, bad, ESTALE);
	bad = q;
	bad.generation = 1;
	query(fd, bad, EINVAL);
	bad = q;
	CHECK(snapshot(r, &q) == token);
	query(fd, bad, ESTALE); /* stale seq, unchanged generation */
	signal_stage(output, 'P');
	expect(input, 'P');
	query(fd, q, ESTALE); /* current seq, stale generation */
	CHECK(snapshot(r, &q) != token);
	CHECK(!up_ring_get_stats(r)->resyncs && !up_ring_get_stats(r)->overflows);
	signal_stage(output, 'R');
	expect(input, 'R');
	query(fd, q, ESTALE);
	CHECK(poll(&p, 1, 0) == 1);
	CHECK((p.revents & (POLLERR | POLLHUP)) == (POLLERR | POLLHUP));
	CHECK(up_ring_refresh(r, NULL) == -ESTALE && up_ring_is_revoked(r));
	up_ring_close(r);
}

int main(void)
{
	struct up_anon_region reg = { .pages = PAGES };
	struct up_ring_scope q = { .owner_tgid = getpid() };
	const size_t span = LEN + 2 * PAGE;
	unsigned char *base, *anon, *file;
	int cg, ctl, disk, region, fd, request[2], reply[2], status;
	uint32_t nid = 0;
	cpu_set_t cpus;
	pid_t pid;

	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	CHECK(!sched_setaffinity(0, sizeof(cpus), &cpus));
	cg = open("/sys/fs/cgroup/pagerlab/cgroup.procs", O_WRONLY | O_CLOEXEC);
	CHECK(cg >= 0 && write(cg, "0", 1) == 1);
	close(cg);
	ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	CHECK(ctl >= 0 && disk >= 0 && sysconf(_SC_PAGESIZE) == PAGE);

	base = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(base != MAP_FAILED);
	anon = mmap(base + PAGE, LEN, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	CHECK(anon == base + PAGE);
	file = mmap(NULL, LEN, PROT_READ, MAP_SHARED, disk, OFFSET);
	CHECK(file != MAP_FAILED && !madvise(file, LEN, MADV_RANDOM));
	CHECK(!madvise(anon, LEN, MADV_DONTFORK) && !madvise(file, LEN, MADV_DONTFORK));
	for (size_t i = 0; i < LEN; i++)
		anon[i] = tag(i);
	for (size_t i = 0; i < LEN; i += PAGE)
		CHECK(((volatile unsigned char *)file)[i] == tag(OFFSET + i));
	/* Drain pending per-CPU LRU additions, as in access-pte. */
	CHECK(!mprotect(base, PAGE, PROT_READ | PROT_WRITE));
	*(volatile unsigned char *)base = 1;
	CHECK(!madvise(base, PAGE, MADV_COLD));
	CHECK(!mprotect(base, PAGE, PROT_NONE));
	region = ioctl(ctl, UP_PRE_REGION_CREATE);
	CHECK(region >= 0);
	reg.start = q.anon_start = (uintptr_t)anon;
	CHECK(!ioctl(region, UP_PRE_REGION_SET, &reg));
	reg.start = q.file_start = (uintptr_t)file;
	CHECK(!ioctl(region, UP_PRE_REGION_FILE_SET, &reg));
	CHECK(!ioctl(region, UP_PRE_MGLRU_ENABLE, &nid));
	fd = ioctl(region, UP_PRE_MGLRU_RING);
	CHECK(fd >= 0);
	CHECK(!pipe(request) && !pipe(reply));
	pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		close(request[0]);
		close(reply[1]);
		close(ctl);
		close(region);
		close(disk);
		child(fd, reply[0], request[1], q);
		_exit(0);
	}
	close(request[1]);
	close(reply[0]);
	expect(request[0], 'P');
	/* Name our actual parent and the current snapshot. Only the parent's
	 * mm differs from the registration, isolating the mm check. */
	q.owner_tgid = getppid();
	q.seq = 2;
	CHECK(q.owner_tgid);
	query(fd, q, ESTALE);
	CHECK(!mprotect(anon, LEN, PROT_READ));
	CHECK(!mprotect(anon, LEN, PROT_READ | PROT_WRITE));
	signal_stage(reply[1], 'P');
	expect(request[0], 'R');
	CHECK(mmap(file, LEN, PROT_READ, MAP_SHARED | MAP_FIXED, disk, OFFSET + LEN) == file);
	CHECK(((volatile unsigned char *)file)[0] == tag(OFFSET + LEN));
	signal_stage(reply[1], 'R');
	CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
	close(request[0]);
	close(reply[1]);
	close(fd);
	close(region);
	close(ctl);
	close(disk);
	CHECK(!munmap(base, span) && !munmap(file, LEN));
	puts("ACCESS_SCOPE_RESULT status=verified child=ok self=ESTALE old_seq=ESTALE "
	     "owner=ESTALE anon=ESTALE file=ESTALE generation_in=EINVAL stable=1 "
	     "invalidated=ESTALE same_pfn=1 token_changed=1 remap=ESTALE revoked=1");
	return 0;
}
