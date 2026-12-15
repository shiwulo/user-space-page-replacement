/* SPDX-License-Identifier: GPL-2.0 */
/* Bounded, per-task positive evidence for the daemon's next timer epoch.
 * The caller owns registration validity, expiry and the epoch sequence.
 * Close and reopen this object for every new process or registration.
 */
#ifndef UPAGER_ACCESS_FEED_H
#define UPAGER_ACCESS_FEED_H

#define MGLRU_PERF_PROBE_NO_MAIN
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "mglru-perf-probe.c" /* sysfs PMU discovery and format parsing only */
#pragma GCC diagnostic pop
#include "access-pmu.h"
#include "host-perf-client.h"
#include <cpuid.h>
#include <stddef.h>

#define AP_SYSFS "/sys/bus/event_source/devices"
static inline const char *ap_configure(struct perf_event_attr *attr, struct pmu_info *p,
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

#define AP_FEED_MAP (AP_RING_BYTES + AP_PAGE_BYTES)

struct ap_feed {
	int fd, err;
	const char *source, *reason;
	struct perf_event_mmap_page *meta;
	struct ap_loss losses;
	uint64_t base[2], start_ns, sequence;
	uint32_t owner;
	bool active, host, tagged;
	uint8_t raw[AP_RING_BYTES];
};

struct ap_report {
	struct ap_host_pages host_pages;
	const char *source, *reason;
	int err;
	unsigned samples, valid, overflow, unattributed;
	unsigned invalid, foreign, stale, outside, throttled, malformed;
	uint64_t lost;
	uint8_t hits[2][AP_FEED_HALF]; /* positive sample counts, saturating */
};

static inline uint64_t ap_feed_now(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* A successful mmap owns the fd, including fd 0. Zero-init is inert. */
static inline void ap_feed_close(struct ap_feed *f)
{
	if (f->meta)
		munmap(f->meta, AP_FEED_MAP);
	if (f->meta || f->host)
		close(f->fd);
	memset(f, 0, sizeof(*f));
	f->fd = -1;
	f->reason = "disabled";
}

static inline int ap_feed_failed(struct ap_feed *f, const char *reason, int err)
{
	ap_feed_close(f);
	f->reason = reason;
	f->err = err;
	return -err;
}

static inline int ap_feed_open(struct ap_feed *f, const char *mode, pid_t owner,
			       uint64_t anon_base, uint64_t file_base)
{
	struct perf_event_attr attr = { 0 };
	struct pmu_info pmu;
	char vendor[13] = { 0 };
	unsigned ax, bx, cx, dx;
	void *map;

	if (!f)
		return -EINVAL;
	memset(f, 0, sizeof(*f));
	f->fd = -1;
	f->reason = "disabled";
	if (!mode)
		return -EINVAL;
	if (!strcmp(mode, "disabled"))
		return 0;
	bool tagged = ap_host_tagged(mode);
	bool host = tagged || !strcmp(mode, "host-linux");

	if ((!host && strcmp(mode, "auto") && strcmp(mode, "all-loads")) ||
	    owner <= 0 || owner == getpid() || !anon_base || !file_base ||
	    (anon_base | file_base) % AP_PAGE_BYTES ||
	    anon_base > (UINT64_C(1) << 56) - AP_FEED_SPAN ||
	    file_base > (UINT64_C(1) << 56) - AP_FEED_SPAN ||
	    (anon_base < file_base + AP_FEED_SPAN && file_base < anon_base + AP_FEED_SPAN))
		return -EINVAL;
	if (host) {
		int fd = ap_host_open();

		if (fd < 0) {
			f->err = -fd;
			f->reason = "host_error";
		} else {
			f->host = true;
			f->tagged = tagged;
			f->fd = fd;
			f->reason = "missing_window";
		}
		return 0;
	}
	f->owner = owner;
	f->base[0] = anon_base;
	f->base[1] = file_base;
	__cpuid(0, ax, bx, cx, dx);
	memcpy(vendor, &bx, 4);
	memcpy(vendor + 4, &dx, 4);
	memcpy(vendor + 8, &cx, 4);
	__cpuid(1, ax, bx, cx, dx);
	f->source = "none";
	f->reason = ap_configure(&attr, &pmu, vendor, ax, !strcmp(mode, "all-loads"),
				 &f->source);
	if (f->reason)
		return 0;
	/* No inheritance. The perf fd pins this task and cannot retarget
	 * a later process reusing its pid. An exec terminates this event.
	 */
	attr.remove_on_exec = 1;
	f->fd = syscall(SYS_perf_event_open, &attr, owner, -1, -1, PERF_FLAG_FD_CLOEXEC);
	if (f->fd < 0) {
		f->err = errno;
		f->reason = "open_failed";
		return 0;
	}
	map = mmap(NULL, AP_FEED_MAP, PROT_READ | PROT_WRITE, MAP_SHARED, f->fd, 0);
	if (map == MAP_FAILED) {
		f->err = errno;
		f->reason = "mmap_failed";
		close(f->fd);
		f->fd = -1;
		return 0;
	}
	f->meta = map;
	return 0;
}

static inline int ap_feed_start(struct ap_feed *f)
{
	if (f->host) {
		int rc = f->active ? -EBUSY : ap_host_start(f->fd, ++f->sequence);

		if (rc)
			return ap_feed_failed(f, "host_error", -rc);
		f->start_ns = ap_host_ns(); /* after the enabled acknowledgement */
		f->active = true;
		return 0;
	}
	if (!f->meta)
		return 0; /* finish still publishes the PTE fallback */
	if (f->active)
		return ap_feed_failed(f, "double_start", EBUSY);
	f->start_ns = ap_feed_now();
	if (!f->start_ns || !++f->sequence)
		return ap_feed_failed(f, "clock_failed", EIO);
	if (ioctl(f->fd, PERF_EVENT_IOC_ENABLE, 0))
		return ap_feed_failed(f, "enable_failed", errno);
	f->active = true;
	return 0;
}

/* No raw addresses escape to reports. An invalid or gapped epoch cannot
 * supply even partial heat. The caller still validates per-slot identity.
 */
static inline void ap_feed_report(struct ap_feed *f, const struct ap_window *w,
				  bool scope_ok, struct ap_report *r)
{
	*r = (struct ap_report){
		.source = "pte", .samples = w->samples, .valid = w->valid,
		.unattributed = w->samples - w->valid, .overflow = w->overflow,
		.invalid = w->invalid, .foreign = w->foreign, .stale = w->stale,
		.outside = w->outside, .throttled = w->throttled, .lost = w->lost,
		.malformed = w->malformed,
	};
	if (!scope_ok)
		r->reason = "scope_gap";
	else if (w->malformed)
		r->reason = "malformed";
	else if (w->overflow)
		r->reason = "overflow";
	else if (w->lost)
		r->reason = "lost";
	else if (w->throttled)
		r->reason = "throttled";
	else if (w->foreign || w->stale)
		r->reason = "sampling_gap";
	else if (!w->samples)
		r->reason = "no_samples";
	else if (!w->valid)
		r->reason = "no_valid_addr";
	else if (!ap_complete(w, &w->scope))
		r->reason = "sampling_gap";
	else {
		r->source = f->source;
		r->reason = "ok";
		for (size_t j = 0; j < AP_PAGES; j++)
			r->hits[j / AP_FEED_HALF][j % AP_FEED_HALF] =
				w->hits[j] > UINT8_MAX ? UINT8_MAX : w->hits[j];
	}
}

static inline void ap_feed_finish(struct ap_feed *f, bool scope_ok, struct ap_report *r)
{
	struct ap_window w = {
		.scope = { .pid = f->owner, .tid = f->owner, .mm = 1,
			   .generation = f->sequence, .base = f->base[0], .file_base = f->base[1] },
		.start_ns = f->start_ns,
	};
	uint64_t counts[2];

	if (!f->active)
		goto fallback;
	f->active = false;
	if (f->host) {
		struct ap_host_pages pages = { 0 };
		uint64_t start = ap_host_ns();
		int rc = ap_host_stop_mode(f->fd, f->sequence, &pages, f->tagged);

		pages.elapsed_ns = ap_host_ns() - start;
		pages.armed_ns = f->start_ns;
		pages.stop_ns = start;
		/* The host must keep the serial connection open until the vCPU
		 * has consumed the complete second response. Never wait for an ACK. */
		if (!rc && f->tagged && f->sequence == 2 &&
		    write(f->fd, "ACK 2\n", 6) != 6)
			rc = -EIO;
		if (!rc && f->tagged && (!pages.armed_ns || start <= pages.armed_ns ||
					!pages.elapsed_ns || pages.elapsed_ns > UINT64_C(150000000)))
			rc = -ETIMEDOUT;
		if (rc) {
			ap_feed_failed(f, "host_error", -rc);
			goto fallback;
		}
		if (f->tagged && !scope_ok)
			pages = (struct ap_host_pages){ 0 };
		if (f->sequence == 2) {
			ap_feed_close(f);
			f->reason = "missing_window";
		}
		*r = (struct ap_report){ .source = "pte", .reason = "host_only",
					.host_pages = pages };
		return;
	}
	if (ioctl(f->fd, PERF_EVENT_IOC_DISABLE, 0)) {
		ap_feed_failed(f, "disable_failed", errno);
		goto fallback;
	}
	w.end_ns = ap_feed_now();
	size_t bytes = ap_snapshot(&w, f->meta, f->raw);
	ap_parse(&w, &w.scope, f->raw, bytes);
	memset(f->raw, 0, bytes);
	if (read(f->fd, counts, sizeof(counts)) != sizeof(counts)) {
		ap_feed_failed(f, "read_failed", EIO);
		goto fallback;
	}
	ap_settle_loss(&w, &f->losses, counts[1]);
	ap_feed_report(f, &w, scope_ok, r);
	return;
fallback:
	*r = (struct ap_report){ .source = "pte", .err = f->err,
				.reason = f->reason ? f->reason : "missing_window" };
}
#endif
