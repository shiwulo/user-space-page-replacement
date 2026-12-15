// SPDX-License-Identifier: GPL-2.0
#ifndef UP_BATCH_TEST_H
#define UP_BATCH_TEST_H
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

#endif
