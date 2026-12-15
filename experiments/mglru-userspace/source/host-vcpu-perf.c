// SPDX-License-Identifier: GPL-2.0
/* One disposable upager VM. QEMU host user loads, including any recorded
 * inside the RAM VMA, cannot identify loads executed by a guest process.
 * Cycles are counted separately inside KVM or on the host TCG thread.
 */
#define _GNU_SOURCE
#include <cpuid.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/perf_event.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define RAM_BYTES (UINT64_C(2) << 30)
#define RAM_SKIP (UINT64_C(1) << 20)
#define PAGE_BYTES 4096U
#define RING_BYTES (256U << 10)
#define MAP_BYTES (PAGE_BYTES + RING_BYTES)
#define MAX_PAGES 32
#if defined(UPAGER_TAGGED) && (!defined(UPAGER_TCG_CONTROL) || !defined(UPAGER_BYTE_AUDIT))
#error "UPAGER_TAGGED requires the TCG byte audit"
#endif
#if defined(UPAGER_BYTE_AUDIT) && !defined(UPAGER_TAGGED)
#define WINDOWS 9
#else
#define WINDOWS 2
#endif
#ifdef UPAGER_TCG_CONTROL
#define VCPU_NAME "CPU 0/TCG\n"
#define SAMPLE_PERIOD 8191
#define GUEST_CYCLES 0
#else
#define VCPU_NAME "CPU 0/KVM\n"
#define SAMPLE_PERIOD 257
#define GUEST_CYCLES 1
#endif

struct target {
	int proc, tgid, tid;
	uint64_t base;
};

struct window {
	int pebs, cycles, err, cycles_err;
	struct perf_event_mmap_page *meta;
	uint64_t samples, exact, nonzero, ram, lost, guest_cycles;
	unsigned overflow;
	unsigned n, pages[MAX_PAGES];
#ifdef UPAGER_BYTE_AUDIT
	uint64_t private_hva[RING_BYTES / 24];
#endif
};

static bool decimal(char **in, char sep, uint64_t *out)
{
	char *end;

	if (**in < '0' || **in > '9')
		return false;
	errno = 0;
	*out = strtoull(*in, &end, 10);
	if (errno || *end != sep)
		return false;
	*in = end + 1;
	return true;
}

static bool setup(struct target *t)
{
	char line[128], path[64], *p = line + 6;
	uint64_t tgid, tid;

	if (!fgets(line, sizeof(line), stdin) || strncmp(line, "SETUP ", 6) ||
	    !decimal(&p, ' ', &tgid) || !decimal(&p, ' ', &tid) ||
	    !decimal(&p, '\n', &t->base) || *p || tgid <= 1 || tid <= 1 ||
	    tgid > INT_MAX || tid > INT_MAX || tgid == tid || !t->base ||
	    t->base % PAGE_BYTES || t->base > (UINT64_C(1) << 56) - RAM_BYTES)
		return false;
	t->tgid = tgid;
	t->tid = tid;
	snprintf(path, sizeof(path), "/proc/%d", t->tid);
	/* Keep the original proc directory across both opens and all windows.
	 * If the thread exits, openat cannot follow a recycled numeric TID.
	 */
	t->proc = open(path, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
	return true;
}

static FILE *proc_file(const struct target *t, const char *name)
{
	int fd = openat(t->proc, name, O_RDONLY | O_CLOEXEC);
	FILE *f;

	if (fd < 0)
		return NULL;
	f = fdopen(fd, "r");
	if (!f)
		close(fd);
	return f;
}

static int verify(const struct target *t)
{
	char line[PATH_MAX], *name, perms[5];
	uint64_t lo, hi, offset;
	int group = 0, pos;
	ssize_t len;
	FILE *f;
	bool ok;

	if (t->proc < 0)
		return ESRCH;
	len = readlinkat(t->proc, "exe", line, sizeof(line) - 1);
	if (len < 0)
		return errno;
	line[len] = 0;
	name = strrchr(line, '/');
	if (len == sizeof(line) - 1 || !name || strcmp(name + 1, "qemu-system-x86_64"))
		return EPERM;
	f = proc_file(t, "comm");
	if (!f)
		return errno;
	ok = fgets(line, sizeof(line), f) && !strcmp(line, VCPU_NAME);
	fclose(f);
	if (!ok)
		return EPERM;
	f = proc_file(t, "status");
	if (!f)
		return errno;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "Tgid: %d", &group) == 1)
			break;
	fclose(f);
	if (group != t->tgid)
		return EPERM;

	f = proc_file(t, "maps");
	if (!f)
		return errno;
	ok = false;
	while (fgets(line, sizeof(line), f)) {
		pos = 0;
		if (sscanf(line, "%" SCNx64 "-%" SCNx64 " %4s %" SCNx64 " %*s %*s %n",
			   &lo, &hi, perms, &offset, &pos) == 4 && pos &&
		    lo == t->base && hi == lo + RAM_BYTES && !offset &&
		    !strcmp(perms, "rw-p") &&
		    !strcmp(line + pos, "/memfd:memory-backend-memfd (deleted)\n")) {
			ok = true;
			break;
		}
	}
	fclose(f);
	return ok ? 0 : ENXIO;
}

static bool supported_cpu(void)
{
	unsigned a, b, c, d;

	return __get_cpuid(0, &a, &b, &c, &d) && b == 0x756e6547 &&
	       d == 0x49656e69 && c == 0x6c65746e &&
	       __get_cpuid(1, &a, &b, &c, &d) && a == 0xa06d1;
}

static void prepare(struct window *w, const struct target *t)
{
	struct perf_event_attr pebs = {
		.size = sizeof(pebs), .type = PERF_TYPE_RAW, .config = 0x81d0,
		.precise_ip = 2, .sample_period = SAMPLE_PERIOD, .disabled = 1,
		.exclude_kernel = 1, .exclude_hv = 1, .exclude_guest = 1,
		.sample_type = PERF_SAMPLE_TID | PERF_SAMPLE_ADDR,
		.read_format = PERF_FORMAT_LOST,
	};
	struct perf_event_attr cycles = {
		.size = sizeof(cycles), .type = PERF_TYPE_HARDWARE,
		.config = PERF_COUNT_HW_CPU_CYCLES, .disabled = 1,
		.exclude_guest = !GUEST_CYCLES, .exclude_host = GUEST_CYCLES,
	};
	int err = verify(t);

	if (err || !supported_cpu()) {
		w->err = w->cycles_err = err ? err : EOPNOTSUPP;
		return;
	}
	w->pebs = syscall(SYS_perf_event_open, &pebs, t->tid, -1, -1, PERF_FLAG_FD_CLOEXEC);
	if (w->pebs < 0) {
		w->err = errno;
	} else {
		w->meta = mmap(NULL, MAP_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, w->pebs, 0);
		if (w->meta == MAP_FAILED)
			w->err = errno;
		else if (w->meta->data_offset != PAGE_BYTES || w->meta->data_size != RING_BYTES)
			w->err = EPROTO;
	}
	w->cycles = syscall(SYS_perf_event_open, &cycles, t->tid, -1, -1, PERF_FLAG_FD_CLOEXEC);
	if (w->cycles < 0)
		w->cycles_err = errno;
	err = verify(t);
	if (err)
		w->err = w->cycles_err = err;
}

struct sample {
	struct perf_event_header header;
	uint32_t pid, tid;
	uint64_t addr;
};
_Static_assert(sizeof(struct sample) == 24, "TID + ADDR layout");

/* Raw HVAs stay on the private helper pipe. Keep the full byte audit
 * before limiting the ordinary page list so the tagged controller can
 * independently select and check (guest PFN, offset tag) pairs.
 */
static void record_ram(struct window *w, const struct target *t, uint64_t hva)
{
	uint64_t gpa;
	unsigned page;

	if (hva < t->base)
		return;
	gpa = hva - t->base;
	if (gpa < RAM_SKIP || gpa >= RAM_BYTES)
		return;
#ifdef UPAGER_BYTE_AUDIT
	w->private_hva[w->ram] = hva;
#endif
	w->ram++;
	page = gpa / PAGE_BYTES;
	for (unsigned i = 0; i < w->n; i++)
		if (w->pages[i] == page)
			return;
	if (w->n < MAX_PAGES)
		w->pages[w->n++] = page;
}

static int parse(struct window *w, const struct target *t,
		 const uint8_t *p, size_t bytes, uint64_t drops)
{
	uint64_t reported = 0, count;
	bool throttled = false;

	/* PERF_FORMAT_LOST already includes ring drops with no LOST record yet.
	 * Hardware LOST_SAMPLES is independent. Each window uses a fresh fd.
	 */
	w->lost = drops;
	while (bytes) {
		struct perf_event_header h;
		struct sample s;

		if (bytes < sizeof(h))
			return EPROTO;
		memcpy(&h, p, sizeof(h));
		if (h.size > bytes || h.size < sizeof(h))
			return EPROTO;
		switch (h.type) {
		case PERF_RECORD_SAMPLE:
			if (h.size != sizeof(s))
				return EPROTO;
			memcpy(&s, p, sizeof(s));
			if ((h.misc & PERF_RECORD_MISC_CPUMODE_MASK) != PERF_RECORD_MISC_USER ||
			    s.pid != (uint32_t)t->tgid || s.tid != (uint32_t)t->tid)
				return EPROTO;
			w->samples++;
			w->exact += !!(h.misc & PERF_RECORD_MISC_EXACT_IP);
			w->nonzero += !!s.addr;
			record_ram(w, t, s.addr);
			break;
		case PERF_RECORD_LOST:
		case PERF_RECORD_LOST_SAMPLES:
			if (h.size != (h.type == PERF_RECORD_LOST ? 24 : 16))
				return EPROTO;
			memcpy(&count, p + h.size - sizeof(count), sizeof(count));
			if (!count)
				return EPROTO;
			if (h.type == PERF_RECORD_LOST) {
				if (count > drops - reported)
					return EPROTO;
				reported += count;
			} else {
				if (count > UINT64_MAX - w->lost)
					return EOVERFLOW;
				w->lost += count;
			}
			break;
		case PERF_RECORD_THROTTLE:
		case PERF_RECORD_UNTHROTTLE:
			if (h.size != 32)
				return EPROTO;
			throttled = true;
			break;
		default:
			return EPROTO;
		}
		p += h.size;
		bytes -= h.size;
	}
	return throttled ? EAGAIN : 0;
}

static int drain(struct window *w, const struct target *t)
{
	static uint8_t raw[RING_BYTES];
	struct perf_event_mmap_page *m = w->meta;
	const uint8_t *ring = (const uint8_t *)m + PAGE_BYTES;
	uint64_t head = __atomic_load_n(&m->data_head, __ATOMIC_ACQUIRE);
	uint64_t tail = m->data_tail, bytes = head - tail, counters[2];
	size_t off = tail % RING_BYTES, first = RING_BYTES - off;
	ssize_t n = read(w->pebs, counters, sizeof(counters));

	if (n != sizeof(counters))
		return n < 0 ? errno : EIO;
	if (bytes > RING_BYTES) {
		w->lost = counters[1];
		w->overflow++;
		return EOVERFLOW;
	}
	if (first > bytes)
		first = bytes;
	memcpy(raw, ring + off, first);
	memcpy(raw + first, ring, bytes - first);
	__atomic_store_n(&m->data_tail, head, __ATOMIC_RELEASE);
	return parse(w, t, raw, bytes, counters[1]);
}

static void start(struct window *w, const struct target *t)
{
	int err = verify(t);

	if (err) {
		w->err = w->cycles_err = err;
		return;
	}
	if (!w->cycles_err && ioctl(w->cycles, PERF_EVENT_IOC_ENABLE, 0))
		w->cycles_err = errno;
	if (!w->err && ioctl(w->pebs, PERF_EVENT_IOC_ENABLE, 0))
		w->err = errno;
}

static void stop(struct window *w, const struct target *t)
{
	ssize_t n;
	int err;

	if (!w->err && ioctl(w->pebs, PERF_EVENT_IOC_DISABLE, 0))
		w->err = errno;
	if (!w->cycles_err && ioctl(w->cycles, PERF_EVENT_IOC_DISABLE, 0))
		w->cycles_err = errno;
	err = verify(t);
	if (err) {
		w->err = w->cycles_err = err;
		return;
	}
	if (!w->err)
		w->err = drain(w, t);
	if (!w->cycles_err) {
		n = read(w->cycles, &w->guest_cycles, sizeof(w->guest_cycles));
		if (n != sizeof(w->guest_cycles)) {
			w->cycles_err = n < 0 ? errno : EIO;
			w->guest_cycles = 0;
		}
	}
}

static bool command(const char *word, unsigned index)
{
	char line[32], expected[32];

	snprintf(expected, sizeof(expected), "%s %u\n", word, index);
	return fgets(line, sizeof(line), stdin) && !strcmp(line, expected);
}

#ifdef UPAGER_BYTE_AUDIT
static uint64_t monotonic_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		exit(2);
	return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + ts.tv_nsec;
}
#endif

int main(int argc, char **argv)
{
	struct target t;

	(void)argv;
	if (argc != 1 || !setup(&t))
		return 2;
	for (unsigned i = 1; i <= WINDOWS; i++) {
		struct window w = { .pebs = -1, .cycles = -1, .meta = MAP_FAILED };

		prepare(&w, &t);
		if (i == 1) {
			if (printf("READY errno=%d\n", w.err) < 0 || fflush(stdout))
				return 2;
			if (w.err)
				return 1;
		}
		if (!command("START", i))
			return 2;
		start(&w, &t);
#ifdef UPAGER_BYTE_AUDIT
		uint64_t enabled_ns = monotonic_ns();
#endif
		if (printf("STARTED %u\n", i) < 0 || fflush(stdout) || !command("STOP", i))
			return 2;
#ifdef UPAGER_BYTE_AUDIT
		uint64_t stopping_ns = monotonic_ns();
#endif
		stop(&w, &t);
		if (w.meta != MAP_FAILED)
			munmap(w.meta, MAP_BYTES);
		if (w.pebs >= 0)
			close(w.pebs);
		if (w.cycles >= 0)
			close(w.cycles);
		if (w.err || w.lost || w.overflow || w.exact != w.samples || w.cycles_err)
			w.n = 0;
#ifdef UPAGER_BYTE_AUDIT
		printf("TIMES %" PRIu64 " %" PRIu64 "\n", enabled_ns, stopping_ns);
		printf("AUDIT");
		for (uint64_t j = 0; j < w.ram; j++)
			printf(" %016" PRIx64, w.private_hva[j]);
		putchar('\n');
#endif
		if (printf("RESULT %u samples=%" PRIu64 " exact=%" PRIu64
			   " nonzero=%" PRIu64 " ram=%" PRIu64 " lost=%" PRIu64
			   " overflow=%u err=%d cycles=%" PRIu64 " cycles_err=%d sent=%u pages=",
			   i, w.samples, w.exact, w.nonzero, w.ram, w.lost,
			   w.overflow, w.err, w.guest_cycles, w.cycles_err, w.n) < 0)
			return 2;
		for (unsigned j = 0; j < w.n; j++)
			if (printf("%05x", w.pages[j]) < 0)
				return 2;
		if (putchar('\n') == EOF || fflush(stdout))
			return 2;
	}
	if (t.proc >= 0)
		close(t.proc);
	return 0;
}
