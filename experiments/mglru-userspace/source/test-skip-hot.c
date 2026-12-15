// SPDX-License-Identifier: GPL-2.0
/* Synthetic mapping only. No cgroup operations or device access. */
#define _GNU_SOURCE
#include <sys/ioctl.h>
#include <assert.h>
#include <stdlib.h>
#include <stdarg.h>
static int sample_ioctl(int fd, unsigned long cmd, ...);
#define ioctl sample_ioctl
#define main policyd_main
#include "upager-policyd.c"
#undef main
#undef ioctl

static unsigned size, fault;

static int sample_ioctl(int fd, unsigned long cmd, ...)
{
	va_list ap;

	va_start(ap, cmd);
	struct up_pre_indices *ids = va_arg(ap, struct up_pre_indices *);
	va_end(ap);
	assert(fd == 9 && cmd == UP_PRE_INDICES && ids->fd == 7 && ids->seq == 123);
	assert(ids->start < size && ids->start % 64 == 0);
	if (fault == 1) {
		errno = EXDEV;
		return -1;
	}
	ids->count = size - ids->start;
	if (ids->count > 64)
		ids->count = 64;
	for (unsigned i = 0; i < ids->count; i++)
		ids->index[i] = 8191 - ids->start - i;
	if (fault == 2)
		ids->count++;
	if (fault == 3)
		ids->index[0] = 8192;
	return 0;
}

static void check_images(void)
{
	char path[] = "/tmp/upager-bitmap-XXXXXX";
	unsigned char image[sizeof(hot) + 1];

	memset(image, 0x5a, sizeof(image));
	memset(hot, 0xa5, sizeof(hot));
	int fd = mkstemp(path);

	assert(fd >= 0);
	assert(write(fd, image, sizeof(image)) == sizeof(image));
	assert(load_bitmap(path) == EINVAL && hot[0] == 0xa5);
	assert(!ftruncate(fd, sizeof(hot) - 1));
	assert(load_bitmap(path) == EINVAL && hot[0] == 0xa5);
	assert(pwrite(fd, image, sizeof(hot), 0) == sizeof(hot));
	assert(!close(fd) && !load_bitmap(path));
	assert(!memcmp(hot, image, sizeof(hot)));
	assert(!unlink(path));
	assert(load_bitmap(path) == ENOENT && !memcmp(hot, image, sizeof(hot)));
	assert(load_bitmap("/tmp") == EINVAL);
}

int main(void)
{
	struct up_batch_offer q = { .seq = 123 };

	check_images();
	mapping = 7;
	for (size = 1; size <= 512; size++) {
		q.count = size;
		q.limit = size < 256 ? size : 256;
		for (unsigned pattern = 0; pattern < 256; pattern++) {
			uint64_t mask[UP_BATCH_WORDS] = {};
			unsigned n = 0, seen = 0;

			memset(hot, pattern, sizeof(hot));
			assert(!skip_hot(9, 3, &q, mask, 768, &n));
			for (unsigned i = 0; i < 512; i++) {
				int want = i < size && seen < q.limit && !(pattern & (128 >> (i % 8)));

				assert(((mask[i / 64] >> (i % 64)) & 1) == (unsigned)want);
				if (want)
					assert(chosen[768 + seen++] == 8191 - i);
			}
			assert(n == seen);
		}
	}
	size = 512;
	const int expected[] = {0, EXDEV, EPROTO, ERANGE};
	for (fault = 1; fault <= 3; fault++) {
		uint64_t mask[UP_BATCH_WORDS] = {};
		unsigned n = 0;

		assert(skip_hot(9, 3, &q, mask, 768, &n) == expected[fault] && !n);
	}
	return 0;
}
