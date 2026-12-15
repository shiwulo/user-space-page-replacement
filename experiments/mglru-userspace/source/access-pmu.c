// SPDX-License-Identifier: GPL-2.0
/* Isolated guest only. The private serial log includes raw userspace samples.
 * Do not export it. This probe never asks for physical addresses or IPs.
 */
#define MGLRU_PERF_PROBE_NO_MAIN
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "mglru-perf-probe.c" /* sysfs PMU discovery and format parsing only */
#pragma GCC diagnostic pop
#include "access-pmu.h"
#include <cpuid.h>
#include <sys/timerfd.h>

#define AP_SYSFS "/sys/bus/event_source/devices"
#define AP_INTERVAL_NS 8000000U
#define AP_BYTES (AP_PAGES * AP_PAGE_BYTES)
#define AP_MAP_BYTES (AP_PAGE_BYTES + AP_RING_BYTES)
#define AP_HALF (AP_PAGES / 2)

struct capture {
	struct ap_window w;
	uint64_t ticks, loads, loss_counter;
	size_t bytes;
	uint8_t raw[AP_RING_BYTES];
};

static uint64_t mono_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* A single-threaded, self-scoped event has no inheritance. Neither fork,
 * exec nor a change to the benchmark VMA occurs between enable and drain.
 * Each new address-space lifetime needs a new fd and registration, and a
 * changed VMA invalidates the generation even when its address is reused.
 */
static int record_windows(int fd, struct perf_event_mmap_page *meta, int timer,
			  const struct ap_scope *scope, struct capture cap[2],
			  unsigned *windows)
{
	struct itimerspec it = { .it_interval.tv_nsec = AP_INTERVAL_NS,
				 .it_value.tv_nsec = AP_INTERVAL_NS };
	struct ap_loss losses = { 0 };
	uint32_t rng = 0x2d13b941;

	if (timerfd_settime(timer, 0, &it, NULL))
		return -1;
	for (unsigned i = 0; i < 2; i++) {
		const volatile uint8_t *hot = (void *)(uintptr_t)(scope->base + i * AP_BYTES / 2);
		struct capture *c = &cap[i];
		struct ap_window *w = &c->w;
		uint64_t counters[2];
		ssize_t n;

		w->scope = *scope;
		w->start_ns = mono_ns();
		if (!w->start_ns || ioctl(fd, PERF_EVENT_IOC_ENABLE, 0))
			return -1;
		for (;;) {
			/* Random lines in only one half of the registration. */
			for (int j = 0; j < 4096; j++) {
				rng ^= rng << 13;
				rng ^= rng >> 17;
				rng ^= rng << 5;
				(void)hot[(rng % (AP_BYTES / 2)) & ~63U];
			}
			c->loads += 4096;
			n = read(timer, &c->ticks, sizeof(c->ticks));
			if (n == sizeof(c->ticks))
				break;
			if (n >= 0 || (errno != EAGAIN && errno != EINTR))
				return -1;
			if (c->loads >= (1U << 27)) {
				errno = ETIMEDOUT;
				return -1;
			}
		}
		/* One timer wake snapshots and processes at most one 64 KiB
		 * interval. Never replay missed ticks as empty observations.
		 */
		if (ioctl(fd, PERF_EVENT_IOC_DISABLE, 0))
			return -1;
		w->end_ns = mono_ns();
		c->bytes = ap_snapshot(w, meta, c->raw);
		ap_parse(w, scope, c->raw, c->bytes);
		*windows = i + 1;
		if (read(fd, counters, sizeof(counters)) != sizeof(counters)) {
			errno = EIO;
			return -1;
		}
		c->loss_counter = counters[1];
		ap_settle_loss(w, &losses, c->loss_counter);
	}
	return 0;
}

static const char *configure(struct perf_event_attr *attr, struct pmu_info *p,
			     const char *vendor, unsigned signature, bool all_loads,
			     const char **source)
{
	memset(p, 0, sizeof(*p));
	p->type = -1;
	strcpy(p->dir, "none");
	attr->size = sizeof(*attr);
	attr->sample_type = AP_SAMPLE_TYPE;
	attr->read_format = PERF_FORMAT_LOST;
	attr->disabled = 1;
	attr->exclude_kernel = 1;
	attr->exclude_hv = 1;
	attr->use_clockid = 1;
	attr->clockid = CLOCK_MONOTONIC;
	if (all_loads && (strcmp(vendor, "GenuineIntel") || signature != 0xa06d1))
		return "unsupported_model";
	if (!strcmp(vendor, "GenuineIntel")) {
		discover_pmu(AP_SYSFS, p);
		if (p->type < 0)
			return "no_pmu";
		if (all_loads) {
			/* Granite Rapids MEM_INST_RETIRED.ALL_LOADS has Data_LA,
			 * independent of the latency event's extra MSR. See
			 * intel_glc_pebs_event_constraints in intel/ds.c.
			 */
			if (p->type != PERF_TYPE_RAW || strcmp(p->dir, "cpu"))
				return "no_cpu_pmu";
			p->event_val = 0xd0;
			attr->config = 0x81d0;
		} else {
			if (!p->has_mem_loads)
				return "no_mem_loads";
			if (!p->format_ok || !p->event_val)
				return "bad_format";
			attr->config = p->config;
			attr->config1 = p->config1;
			attr->config2 = p->config2;
		}
		attr->precise_ip = 2;
		attr->sample_period = 16381;
		*source = "pebs";
	} else if (!strcmp(vendor, "AuthenticAMD")) {
		char fmt[64];

		strcpy(p->dir, "ibs_op");
		p->type = read_sysfs_int(AP_SYSFS "/ibs_op/type", -1);
		if (p->type < 0)
			return "no_ibs_op";
		/* arch/x86/events/amd/ibs.c requires swfilt for user-only
		 * events. IBS Op supplies ADDR only for a valid linear address.
		 */
		if (read_sysfs_line(AP_SYSFS "/ibs_op/format/swfilt", fmt, sizeof(fmt)) ||
		    strcmp(fmt, "config2:0"))
			return "no_ibs_swfilt";
		attr->config2 = 1;
		attr->sample_period = 65536;
		*source = "ibs";
	} else {
		return "unsupported_vendor";
	}
	attr->type = p->type;
	return NULL;
}

/* Print the exact native-endian event records after both timers, never
 * perform serial I/O from the measured region or the bounded drain.
 */
static void archive(unsigned i, const struct capture *c)
{
	unsigned seq = 0;
	size_t pos = 0;

	while (pos < c->bytes) {
		struct perf_event_header h;
		size_t n = c->bytes - pos;

		if (n >= sizeof(h)) {
			memcpy(&h, c->raw + pos, sizeof(h));
			if (h.size >= sizeof(h) && h.size <= n)
				n = h.size;
		}
		if (n > 32)
			n = 32;
		printf("ACCESS_PMU_RAW window=%u seq=%u hex=", i, seq++);
		for (size_t k = 0; k < n; k++)
			printf("%02x", c->raw[pos + k]);
		putchar('\n');
		pos += n;
	}
}

int main(int argc, char **argv)
{
	static struct capture cap[2];
	struct perf_event_attr attr = { 0 };
	struct pmu_info p;
	struct perf_event_mmap_page *meta = MAP_FAILED;
	struct ap_scope scope = { .pid = getpid(), .tid = syscall(SYS_gettid),
				  .mm = 1, .generation = 1 };
	unsigned ax, bx, cx, dx, windows = 0;
	char vendor[13] = { 0 };
	const char *source = "none", *reason, *status = "unverified";
	unsigned samples = 0, valid = 0, overflow = 0;
	uint64_t lost = 0;
	bool failed = false, complete = true, thin = false;
	int fd = -1, timer = -1, err = 0;

	__cpuid(0, ax, bx, cx, dx);
	memcpy(vendor, &bx, 4);
	memcpy(vendor + 4, &dx, 4);
	memcpy(vendor + 8, &cx, 4);
	__cpuid(1, ax, bx, cx, dx);
	bool all_loads = argc == 2 && !strcmp(argv[1], "--all-loads");

	reason = configure(&attr, &p, vendor, ax, all_loads, &source);
	if (argc == 2 && !strcmp(argv[1], "--disabled"))
		reason = "disabled";
	else if (argc != 1 && !all_loads)
		return 2;
	if (!reason) {
		uint8_t *buf = mmap(NULL, AP_BYTES, PROT_READ | PROT_WRITE,
				    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		if (buf == MAP_FAILED) {
			err = errno;
			reason = "allocation_failed";
			failed = true;
		} else {
			memset(buf, 0x5a, AP_BYTES);
			scope.base = (uintptr_t)buf;
		}
	}
	printf("ACCESS_PMU_CONFIG vendor=%s signature=%x pmu=%s type=%d event=%" PRIu64
	       " config=%llu config1=%llu config2=%llu precise=%u period=%llu"
	       " sample_type=%llu interval_ns=%u pid=%u tid=%u base=%" PRIu64
	       " pages=%u mm=%" PRIu64 " generation=%" PRIu64 "\n",
	       vendor, ax, p.dir, p.type, p.event_val, attr.config, attr.config1,
	       attr.config2, attr.precise_ip, attr.sample_period, attr.sample_type,
	       AP_INTERVAL_NS, scope.pid, scope.tid, scope.base, AP_PAGES,
	       scope.mm, scope.generation);
	if (reason)
		goto done;
	fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC);
	if (fd < 0) {
		err = errno;
		reason = "open_failed";
		goto done;
	}
	meta = mmap(NULL, AP_MAP_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (meta == MAP_FAILED) {
		err = errno;
		reason = "mmap_failed";
		goto done;
	}
	timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (timer < 0 || record_windows(fd, meta, timer, &scope, cap, &windows)) {
		err = errno;
		reason = "record_failed";
		failed = true;
	}
	close(fd);
	fd = -1;
	for (unsigned i = 0; i < windows; i++) {
		const struct ap_window *w = &cap[i].w;
		unsigned hot_hits = 0, hot_pages = 0, unsampled = 0;

		archive(i, &cap[i]);
		for (unsigned j = 0; j < AP_PAGES; j++) {
			if (j / AP_HALF == i) {
				hot_hits += w->hits[j];
				hot_pages += !!w->hits[j];
			}
			unsampled += !w->hits[j];
		}
		printf("ACCESS_PMU_WINDOW window=%u hot=%u start_ns=%" PRIu64
		       " end_ns=%" PRIu64 " ticks=%" PRIu64 " loads=%" PRIu64
		       " samples=%u valid=%u hot_hits=%u cold_hits=%u hot_pages=%u"
		       " unsampled=%u invalid=%u foreign=%u stale=%u outside=%u"
		       " lost=%" PRIu64 " overflow=%u malformed=%u throttled=%u"
		       " loss_counter=%" PRIu64 "\n",
		       i, i, w->start_ns, w->end_ns, cap[i].ticks, cap[i].loads,
		       w->samples, w->valid, hot_hits, w->valid - hot_hits, hot_pages,
		       unsampled, w->invalid, w->foreign, w->stale, w->outside,
		       w->lost, w->overflow, w->malformed, w->throttled, cap[i].loss_counter);
		samples += w->samples;
		valid += w->valid;
		overflow += w->overflow;
		if (w->lost > UINT64_MAX - lost) {
			reason = "loss_overflow";
			failed = true;
		} else {
			lost += w->lost;
		}
		thin |= hot_hits < 8 || hot_pages < 4;
		complete &= ap_complete(w, &scope) && cap[i].ticks == 1;
		if (w->malformed || w->valid != hot_hits) {
			failed = true;
			reason = w->malformed ? "malformed" : "wrong_region";
		}
	}
	if (!failed) {
		if (!samples)
			reason = "no_samples";
		else if (!valid)
			reason = "no_valid_addr";
		else if (!complete)
			reason = "sampling_gap";
		else if (thin)
			reason = "insufficient_samples";
		else {
			reason = "ok";
			status = "verified";
		}
	}
done:
	if (timer >= 0)
		close(timer);
	if (meta != MAP_FAILED)
		munmap(meta, AP_MAP_BYTES);
	if (fd >= 0)
		close(fd);
	if (scope.base)
		munmap((void *)(uintptr_t)scope.base, AP_BYTES);
	if (failed)
		status = "failed";
	printf("ACCESS_PMU_RESULT status=%s source=%s fallback=%s reason=%s err=%d"
	       " windows=%u samples=%u valid=%u valid_ppm=%" PRIu64 " lost=%" PRIu64
	       " overflow=%u unattributed=%u\n", status, source,
	       !strcmp(status, "verified") ? "none" : "pte", reason, err, windows,
	       samples, valid, samples ? UINT64_C(1000000) * valid / samples : 0,
	       lost, overflow, samples - valid);
	return failed;
}
