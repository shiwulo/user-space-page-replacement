/* SPDX-License-Identifier: GPL-2.0 */
#ifndef UPAGER_FILE_H
#define UPAGER_FILE_H

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/upager_batch.h>

/* The caller owns this mapping and must keep it live. Pass the returned
 * close-on-exec descriptor to upager-ringd, clearing CLOEXEC on its copy
 * only. The ring holds the registration until the last reference closes.
 */
static inline int upager_file_ring(const void *start, uint32_t pages, uint32_t nid)
{
	struct up_mglru_file reg = {
		.start = (uintptr_t)start, .pages = pages, .nid = nid,
	};
	int ctl, region, ring = -1, saved;

	ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	if (ctl < 0)
		return -1;
	region = ioctl(ctl, UP_PRE_REGION_CREATE, 0);
	if (region >= 0 && !ioctl(region, UP_PRE_MGLRU_ENABLE_FILE, &reg))
		ring = ioctl(region, UP_PRE_MGLRU_RING, 0);
	saved = errno;
	if (region >= 0)
		close(region);
	close(ctl);
	if (ring < 0)
		errno = saved;
	return ring;
}
#endif
