// SPDX-License-Identifier: GPL-2.0
/* Post-window probes. The parent has only used mincore on its mapping. */
struct read_totals {
	unsigned long ios, sectors;
};

static struct read_totals read_disk_totals(void)
{
	struct read_totals t;
	unsigned long merged;
	FILE *f = fopen("/sys/block/vdb/stat", "r");

	check(f && fscanf(f, "%lu %lu %lu", &t.ios, &merged, &t.sectors) == 3 &&
	      !fclose(f), "vdb read totals");
	return t;
}

static void probe_extremes(unsigned char *file, int low, int recorded, int two)
{
	unsigned bound[2] = { PAGES, 0 };
	const char prefix[] = "QD_INDEX gen=2 ";
	FILE *f = fopen("/quota.log", "r");
	char line[1024];

	check(f != NULL, "open index log");
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, prefix, sizeof(prefix) - 1))
			continue;
		char *p = strstr(line, " ids=");

		check(p && strchr(line, '\n'), "index list");
		p += 5;
		for (;;) {
			char *end;
			unsigned long id = strtoul(p, &end, 10);

			check(end > p && id < PAGES, "file index");
			if (id < bound[0])
				bound[0] = id;
			if (id > bound[1])
				bound[1] = id;
			if (*end == '\n')
				break;
			check(*end == ',', "index delimiter");
			p = end + 1;
		}
	}
	check(!ferror(f) && !fclose(f) && bound[0] < bound[1], "extreme offsets");
	if (recorded) {
		bound[0] = 4096;
		bound[1] = 5120;
	}
	/* Fixed read order across both arms. Only the retention choice changes. */
	for (unsigned i = 0; i < (two ? 4 : 2); i++) {
		unsigned index = two ? 4096 + i * 512 : bound[i];
		unsigned off = index * PAGE;
		unsigned char vec = 0;
		int hit = (i < (two ? 2 : 1)) == low;

		check(!mincore(file + off, PAGE, &vec) && (vec & 1) == hit, "pre-probe residency");
		struct read_totals a = read_disk_totals();

		for (unsigned j = 0; j < PAGE; j++)
			check(file[off + j] == tag(off + j), "probe contents");
		struct read_totals b = read_disk_totals();

		printf("MIX_PROBE index=%u hit=%u ios0=%lu ios1=%lu sectors0=%lu sectors1=%lu\n",
		       index, hit, a.ios, b.ios, a.sectors, b.sectors);
		check(b.ios == a.ios + !hit && b.sectors == a.sectors + (hit ? 0 : PAGE / 512),
		      "probe read accounting");
		check(!mincore(file + off, PAGE, &vec) && (vec & 1), "post-probe residency");
	}
}
