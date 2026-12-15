// SPDX-License-Identifier: GPL-2.0
/* Isolated KVM guest probe for PEBS mem-loads (PERF_SAMPLE_ADDR | PERF_SAMPLE_PHYS_ADDR)
 * vs software PERF_COUNT_SW_CPU_CLOCK. Prints only aggregate counts and degradation reasons;
 * never prints raw virtual addresses, physical addresses, or PFNs.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/perf_event.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum {
	PAGE = 4096,
	BUF_PAGES = 1024,		/* 4 MiB bounded private working set */
	BUF_BYTES = BUF_PAGES * PAGE,
	RING_DATA_PAGES = 16,		/* 64 KiB ring buffer (power of two) */
	RING_DATA_BYTES = RING_DATA_PAGES * PAGE,
	HW_SAMPLE_PERIOD = 256,
	SW_SAMPLE_PERIOD_NS = 250000,	/* 250 us */
	MAX_LOADS = 4000000,
	LOAD_CHUNK = 65536,
	RUN_BUDGET_NS = 150000000,	/* 150 ms cap per probe */
};

struct pmu_info {
	char dir[64];
	char pmu_name[64];
	int type;
	int has_mem_loads;
	int format_ok;
	uint64_t config;
	uint64_t config1;
	uint64_t config2;
	uint64_t event_val;
	uint64_t umask_val;
	uint64_t ldlat_val;
	int max_precise;
	int pebs_format;
	int num_counters;
	int version;
};

struct sample_stats {
	uint64_t loads;
	uint64_t samples;
	uint64_t lost_records;
	uint64_t lost_samples;
	uint64_t addr_nonzero;
	uint64_t in_buf;
	uint64_t pa_nonzero;
	uint64_t valid_both;
	uint64_t bad_offset;
};

#ifndef MGLRU_PERF_PROBE_NO_MAIN
static long perf_open(struct perf_event_attr *attr, pid_t pid, int cpu,
		      int group_fd, unsigned long flags)
{
	return syscall(__NR_perf_event_open, attr, pid, cpu, group_fd, flags);
}
#endif

#ifndef MGLRU_PERF_PROBE_NO_MAIN
static uint64_t now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}
#endif

static int read_sysfs_line(const char *path, char *buf, size_t cap)
{
	FILE *f = fopen(path, "r");

	if (!f)
		return -1;
	if (!fgets(buf, (int)cap, f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	size_t n = strlen(buf);
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
		buf[--n] = '\0';
	return 0;
}

static int read_sysfs_int(const char *path, int fallback)
{
	char buf[64];
	char *end = NULL;
	long v;

	if (read_sysfs_line(path, buf, sizeof(buf)) != 0 || !buf[0])
		return fallback;
	errno = 0;
	v = strtol(buf, &end, 0);
	if (errno || end == buf || *end != '\0')
		return fallback;
	return (int)v;
}

static void sanitize_token(const char *in, char *out, size_t cap)
{
	size_t j = 0;

	for (size_t i = 0; in[i] && j + 1 < cap; i++) {
		unsigned char c = (unsigned char)in[i];
		if (isalnum(c) || c == '_' || c == '-' || c == '.')
			out[j++] = (char)c;
		else
			out[j++] = '_';
	}
	if (j == 0 && cap >= 5) {
		strcpy(out, "none");
		return;
	}
	out[j] = '\0';
}

/* Apply a sysfs format specification such as "config:0-7", "config1:0-15",
 * "config:23", or "config:0-7,32-35" to (config, config1, config2).
 */
static int apply_format_spec(const char *spec, uint64_t val,
			     uint64_t *cfg0, uint64_t *cfg1, uint64_t *cfg2)
{
	const char *colon = strchr(spec, ':');
	uint64_t *target = NULL;

	if (!colon)
		return -1;
	size_t klen = (size_t)(colon - spec);
	if (klen == 6 && !strncmp(spec, "config", 6))
		target = cfg0;
	else if (klen == 7 && !strncmp(spec, "config1", 7))
		target = cfg1;
	else if (klen == 7 && !strncmp(spec, "config2", 7))
		target = cfg2;
	else
		return -1;

	const char *p = colon + 1;
	if (!*p)
		return -1;
	unsigned shift = 0;
	while (*p) {
		char *end = NULL;
		unsigned long lo, hi;

		errno = 0;
		lo = strtoul(p, &end, 10);
		if (errno || end == p || lo >= 64)
			return -1;
		if (*end == '-') {
			p = end + 1;
			errno = 0;
			hi = strtoul(p, &end, 10);
			if (errno || end == p || hi < lo || hi >= 64)
				return -1;
		} else {
			hi = lo;
		}
		unsigned width = (unsigned)(hi - lo + 1);
		uint64_t mask = (width == 64) ? UINT64_MAX : ((UINT64_C(1) << width) - 1U);
		uint64_t chunk = (shift < 64) ? ((val >> shift) & mask) : 0;
		*target &= ~(mask << lo);
		*target |= chunk << lo;
		shift += width;
		if (*end == ',') {
			p = end + 1;
			if (!*p)
				return -1;
		} else if (*end == '\0') {
			break;
		} else {
			return -1;
		}
	}
	return 0;
}

static int parse_mem_loads_from_dir(const char *pmu_root, struct pmu_info *info)
{
	char path[512], evbuf[256];

	if (snprintf(path, sizeof(path), "%s/events/mem-loads", pmu_root) >= (int)sizeof(path))
		return -1;
	if (read_sysfs_line(path, evbuf, sizeof(evbuf)) != 0 || !evbuf[0]) {
		info->has_mem_loads = 0;
		return 0;
	}
	info->has_mem_loads = 1;

	char *save = NULL;
	char *tok = strtok_r(evbuf, ",", &save);
	int parsed = 0;
	while (tok) {
		char *eq = strchr(tok, '=');
		uint64_t val = 1;
		char key[64];

		if (eq) {
			size_t klen = (size_t)(eq - tok);
			if (klen == 0 || klen >= sizeof(key))
				return -1;
			memcpy(key, tok, klen);
			key[klen] = '\0';
			char *end = NULL;
			errno = 0;
			val = strtoull(eq + 1, &end, 0);
			if (errno || end == eq + 1 || *end != '\0')
				return -1;
		} else {
			if (!tok[0] || strlen(tok) >= sizeof(key))
				return -1;
			strcpy(key, tok);
		}

		char fmt_path[512], fmt_spec[128];
		if (snprintf(fmt_path, sizeof(fmt_path), "%s/format/%s", pmu_root, key) >=
		    (int)sizeof(fmt_path))
			return -1;
		if (read_sysfs_line(fmt_path, fmt_spec, sizeof(fmt_spec)) != 0)
			return -1;
		if (apply_format_spec(fmt_spec, val, &info->config, &info->config1,
				      &info->config2) != 0)
			return -1;
		if (!strcmp(key, "event"))
			info->event_val = val;
		else if (!strcmp(key, "umask"))
			info->umask_val = val;
		else if (!strcmp(key, "ldlat"))
			info->ldlat_val = val;
		parsed++;
		tok = strtok_r(NULL, ",", &save);
	}
	if (parsed > 0) {
		info->format_ok = 1;
		return 0;
	}
	return -1;
}

static void discover_pmu(const char *sysfs_base, struct pmu_info *info)
{
	memset(info, 0, sizeof(*info));
	strcpy(info->dir, "none");
	strcpy(info->pmu_name, "none");
	info->type = -1;
	info->max_precise = -1;
	info->pebs_format = -1;
	info->num_counters = -1;
	info->version = -1;

	/* Prefer "cpu", else scan cpu* devices (e.g. hybrid cpu_core) preferring mem-loads. */
	char chosen[64] = "";
	int chosen_has_ml = 0;
	DIR *d = opendir(sysfs_base);

	if (!d)
		return;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "cpu", 3) != 0)
			continue;
		if (strlen(de->d_name) >= sizeof(chosen))
			continue;
		char type_path[512], ml_path[512];
		if (snprintf(type_path, sizeof(type_path), "%s/%s/type", sysfs_base, de->d_name) >=
		    (int)sizeof(type_path))
			continue;
		if (read_sysfs_int(type_path, -1) < 0)
			continue;
		if (snprintf(ml_path, sizeof(ml_path), "%s/%s/events/mem-loads", sysfs_base,
			     de->d_name) >= (int)sizeof(ml_path))
			continue;
		int has_ml = (access(ml_path, R_OK) == 0);
		int is_cpu = !strcmp(de->d_name, "cpu");
		if (!chosen[0] || (has_ml && !chosen_has_ml) ||
		    (has_ml == chosen_has_ml && is_cpu)) {
			strcpy(chosen, de->d_name);
			chosen_has_ml = has_ml;
		}
	}
	closedir(d);
	if (!chosen[0])
		return;

	char root[256], path[512], raw[64];
	if (snprintf(root, sizeof(root), "%s/%s", sysfs_base, chosen) >= (int)sizeof(root))
		return;
	sanitize_token(chosen, info->dir, sizeof(info->dir));

	snprintf(path, sizeof(path), "%s/type", root);
	info->type = read_sysfs_int(path, -1);

	snprintf(path, sizeof(path), "%s/caps/pmu_name", root);
	if (read_sysfs_line(path, raw, sizeof(raw)) == 0)
		sanitize_token(raw, info->pmu_name, sizeof(info->pmu_name));

	snprintf(path, sizeof(path), "%s/caps/max_precise", root);
	info->max_precise = read_sysfs_int(path, -1);
	snprintf(path, sizeof(path), "%s/caps/pebs_format", root);
	info->pebs_format = read_sysfs_int(path, -1);
	snprintf(path, sizeof(path), "%s/caps/num_counters", root);
	info->num_counters = read_sysfs_int(path, -1);
	snprintf(path, sizeof(path), "%s/caps/version", root);
	info->version = read_sysfs_int(path, -1);

	(void)parse_mem_loads_from_dir(root, info);
}

static void ring_copy(const uint8_t *ring, uint64_t pos, void *dst, size_t len)
{
	size_t off = (size_t)(pos & (RING_DATA_BYTES - 1));
	size_t first = RING_DATA_BYTES - off;

	if (first >= len) {
		memcpy(dst, ring + off, len);
	} else {
		memcpy(dst, ring + off, first);
		memcpy((uint8_t *)dst + first, ring, len - first);
	}
}

static void drain_ring(struct perf_event_mmap_page *meta, uint64_t buf_start, uint64_t buf_end,
		       struct sample_stats *st)
{
	const uint8_t *ring = (const uint8_t *)meta + PAGE;
	uint64_t head = __atomic_load_n(&meta->data_head, __ATOMIC_ACQUIRE);
	uint64_t tail = meta->data_tail;

	while (tail < head) {
		struct perf_event_header hdr;

		if (head - tail < sizeof(hdr))
			break;
		ring_copy(ring, tail, &hdr, sizeof(hdr));
		if (hdr.size < sizeof(hdr) || head - tail < hdr.size)
			break;

		if (hdr.type == PERF_RECORD_SAMPLE && hdr.size >= sizeof(hdr) + 16) {
			uint64_t payload[2];

			ring_copy(ring, tail + sizeof(hdr), payload, sizeof(payload));
			uint64_t addr = payload[0];
			uint64_t pa = payload[1];

			st->samples++;
			if (addr != 0)
				st->addr_nonzero++;
			if (pa != 0)
				st->pa_nonzero++;
			if (addr >= buf_start && addr < buf_end) {
				st->in_buf++;
				if (pa != 0) {
					if ((addr & 0xfffULL) == (pa & 0xfffULL))
						st->valid_both++;
					else
						st->bad_offset++;
				}
			}
		} else if (hdr.type == PERF_RECORD_LOST && hdr.size >= sizeof(hdr) + 16) {
			uint64_t payload[2];

			ring_copy(ring, tail + sizeof(hdr), payload, sizeof(payload));
			st->lost_records++;
			st->lost_samples += payload[1];
		}
		tail += hdr.size;
	}
	__atomic_store_n(&meta->data_tail, tail, __ATOMIC_RELEASE);
}

#ifndef MGLRU_PERF_PROBE_NO_MAIN
static uint64_t run_random_loads(const volatile uint64_t *arr, size_t nwords,
				 struct perf_event_mmap_page *meta,
				 uint64_t buf_start, uint64_t buf_end,
				 struct sample_stats *st)
{
	uint64_t rng = UINT64_C(0x9e3779b97f4a7c15);
	uint64_t sink = 0;
	uint64_t start = now_ns();
	uint64_t done = 0;

	while (done < MAX_LOADS) {
		for (unsigned i = 0; i < LOAD_CHUNK; i++) {
			rng ^= rng >> 12;
			rng ^= rng << 25;
			rng ^= rng >> 27;
			size_t idx = (size_t)((rng * UINT64_C(2685821657736338717)) % nwords);
			sink += arr[idx];
		}
		done += LOAD_CHUNK;
		drain_ring(meta, buf_start, buf_end, st);
		if (start && now_ns() - start >= RUN_BUDGET_NS)
			break;
	}
	st->loads = done;
	return sink;
}

static int run_probe_fd(int fd, const volatile uint64_t *arr, size_t nwords,
			uint64_t buf_start, uint64_t buf_end,
			struct sample_stats *st, int *err_out, uint64_t *sink_out)
{
	void *map = mmap(NULL, (size_t)(1 + RING_DATA_PAGES) * PAGE,
			 PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

	if (map == MAP_FAILED) {
		*err_out = errno;
		return -1;
	}
	struct perf_event_mmap_page *meta = map;
	ioctl(fd, PERF_EVENT_IOC_RESET, 0);
	ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
	*sink_out ^= run_random_loads(arr, nwords, meta, buf_start, buf_end, st);
	ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);
	drain_ring(meta, buf_start, buf_end, st);
	munmap(map, (size_t)(1 + RING_DATA_PAGES) * PAGE);
	return 0;
}

int main(void)
{
	cpu_set_t cpus;
	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	(void)sched_setaffinity(0, sizeof(cpus), &cpus);

	uint8_t *buf = mmap(NULL, BUF_BYTES, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buf == MAP_FAILED) {
		perror("mmap buf");
		return 2;
	}
	for (size_t i = 0; i < BUF_BYTES; i += PAGE)
		buf[i] = (uint8_t)(1 + ((i / PAGE) % 251));

	unsigned char vec[BUF_PAGES];
	if (mincore(buf, BUF_BYTES, vec) != 0) {
		perror("mincore");
		return 2;
	}
	unsigned res = 0;
	for (unsigned i = 0; i < BUF_PAGES; i++)
		res += vec[i] & 1;
	if (res != BUF_PAGES) {
		fprintf(stderr, "working set not resident: %u/%u\n", res, BUF_PAGES);
		return 2;
	}

	uint64_t buf_start = (uint64_t)(uintptr_t)buf;
	uint64_t buf_end = buf_start + BUF_BYTES;
	const volatile uint64_t *arr = (const volatile uint64_t *)buf;
	size_t nwords = BUF_BYTES / sizeof(uint64_t);
	volatile uint64_t sink = 0;
	uint64_t sink_acc = 0;

	struct pmu_info pmu;
	discover_pmu("/sys/bus/event_source/devices", &pmu);
	printf("MGLRU_PERF_PMU pmu=%s type=%d pmu_name=%s mem_loads=%d "
	       "event=0x%" PRIx64 " umask=0x%" PRIx64 " ldlat=%" PRIu64
	       " max_precise=%d pebs_format=%d num_counters=%d version=%d\n",
	       pmu.dir, pmu.type, pmu.pmu_name, pmu.has_mem_loads,
	       pmu.event_val, pmu.umask_val, pmu.ldlat_val,
	       pmu.max_precise, pmu.pebs_format, pmu.num_counters, pmu.version);
	fflush(stdout);

	/* Probe A: Hardware PEBS mem-loads (PERF_SAMPLE_ADDR | PERF_SAMPLE_PHYS_ADDR). */
	struct sample_stats hw = { 0 };
	const char *hw_reason = "no_pmu";
	int hw_usable = 0, hw_errno = 0, hw_precise = 0;

	if (pmu.type < 0) {
		hw_reason = "no_pmu";
	} else if (!pmu.has_mem_loads) {
		hw_reason = "no_mem_loads";
	} else if (!pmu.format_ok) {
		hw_reason = "bad_format";
	} else {
		int fd = -1;
		for (int prec = 3; prec >= 2; prec--) {
			struct perf_event_attr attr;
			memset(&attr, 0, sizeof(attr));
			attr.type = (uint32_t)pmu.type;
			attr.size = sizeof(attr);
			attr.config = pmu.config;
			attr.config1 = pmu.config1;
			attr.config2 = pmu.config2;
			attr.sample_period = HW_SAMPLE_PERIOD;
			attr.sample_type = PERF_SAMPLE_ADDR | PERF_SAMPLE_PHYS_ADDR;
			attr.precise_ip = (uint64_t)prec;
			attr.disabled = 1;
			attr.exclude_kernel = 1;
			attr.exclude_hv = 1;
			errno = 0;
			fd = (int)perf_open(&attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC);
			if (fd >= 0) {
				hw_precise = prec;
				hw_errno = 0;
				break;
			}
			hw_errno = errno;
		}
		if (fd < 0) {
			hw_reason = "open_failed";
		} else {
			int map_err = 0;
			if (run_probe_fd(fd, arr, nwords, buf_start, buf_end,
					 &hw, &map_err, &sink_acc) != 0) {
				hw_reason = "mmap_failed";
				hw_errno = map_err;
			} else if (hw.samples == 0) {
				hw_reason = "no_samples";
			} else if (hw.valid_both == 0 || hw.bad_offset > 0) {
				hw_reason = "no_valid_addr";
			} else {
				hw_reason = "ok";
				hw_usable = 1;
			}
			close(fd);
		}
	}

	printf("MGLRU_PERF_HW usable=%d reason=%s errno=%d precise=%d period=%u "
	       "loads=%" PRIu64 " samples=%" PRIu64 " lost_records=%" PRIu64
	       " lost_samples=%" PRIu64 " addr_nonzero=%" PRIu64 " in_buf=%" PRIu64
	       " pa_nonzero=%" PRIu64 " valid_both=%" PRIu64 " bad_offset=%" PRIu64 "\n",
	       hw_usable, hw_reason, hw_errno, hw_precise, HW_SAMPLE_PERIOD,
	       hw.loads, hw.samples, hw.lost_records, hw.lost_samples,
	       hw.addr_nonzero, hw.in_buf, hw.pa_nonzero, hw.valid_both, hw.bad_offset);
	fflush(stdout);

	/* Probe B: Software PERF_COUNT_SW_CPU_CLOCK with same sample_type to contrast
	 * software timer samples vs real data VA/PA availability.
	 */
	struct sample_stats sw = { 0 };
	const char *sw_status = "open_failed";
	int sw_errno = 0;
	{
		struct perf_event_attr attr;
		memset(&attr, 0, sizeof(attr));
		attr.type = PERF_TYPE_SOFTWARE;
		attr.size = sizeof(attr);
		attr.config = PERF_COUNT_SW_CPU_CLOCK;
		attr.sample_period = SW_SAMPLE_PERIOD_NS;
		attr.sample_type = PERF_SAMPLE_ADDR | PERF_SAMPLE_PHYS_ADDR;
		attr.disabled = 1;
		attr.exclude_kernel = 1;
		attr.exclude_hv = 1;
		errno = 0;
		int fd = (int)perf_open(&attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC);
		if (fd < 0) {
			sw_errno = errno;
			sw_status = "open_failed";
		} else {
			int map_err = 0;
			if (run_probe_fd(fd, arr, nwords, buf_start, buf_end,
					 &sw, &map_err, &sink_acc) != 0) {
				sw_errno = map_err;
				sw_status = "mmap_failed";
			} else if (sw.samples == 0) {
				sw_status = "no_samples";
			} else {
				sw_status = "ok";
			}
			close(fd);
		}
	}

	sink = sink_acc;
	(void)sink;

	printf("MGLRU_PERF_SW status=%s errno=%d period=%u loads=%" PRIu64
	       " samples=%" PRIu64 " lost_records=%" PRIu64 " lost_samples=%" PRIu64
	       " addr_nonzero=%" PRIu64 " in_buf=%" PRIu64 " pa_nonzero=%" PRIu64
	       " valid_both=%" PRIu64 " bad_offset=%" PRIu64 "\n",
	       sw_status, sw_errno, SW_SAMPLE_PERIOD_NS,
	       sw.loads, sw.samples, sw.lost_records, sw.lost_samples,
	       sw.addr_nonzero, sw.in_buf, sw.pa_nonzero, sw.valid_both, sw.bad_offset);
	printf("MGLRU_PERF_DONE buf_pages=%u pebs_usable=%d sw_samples=%" PRIu64
	       " sw_data_valid=%" PRIu64 " hw_valid=%" PRIu64 "\n",
	       BUF_PAGES, hw_usable, sw.samples, sw.valid_both, hw.valid_both);
	fflush(stdout);

	munmap(buf, BUF_BYTES);
	return !strcmp(sw_status, "ok") && hw.bad_offset == 0 && sw.bad_offset == 0 ? 0 : 1;
}
#endif
