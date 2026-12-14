// SPDX-License-Identifier: GPL-2.0
/* Open disabled guest tracepoints on each vCPU and check the perf identity. */
#include <linux/perf_event.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	struct perf_event_attr attr = {
		.type = PERF_TYPE_TRACEPOINT,
		.size = sizeof(attr),
		.disabled = 1,
	};
	unsigned long long id, event;
	int cpu, fd;

	if (argc != 2 || sscanf(argv[1], "%llu", &event) != 1 || !event)
		return 2;
	attr.config = event;
	for (cpu = 0; cpu < 2; cpu++) {
		fd = syscall(__NR_perf_event_open, &attr, -1, cpu, -1, PERF_FLAG_FD_CLOEXEC);
		if (fd < 0) {
			perror("perf_event_open");
			return 1;
		}
		if (ioctl(fd, PERF_EVENT_IOC_ID, &id) || !id) {
			perror("PERF_EVENT_IOC_ID");
			return 1;
		}
		printf("event=%llu cpu=%d id=%llu\n", event, cpu, id);
		close(fd);
	}
	return 0;
}
