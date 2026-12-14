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

static unsigned resident(unsigned char *area, unsigned pages)
{
	unsigned char vec[32768];
	unsigned n = 0;

	check(pages <= sizeof(vec) && !mincore(area, pages * PAGE, vec), "mincore");
	for (unsigned i = 0; i < pages; i++)
		n += vec[i] & 1;
	return n;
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
	int disconnect = !strcmp(mode, "disconnect");
	int mixed = !strcmp(mode, "mix32") || !strcmp(mode, "mix96");
	unsigned quota = !strcmp(mode, "mix32") ? 32 : 96;
	int decline = !strcmp(mode, "follow-zero");
	int half = !strcmp(mode, "follow-half");
	int follow = half || decline || !strcmp(mode, "follow");
	int age_file = follow || !strcmp(mode, "age") || !strcmp(mode, "age-zero");
	int age = age_file || !strcmp(mode, "age-anon") || !strcmp(mode, "age-anon-zero");
	int file = age_file || !strcmp(mode, "file") || !strcmp(mode, "file-zero");
	zero |= !strcmp(mode, "age-anon-zero") || !strcmp(mode, "file-zero") || !strcmp(mode, "age-zero");
	int dup = !strcmp(mode, "duplicate");
	int ready[2], done[2], notify[2], stop[2];
	check(!pipe2(ready, O_CLOEXEC) && !pipe2(done, O_CLOEXEC), "pipes");
	size_t len = PAGE * pages;
	int disk = (file || mixed) ? open("/dev/vdb", O_RDONLY) : -1;
	check(!(file || mixed) || disk >= 0, "disk");
	unsigned char *area = mmap(NULL, len, file ? PROT_READ : PROT_READ | PROT_WRITE,
				   file ? MAP_SHARED : MAP_PRIVATE | MAP_ANONYMOUS, file ? disk : -1, 0);
	check(area != MAP_FAILED, "mmap");
	unsigned char *data = mixed ? mmap(NULL, len, PROT_READ, MAP_SHARED, disk, 0) : area;
	check(data != MAP_FAILED, "data");
	pid_t child = fork();
	check(child >= 0, "fork");
	if (!child) {
		close(ready[0]);
		close(done[1]);
		int cg = open(CG "cgroup.procs", O_WRONLY);
		check(cg >= 0 && write(cg, "0", 1) == 1, "cgroup");
		close(cg);
		if (file || mixed)
			check(!madvise(data, len, MADV_RANDOM), "random access");
		for (size_t i = 0; i < len; i++) {
			if (!file)
				area[i] = tag(i);
			if ((file || mixed) && data[i] != tag(i))
				_exit(3);
		}
		check(!madvise(area, len, MADV_COLD), "cold");
		if (mixed)
			check(!madvise(data, len, MADV_COLD), "cold file");
		if (age) {
			unsigned char c;
			int warm = file ? disk : open("/proc/self/mem", O_RDONLY);
			off_t base = file ? 0 : (off_t)(uintptr_t)area;
			check(warm >= 0, "warm fd");
			for (unsigned pass = 0; pass < 3; pass++)
				for (size_t i = 0; i < len; i += PAGE)
					check(pread(warm, &c, 1, base + i) == 1 && c == tag(i), "warm");
			if (!file)
				close(warm);
		}
		signal_fd(ready[1]);
		await_fd(done[0]);
		for (size_t i = 0; i < len; i++)
			if (area[i] != tag(i) || (mixed && data[i] != tag(i)))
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
	unsigned long file_before = counter(CG "memory.stat", "file");
	unsigned long fs = counter("/proc/vmstat", "pgsteal_file");
	unsigned long as = counter("/proc/vmstat", "pgsteal_anon");
	if (file || mixed)
		check(resident(data, pages) == pages && file_before >= len, "file charge");
	unsigned long deacts = counter("/proc/vmstat", "pgdeactivate");
	unsigned long cg_deacts = counter(CG "memory.stat", "pgdeactivate");
	unsigned long bg = counter("/proc/vmstat", "pgscan_kswapd");
	unsigned long oom = counter(CG "memory.events", "oom_kill");
	unsigned long scanned = counter(CG "memory.stat", "pgscan");
	unsigned long stolen = counter(CG "memory.stat", "pgsteal");
	unsigned long cache = counter(CG "memory.stat", "swapcached");
	int n = snprintf(buf, sizeof(buf), "%u swappiness=%s", target * PAGE, mixed ? "100" : file ? "0" : "max");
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
	deacts = counter("/proc/vmstat", "pgdeactivate") - deacts;
	cg_deacts = counter(CG "memory.stat", "pgdeactivate") - cg_deacts;
	unsigned swapped = 0;
	unsigned long cache_after = counter(CG "memory.stat", "swapcached");
	check(cache_after >= cache, "swapcache decrease");
	cache = (cache_after - cache) / PAGE;
	fs = counter("/proc/vmstat", "pgsteal_file") - fs;
	as = counter("/proc/vmstat", "pgsteal_anon") - as;
	long file_delta = ((long)file_before - (long)counter(CG "memory.stat", "file")) / PAGE;
	unsigned absent = (file || mixed) ? pages - resident(data, pages) : 0;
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
	printf("BATCH mode=%s err=%d swap=%u bg=%lu oom=%lu daemon_ok=%d data_ok=%d scan=%lu steal=%lu cached=%lu present=%u deacts=%lu cg_deacts=%lu file_steal=%lu anon_steal=%lu file_delta=%ld absent=%u %s",
	       mode, err, swapped, bg, oom, daemon_ok, data_ok, scanned, stolen, cache, present, deacts, cg_deacts, fs, as, file_delta, absent, buf);
	if (!data_ok || oom)
		return 20;
	if (cg_deacts != deacts || received != consumed + rejects || consumed > rounds || bg || !daemon_ok || goal != target || wait > 30000000 ||
	    got > isolated || isolated > picks || rc != -err)
		return 10;
	if (file && (fs != got || as || absent != got || file_delta != (long)got ||
		     present + got != pages || swapped || cache))
		return 11;
	if (mixed && (fs != quota || fs + as != got || file_delta != (long)fs ||
		      absent != fs || swapped != as + cache || present + swapped != pages))
		return 11;
	if (stolen != got || scanned != picks)
		return 11;
	if (follow && (rounds != 2 || consumed != 2 || rejects != 1 || deacts != target))
		return 11;
	if (half)
		return !(err == EAGAIN && got == target / 2 && picks == got);
	if (decline)
		return !(err == EAGAIN && !swapped && !picks && !got);
	if (off || bad || zero || silent || disconnect)
		return !(err == EAGAIN && !swapped && !picks && !got &&
			 consumed == (unsigned)zero && rounds == (unsigned)!off && rejects == (unsigned)bad &&
			 (off ? wait == 0 : ((zero || disconnect) ? wait > 0 : wait >= 25000000)));
	return !(wr == n && !err && got == goal && (file ? (!swapped && pages - present == got) : swapped >= (mixed ? as : got)) && rounds && consumed == rounds &&
		 rejects == (dup ? rounds : (unsigned)follow));
}
