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
#include <sys/stat.h>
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
#if defined(UPAGER_MINUTE_RAW) && (!defined(UPAGER_BYTE_AUDIT) || !defined(UPAGER_TCG_CONTROL) || defined(UPAGER_TAGGED))
#error "UPAGER_MINUTE_RAW is only for the nine-window TCG byte audit"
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

struct sample {
	struct perf_event_header header;
	uint32_t pid, tid;
#ifdef UPAGER_MINUTE_RAW
	uint64_t time;
#endif
	uint64_t addr;
};
#ifdef UPAGER_MINUTE_RAW
_Static_assert(sizeof(struct sample) == 32, "TID + TIME + ADDR layout");
static uint64_t monotonic_ns(void);
struct clock_mark {
	uint64_t mono_lo, tsc, mono_hi, caps, zero, mult, shift, seq;
};
_Static_assert(sizeof(struct clock_mark) == 8 * 8, "clock mark layout");
#else
_Static_assert(sizeof(struct sample) == 24, "TID + ADDR layout");
#endif

struct window {
	int pebs, cycles, err, cycles_err;
	struct perf_event_mmap_page *meta;
	uint64_t samples, exact, nonzero, ram, lost, guest_cycles;
	unsigned overflow;
	unsigned n, pages[MAX_PAGES];
#ifdef UPAGER_BYTE_AUDIT
	uint64_t private_hva[RING_BYTES / sizeof(struct sample)];
#endif
#ifdef UPAGER_MINUTE_RAW
	struct perf_event_attr attr;
	uint64_t before_ns, after_ns, head, tail, counters[4];
	struct clock_mark marks[4];
	bool clock_error;
	unsigned throttle, unthrottle;
	const uint8_t *raw;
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
#ifdef UPAGER_MINUTE_RAW
		/* Keep the default perf clock so Intel can convert the PEBS TSC.
		 * Record the mmap conversion at both ioctl boundaries. */
		.sample_type = PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_ADDR,
		.read_format = PERF_FORMAT_LOST | PERF_FORMAT_TOTAL_TIME_ENABLED |
			       PERF_FORMAT_TOTAL_TIME_RUNNING,
#else
		.sample_type = PERF_SAMPLE_TID | PERF_SAMPLE_ADDR,
		.read_format = PERF_FORMAT_LOST,
#endif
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
#ifdef UPAGER_MINUTE_RAW
	w->attr = pebs;
#endif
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
#ifdef UPAGER_MINUTE_RAW
			w->throttle += h.type == PERF_RECORD_THROTTLE;
			w->unthrottle += h.type == PERF_RECORD_UNTHROTTLE;
#endif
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
	uint64_t tail = m->data_tail, bytes = head - tail;
#ifdef UPAGER_MINUTE_RAW
	uint64_t counters[4];
#else
	uint64_t counters[2];
#endif
	uint64_t drops;
	size_t off = tail % RING_BYTES, first = RING_BYTES - off;
	ssize_t n = read(w->pebs, counters, sizeof(counters));

	if (n != sizeof(counters))
		return n < 0 ? errno : EIO;
	drops = counters[sizeof(counters) / sizeof(*counters) - 1];
	if (bytes > RING_BYTES) {
		w->lost = drops;
		w->overflow++;
		return EOVERFLOW;
	}
	if (first > bytes)
		first = bytes;
	memcpy(raw, ring + off, first);
	memcpy(raw + first, ring, bytes - first);
#ifdef UPAGER_MINUTE_RAW
	/* drain() owns this copy until the next window. Save every record,
	 * including zero addresses and loads outside guest RAM. */
	w->raw = raw;
	w->head = head;
	w->tail = tail;
	memcpy(w->counters, counters, sizeof(counters));
#endif
	__atomic_store_n(&m->data_tail, head, __ATOMIC_RELEASE);
	return parse(w, t, raw, bytes, drops);
}

#ifdef UPAGER_MINUTE_RAW
static void mark_clock(struct window *w, unsigned index)
{
	const struct perf_event_mmap_page *m = w->meta;
	struct clock_mark *p = &w->marks[index];

	if (w->err || w->clock_error)
		return;
	/* Copy one consistent perf userpage snapshot, including the TSC.
	 * Leave w->err clear on clock failure so DISABLE still runs. */
	for (unsigned i = 0; i < 1024; i++) {
		uint32_t seq = __atomic_load_n(&m->lock, __ATOMIC_ACQUIRE);
		uint32_t hi, lo;

		if (seq & 1)
			continue;
		p->seq = seq;
		p->caps = __atomic_load_n(&m->capabilities, __ATOMIC_RELAXED);
		p->zero = __atomic_load_n(&m->time_zero, __ATOMIC_RELAXED);
		p->mult = __atomic_load_n(&m->time_mult, __ATOMIC_RELAXED);
		p->shift = __atomic_load_n(&m->time_shift, __ATOMIC_RELAXED);
		p->mono_lo = monotonic_ns();
		__asm__ volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
		p->tsc = ((uint64_t)hi << 32) | lo;
		p->mono_hi = monotonic_ns();
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&m->lock, __ATOMIC_RELAXED) != seq)
			continue;
		/* cap_user_time and cap_user_time_zero, no truncated counter. */
		if ((p->caps & 0x38) == 0x18 && p->mult && p->shift < 64)
			return;
		break;
	}
	w->clock_error = true;
}
#endif

static void start(struct window *w, const struct target *t)
{
	int err = verify(t);

	if (err) {
		w->err = w->cycles_err = err;
		return;
	}
	if (!w->cycles_err && ioctl(w->cycles, PERF_EVENT_IOC_ENABLE, 0))
		w->cycles_err = errno;
#ifdef UPAGER_MINUTE_RAW
	w->before_ns = monotonic_ns();
	mark_clock(w, 0);
#endif
	if (!w->err && ioctl(w->pebs, PERF_EVENT_IOC_ENABLE, 0))
		w->err = errno;
#ifdef UPAGER_MINUTE_RAW
	mark_clock(w, 1);
#endif
}

static void stop(struct window *w, const struct target *t)
{
	ssize_t n;
	int err;

#ifdef UPAGER_MINUTE_RAW
	mark_clock(w, 2);
#endif
	if (!w->err && ioctl(w->pebs, PERF_EVENT_IOC_DISABLE, 0))
		w->err = errno;
#ifdef UPAGER_MINUTE_RAW
	mark_clock(w, 3);
	w->after_ns = monotonic_ns();
#endif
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

#ifdef UPAGER_MINUTE_RAW
/* Only fixed reason codes and aggregate counters may travel on error. */
static int report_failure(FILE *stream, unsigned window, const char *stage,
			  const struct window *w)
{
	const char *reason;

	if (w->throttle || w->unthrottle)
		reason = "throttled";
	else if (w->overflow)
		reason = "overflow";
	else if (w->lost)
		reason = "lost";
	else if (w->err == EPROTO && w->raw)
		reason = "invalid_record";
	else if (w->err)
		reason = "perf";
	else if (w->clock_error)
		reason = "clock";
	else if (w->cycles_err || !w->guest_cycles)
		reason = "cycles";
	else if (w->exact != w->samples)
		reason = "inexact";
	else
		reason = "empty";
	fprintf(stream, "PERF_ERROR window=%u stage=%s reason=%s err=%d cycles_err=%d"
		" bytes=%" PRIu64 " samples=%" PRIu64 " lost=%" PRIu64
		" overflow=%u throttle=%u unthrottle=%u\n",
		window, stage, reason, w->err, w->cycles_err, w->head - w->tail,
		w->samples, w->lost, w->overflow, w->throttle, w->unthrottle);
	fflush(stream);
	return 2;
}
#endif

int main(int argc, char **argv)
{
	struct target t;

#ifdef UPAGER_MINUTE_RAW
	struct stat st;

	/* The launcher owns the private files. This helper accepts no
	 * output pathname and only sends records over the controller pipe. */
	if (fstat(STDOUT_FILENO, &st) || !S_ISFIFO(st.st_mode))
		return 2;
#endif
	(void)argv;
	if (argc != 1 || !setup(&t))
		return 2;
	for (unsigned i = 1; i <= WINDOWS; i++) {
		struct window w = { .pebs = -1, .cycles = -1, .meta = MAP_FAILED };

		prepare(&w, &t);
#ifdef UPAGER_MINUTE_RAW
		const char *stage = w.err || w.cycles_err ? "prepare" : "stop";
#endif
		if (i == 1) {
#ifdef UPAGER_MINUTE_RAW
			if (w.err)
				report_failure(stderr, i, stage, &w);
#endif
			if (printf("READY errno=%d\n", w.err) < 0 || fflush(stdout))
				return 2;
			if (w.err)
				return 1;
		}
		if (!command("START", i))
			return 2;
		start(&w, &t);
#ifdef UPAGER_MINUTE_RAW
		if ((w.err || w.cycles_err) && !strcmp(stage, "stop"))
			stage = "enable";
#endif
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
#ifdef UPAGER_MINUTE_RAW
		/* Framed, native x86-64 perf ABI. Only emit raw addresses when
		 * the post-disable target and every sample identity checked out. */
		if (w.err || w.cycles_err || w.clock_error || !w.guest_cycles || !w.raw || !w.samples ||
		    w.lost || w.overflow || w.exact != w.samples)
			return report_failure(stdout, i, stage, &w);
		if (printf("PERF2 %u %d %d %" PRIu64 " %" PRIu64
					  " %" PRIu64 " %" PRIu64 " %" PRIu64 " %zu %" PRIu64 "\n",
					  i, t.tgid, t.tid, t.base, w.before_ns, w.after_ns,
					  w.head, w.tail, sizeof(w.attr), w.guest_cycles) < 0 ||
		    fwrite(&w.attr, sizeof(w.attr), 1, stdout) != 1 ||
		    fwrite(w.counters, sizeof(w.counters), 1, stdout) != 1 ||
		    fwrite(w.marks, sizeof(w.marks), 1, stdout) != 1 ||
		    fwrite(w.raw, 1, w.head - w.tail, stdout) != w.head - w.tail)
			return 2;
#endif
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
