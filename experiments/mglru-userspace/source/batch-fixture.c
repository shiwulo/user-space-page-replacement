// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define CG "/sys/fs/cgroup/pagerlab/"
enum { PAGE = 4096 };

static void check(int ok, const char *why)
{
	if (!ok) {
		perror(why);
		exit(2);
	}
}

static void signal_fd(int fd)
{
	check(write(fd, "R", 1) == 1, "signal");
}

static void await_fd(int fd)
{
	char c;
	check(read(fd, &c, 1) == 1 && c == 'R', "readiness");
}

static int join(pid_t pid)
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

static unsigned char tag(size_t i)
{
	return (unsigned char)(1 + (i / PAGE * 13 + i / 251) % 251);
}

int main(int argc, char **argv)
{
	if (argc != 3)
		return 2;
	const char *mode = argv[1];
	unsigned target = (unsigned)atoi(argv[2]);
	unsigned pages = target > 4096 ? 32768 : 8192;
	check(target && target < pages, "target");
	int off = !strcmp(mode, "off"), bad = !strcmp(mode, "bad");
	int silent = !strcmp(mode, "silent"), zero = !strcmp(mode, "zero");
	int file = !strcmp(mode, "file") || !strcmp(mode, "file-zero");
	zero |= !strcmp(mode, "file-zero");
	int dup = !strcmp(mode, "duplicate");
	int ready[2], done[2], notify[2], stop[2];
	check(!pipe2(ready, O_CLOEXEC) && !pipe2(done, O_CLOEXEC), "pipes");
	size_t len = PAGE * pages;
	int disk = file ? open("/dev/vdb", O_RDONLY) : -1;
	check(!file || disk >= 0, "disk");
	unsigned char *area = mmap(NULL, len, file ? PROT_READ : PROT_READ | PROT_WRITE,
				   file ? MAP_SHARED : MAP_PRIVATE | MAP_ANONYMOUS, disk, 0);
	check(area != MAP_FAILED, "mmap");
	pid_t child = fork();
	check(child >= 0, "fork");
	if (!child) {
		close(ready[0]);
		close(done[1]);
		int cg = open(CG "cgroup.procs", O_WRONLY);
		check(cg >= 0 && write(cg, "0", 1) == 1, "cgroup");
		close(cg);
		if (file)
			check(!madvise(area, len, MADV_RANDOM), "random access");
		for (size_t i = 0; i < len; i++) {
			if (!file)
				area[i] = tag(i);
			else if (area[i] != tag(i))
				_exit(3);
		}
		check(!madvise(area, len, MADV_COLD), "cold");
		signal_fd(ready[1]);
		await_fd(done[0]);
		for (size_t i = 0; i < len; i++)
			if (area[i] != tag(i))
				_exit(4);
		_exit(0);
	}
	close(ready[1]);
	close(done[0]);
	await_fd(ready[0]);
	pid_t daemon_pid = -1;
	if (!off) {
		check(!pipe(notify) && !pipe(stop), "daemon pipes");
		daemon_pid = fork();
		check(daemon_pid >= 0, "fork daemon");
		if (!daemon_pid) {
			char a[24], b[24];
			close(notify[0]);
			close(stop[1]);
			snprintf(a, sizeof(a), "%d", notify[1]);
			snprintf(b, sizeof(b), "%d", stop[0]);
			execl("/bin/batch-daemon", "batch-daemon", mode, a, b, NULL);
			_exit(127);
		}
		close(notify[1]);
		close(stop[0]);
		await_fd(notify[0]);
	}
	char path[96], buf[384];
	snprintf(path, sizeof(path), "/proc/%d/pagemap", child);
	int pagemap = open(path, O_RDONLY);
	int owner = open("/sys/kernel/debug/upager_batch_writer", O_RDONLY);
	int writer = open(CG "memory.reclaim", O_WRONLY);
	check(pagemap >= 0 && owner >= 0 && writer >= 0, "open");
	unsigned long bg = counter("/proc/vmstat", "pgscan_kswapd");
	unsigned long oom = counter(CG "memory.events", "oom_kill");
	unsigned long scanned = counter(CG "memory.stat", "pgscan");
	unsigned long stolen = counter(CG "memory.stat", "pgsteal");
	unsigned long cache = counter(CG "memory.stat", "swapcached");
	int n = snprintf(buf, sizeof(buf), "%u swappiness=%s", target * PAGE, file ? "0" : "max");
	ssize_t wr = write(writer, buf, n);
	int err = wr < 0 ? errno : 0;
	close(writer);
	int daemon_ok = 1;
	if (!off) {
		close(stop[1]);
		daemon_ok = join(daemon_pid);
	}
	ssize_t count = read(owner, buf, sizeof(buf) - 1);
	check(count > 0, "stats");
	buf[count] = 0;
	close(owner);
	unsigned long long goal, rounds, picks, isolated, got, wait, rejects;
	unsigned long long received, consumed, stalled;
	int rc;
	check(sscanf(buf, "target=%llu rounds=%llu picked=%llu isolated=%llu reclaimed=%llu wait_ns=%llu rejected=%llu rc=%d received=%llu consumed=%llu stalled=%llu",
		     &goal, &rounds, &picks, &isolated, &got, &wait, &rejects, &rc,
		     &received, &consumed, &stalled) == 11, "stats fields");
	scanned = counter(CG "memory.stat", "pgscan") - scanned;
	stolen = counter(CG "memory.stat", "pgsteal") - stolen;
	unsigned swapped = 0;
	cache = (counter(CG "memory.stat", "swapcached") - cache) / PAGE;
	unsigned present = 0;
	for (unsigned i = 0; i < pages; i++) {
		uint64_t entry;
		off_t pos = (off_t)((uintptr_t)area / PAGE + i) * 8;
		check(pread(pagemap, &entry, 8, pos) == 8, "pagemap");
		swapped += (entry >> 62) & 1;
		present += entry >> 63;
	}
	bg = counter("/proc/vmstat", "pgscan_kswapd") - bg;
	oom = counter(CG "memory.events", "oom_kill") - oom;
	signal_fd(done[1]);
	int data_ok = join(child);
	printf("BATCH mode=%s err=%d swap=%u bg=%lu oom=%lu daemon_ok=%d data_ok=%d scan=%lu steal=%lu cached=%lu present=%u %s",
	       mode, err, swapped, bg, oom, daemon_ok, data_ok, scanned, stolen, cache, present, buf);
	if (!data_ok || oom)
		return 20;
	if (received != consumed + rejects || consumed > rounds || bg || !daemon_ok || goal != target || wait > 30000000 ||
	    got > isolated || isolated > picks || rc != -err)
		return 10;
	if (stolen != got || scanned != picks)
		return 11;
	if (off || bad || zero || silent)
		return !(err == EAGAIN && !swapped && !picks && !got &&
			 consumed == (unsigned)zero && rounds == (unsigned)!off && rejects == (unsigned)bad &&
			 (off ? wait == 0 : (zero ? wait > 0 : wait >= 25000000)));
	return !(wr == n && !err && got == goal && (file ? (!swapped && pages - present == got) : swapped >= got) && rounds && consumed == rounds &&
		 rejects == (dup ? rounds : 0));
}
