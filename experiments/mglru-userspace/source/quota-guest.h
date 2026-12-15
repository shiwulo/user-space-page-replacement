// SPDX-License-Identifier: GPL-2.0
/* The controller observes the daemon's standard output only. */
#include <signal.h>

static pid_t start_quota(const char *policy)
{
	int log = open("/quota.log", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
	char line[1024];
	unsigned staged = 0;

	check(log >= 0, "create daemon log");
	pid_t daemon = fork();

	check(daemon >= 0, "start daemon");
	if (!daemon) {
		check(dup2(log, STDOUT_FILENO) == STDOUT_FILENO, "daemon output");
		execl("/bin/upager-quota", "upager-quota", "--cgroup", CG,
		      "--policy", policy, NULL);
		_exit(127);
	}
	close(log);
	for (unsigned i = 0; i < 500 && staged < 2; i++) {
		FILE *f = fopen("/quota.log", "r");

		check(f != NULL, "read daemon log");
		staged = 0;
		while (fgets(line, sizeof(line), f))
			if (!strncmp(line, "QD_STAGED ", 10) && strchr(line, '\n'))
				staged++;
		check(!ferror(f) && !fclose(f), "read staged");
		if (staged < 2)
			usleep(10000);
	}
	check(staged == 2, "daemon idle refresh");
	return daemon;
}

static void stop_quota(pid_t pid, unsigned long current)
{
	char line[1024];

	check(!kill(pid, SIGTERM), "stop daemon");
	int success = join(pid);
	FILE *f = fopen("/quota.log", "r");

	check(f != NULL, "daemon report");
	while (fgets(line, sizeof(line), f))
		fputs(line, stdout);
	check(!ferror(f) && !fclose(f) && success, "daemon exit");
	printf("MIX_EXIT current=%lu\n", current);
}
