// SPDX-License-Identifier: GPL-2.0
/* Both endpoints are local sockets. Never open a hardware counter or tty. */
#define _GNU_SOURCE
#include "access-feed.h"
#include <assert.h>
#include <sys/socket.h>

#define COUNTS "samples=40 exact=40 nonzero=38 ram=36 lost=0 overflow=0 err=0 cycles=900 cycles_err=0"
#define ROW "RESULT 1 " COUNTS " sent="

static void queue_reply(int peer, const char *line)
{
	size_t n = strlen(line);

	assert(write(peer, line, n) == (ssize_t)n);
}

static void check_command(int peer, const char *line)
{
	char buf[32];
	ssize_t n = read(peer, buf, sizeof(buf));

	assert(n == (ssize_t)strlen(line) && !memcmp(buf, line, n));
}

static struct ap_host_pages decode(const char *row, bool tagged, int expected)
{
	int fd[2];
	struct ap_host_pages pages;
	int rc;

	memset(&pages, 0xff, sizeof(pages));
	assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd));
	queue_reply(fd[1], row);
	rc = tagged ? ap_host_stop_mode(fd[0], 1, &pages, true) : ap_host_stop(fd[0], 1, &pages);
	assert(rc == expected);
	check_command(fd[1], "STOP 1\n");
	if (rc)
		assert(!pages.n && !pages.pfn[0] && !pages.tag[0]);
	close(fd[0]);
	close(fd[1]);
	return pages;
}

static void test_wire(void)
{
	struct ap_host_pages p;
	char line[AP_HOST_CAP] = ROW "32 pages=";
	const char *bad[] = {
		ROW "1 pages=00100\n", ROW "1 pages=00100000\n", ROW "1 pages=00100aF\n",
		ROW "1 pages=000ff00\n", ROW "1 pages=8000000\n", ROW "2 pages=00100ff00100ff\n",
		ROW "0 pages=0\n", ROW "33 pages=\n", "RESULT 2 " COUNTS " sent=0 pages=\n",
	};
	const char *fault[] = {
		"lost=1", "overflow=1", "err=1", "cycles_err=1", "cycles=000",
		"samples=39", "nonzero=41", "ram=39", "ram=00", "exact=39",
	};

	assert(!ap_host_tagged(NULL) && !ap_host_tagged("host-linux"));
	assert(!ap_host_tagged("host-shadow2") && !ap_host_tagged("host"));
	assert(ap_host_tagged("host-shadow") && ap_host_tagged("host-protect"));
	p = decode(ROW "1 pages=00100\n", false, 0);
	assert(p.n == 1 && p.pfn[0] == 256 && !p.tag[0]);
	decode(ROW "1 pages=0010000\n", false, -EPROTO);
	decode(ROW "2 pages=0010000100\n", false, -EPROTO);
	p = decode(ROW "3 pages=00100007ffff0000100ff\n", true, 0);
	assert(p.n == 3 && p.pfn[0] == 256 && p.pfn[1] == 524287 && p.pfn[2] == 256);
	assert(!p.tag[0] && !p.tag[1] && p.tag[2] == 255);
	assert(!decode(ROW "0 pages=\n", true, 0).n);
	for (unsigned i = 0; i < 32; i++)
		sprintf(line + strlen(line), "%05x%02x", 256 + i, i);
	strcat(line, "\n");
	p = decode(line, true, 0);
	assert(p.n == 32 && p.pfn[31] == 287 && p.tag[31] == 31);
	for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++)
		decode(bad[i], true, -EPROTO);
	for (unsigned i = 0; i < sizeof(fault) / sizeof(*fault); i++) {
		char field[32] = { 0 };
		size_t len = strchr(fault[i], '=') - fault[i] + 1;
		char *value;

		memcpy(field, fault[i], len);
		strcpy(line, ROW "1 pages=00100ff\n");
		value = strstr(line, field);
		assert(value && value[strlen(fault[i])] == ' ');
		memcpy(value, fault[i], strlen(fault[i]));
		decode(line, true, -EPROTO);
	}
}

static void test_feed(bool scope_ok, bool bad)
{
	int fd[2];
	struct ap_report r;
	struct ap_feed f = { .host = true, .tagged = true };

	assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd));
	f.fd = fd[0];
	queue_reply(fd[1], "STARTED 1\n");
	assert(!ap_feed_start(&f));
	check_command(fd[1], "START 1\n");
	queue_reply(fd[1], ROW "1 pages=00100fa\n");
	ap_feed_finish(&f, scope_ok, &r);
	check_command(fd[1], "STOP 1\n");
	assert(!strcmp(r.source, "pte") && !strcmp(r.reason, "host_only"));
	assert(r.host_pages.n == scope_ok && r.host_pages.tag[0] == (scope_ok ? 250 : 0));
	assert(!r.hits[1][250] && !f.active && f.host);
	queue_reply(fd[1], "STARTED 2\n");
	assert(!ap_feed_start(&f));
	check_command(fd[1], "START 2\n");
	queue_reply(fd[1], bad ? ROW "0 pages=\n" : "RESULT 2 " COUNTS " sent=1 pages=0010101\n");
	ap_feed_finish(&f, true, &r);
	check_command(fd[1], bad ? "STOP 2\n" : "STOP 2\nACK 2\n");
	assert(!strcmp(r.source, "pte") && !strcmp(r.reason, bad ? "host_error" : "host_only"));
	assert(r.err == (bad ? EPROTO : 0) && r.host_pages.n == !bad);
	assert(r.host_pages.tag[0] == !bad && !r.hits[1][1] && f.fd == -1 && !f.host);
	ap_feed_finish(&f, true, &r);
	assert(!r.host_pages.n && !strcmp(r.reason, bad ? "host_error" : "missing_window"));
	close(fd[1]);
}

int main(void)
{
	test_wire();
	test_feed(true, false);
	test_feed(false, false);
	test_feed(true, true);
	puts("HOST_TAG_SYNTH formats=ok bounds=ok counts=ok scope=ok windows=ok");
	return 0;
}
