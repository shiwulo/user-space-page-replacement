/* SPDX-License-Identifier: GPL-2.0 */
/* Only aggregate counts and a bounded list of guest pages cross the
 * private link. Never persist page numbers or treat them as heat. */
#ifndef UPAGER_HOST_PERF_CLIENT_H
#define UPAGER_HOST_PERF_CLIENT_H

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define AP_HOST_CAP 512
struct ap_host_pages {
	unsigned n;
	uint32_t pfn[32];
};

static inline uint64_t ap_host_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return 0;
	return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + ts.tv_nsec;
}

/* The write and all partial reads share one deadline. Neither a slow
 * sender nor a stream of interrupts can restart the timeout. */
static inline int ap_host_exchange(int fd, const char *request, char reply[AP_HOST_CAP],
				   unsigned timeout_ms)
{
	size_t sent = 0, used = 0, size = strlen(request);
	uint64_t now = ap_host_ns();
	uint64_t end = now + timeout_ms * UINT64_C(1000000);

	if (!now)
		return -EIO;
	for (unsigned pass = 0; pass < AP_HOST_CAP + 32U; pass++) {
		struct pollfd p = { .fd = fd, .events = sent < size ? POLLOUT : POLLIN };
		struct timespec left;
		ssize_t n;
		int ret;

		now = ap_host_ns();
		if (!now || now >= end)
			return -ETIMEDOUT;
		left.tv_sec = (end - now) / 1000000000;
		left.tv_nsec = (end - now) % 1000000000;
		ret = ppoll(&p, 1, &left, NULL);
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0)
			return -errno;
		if (!ret || ap_host_ns() >= end)
			return -ETIMEDOUT;
		if (!(p.revents & p.events))
			return -EIO;
		if (sent < size)
			n = write(fd, request + sent, size - sent);
		else
			n = read(fd, reply + used, AP_HOST_CAP - used);
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (n <= 0)
			return n ? -errno : -EIO;
		if (sent < size) {
			sent += n;
			continue;
		}
		if (memchr(reply + used, 0, n))
			return -EPROTO;
		used += n;
		char *endline = memchr(reply + used - n, '\n', n);

		if (endline) {
			if (endline != reply + used - 1)
				return -EPROTO;
			*endline = 0;
			return 0;
		}
		if (used == AP_HOST_CAP)
			return -EMSGSIZE;
	}
	return -ETIMEDOUT;
}

static inline int ap_host_number(const char **cursor, const char *name, uint64_t *value)
{
	const char *s = *cursor;
	size_t len = strlen(name);
	char *end;

	if (strncmp(s, name, len))
		return -EPROTO;
	s += len;
	if (*s < '0' || *s > '9')
		return -EPROTO;
	errno = 0;
	*value = strtoull(s, &end, 10);
	if (errno || end - s > 20)
		return -EPROTO;
	*cursor = end;
	return 0;
}

static inline int ap_host_open(void)
{
	char line[AP_HOST_CAP];
	const char *cursor = line;
	struct termios tty;
	uint64_t error;
	int rc, fd = open("/dev/ttyS1", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
		return -errno;
	if (tcgetattr(fd, &tty)) {
		rc = -errno;
		goto fail;
	}
	cfmakeraw(&tty);
	tty.c_cflag &= ~(CSTOPB | CRTSCTS);
	tty.c_cflag |= CLOCAL | CREAD;
	if (cfsetispeed(&tty, B115200) || cfsetospeed(&tty, B115200) ||
	    tcsetattr(fd, TCSANOW, &tty)) {
		rc = -errno;
		goto fail;
	}
	rc = ap_host_exchange(fd, "OPEN 1\n", line, 3000);
	if (rc)
		goto fail;
	if (ap_host_number(&cursor, "READY errno=", &error) || *cursor || error > 4095) {
		rc = -EPROTO;
		goto fail;
	}
	if (!error)
		return fd;
	rc = -(int)error;
fail:
	close(fd);
	return rc;
}

static inline int ap_host_start(int fd, unsigned window)
{
	char reply[AP_HOST_CAP];
	int rc = ap_host_exchange(fd, window == 1 ? "START 1\n" : "START 2\n", reply, 50);

	if (rc)
		return rc;
	return strcmp(reply, window == 1 ? "STARTED 1" : "STARTED 2") ? -EPROTO : 0;
}

static inline int ap_host_stop(int fd, unsigned window, struct ap_host_pages *pages)
{
	char reply[AP_HOST_CAP];
	const char *cursor = reply;
	uint64_t id, samples, exact, nonzero, ram, lost, overflow, err, cycles, cycles_err, sent;
	int rc = ap_host_exchange(fd, window == 1 ? "STOP 1\n" : "STOP 2\n", reply, 50);

	if (rc)
		return rc;
	if (ap_host_number(&cursor, "RESULT ", &id) || id != window ||
	    ap_host_number(&cursor, " samples=", &samples) ||
	    ap_host_number(&cursor, " exact=", &exact) ||
	    ap_host_number(&cursor, " nonzero=", &nonzero) ||
	    ap_host_number(&cursor, " ram=", &ram) ||
	    ap_host_number(&cursor, " lost=", &lost) ||
	    ap_host_number(&cursor, " overflow=", &overflow) ||
	    ap_host_number(&cursor, " err=", &err) ||
	    ap_host_number(&cursor, " cycles=", &cycles) ||
	    ap_host_number(&cursor, " cycles_err=", &cycles_err) ||
	    ap_host_number(&cursor, " sent=", &sent) || sent > 32 || sent > ram ||
	    strncmp(cursor, " pages=", 7) || strlen(cursor + 7) != sent * 5 ||
	    err > 4095 || cycles_err > 4095 || ram > nonzero || nonzero > samples ||
	    exact > samples || (sent && (err || cycles_err || lost || overflow || exact != samples)))
		return -EPROTO;
	cursor += 7;
	for (unsigned i = 0; i < sent; i++, cursor += 5) {
		uint32_t pfn = 0;

		for (unsigned k = 0; k < 5; k++) {
			const char *hex = "0123456789abcdef";
			const char *digit = strchr(hex, cursor[k]);

			if (!digit)
				return -EPROTO;
			pfn = (pfn << 4) | (uint32_t)(digit - hex);
		}
		if (pfn < 256 || pfn >= 524288)
			return -EPROTO;
		for (unsigned j = 0; j < i; j++)
			if (pages->pfn[j] == pfn)
				return -EPROTO;
		pages->pfn[i] = pfn;
	}
	pages->n = sent;
	fprintf(stderr, "ACCESS_HOST window=%u samples=%" PRIu64 " exact=%" PRIu64
		" nonzero=%" PRIu64 " ram=%" PRIu64 " lost=%" PRIu64
		" overflow=%" PRIu64 " err=%" PRIu64 " cycles=%" PRIu64
		" cycles_err=%" PRIu64 " sent=%" PRIu64 "\n",
		window, samples, exact, nonzero, ram, lost, overflow, err, cycles, cycles_err, sent);
	return 0;
}
#endif
