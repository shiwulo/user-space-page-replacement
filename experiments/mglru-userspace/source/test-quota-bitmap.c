// SPDX-License-Identifier: GPL-2.0
/* Run in a disposable directory. Only the index ioctl is simulated. */
#define ioctl mock_indices
#define main quota_program_main
#include "upager-quota.c"
#undef main
#undef ioctl
#include <stdarg.h>
#include <stdlib.h>
#include <assert.h>

static unsigned shift;
static int short_result;

int mock_indices(int fd, unsigned long cmd, ...)
{
	va_list args;
	struct up_pre_indices *ix;

	assert(fd == 37);
	va_start(args, cmd);
	ix = va_arg(args, struct up_pre_indices *);
	va_end(args);
	if (cmd == UP_PRE_FILE_YOUNG) {
		assert(ix->fd == 23 && ix->window >= 4 && ix->window < 12);
		ix->count = short_result ? 63 : 64;
		for (unsigned i = 0; i < 64; i++)
			ix->index[i] = (i % 16 == 1 ? UP_PRE_YOUNG_FLAG : 0) |
				       (shift + (ix->window - 4) * 512 + ix->start + i);
		return 0;
	}
	if (cmd == UP_PRE_REGION_YOUNG) {
		assert(ix->fd == 23 && (ix->window < 4 || (ix->window >= 12 && ix->window < 16)));
		ix->count = short_result ? 63 : 64;
		for (unsigned i = 0; i < 64; i++)
			ix->index[i] = (i == 63 ? UP_PRE_YOUNG_FLAG : 0) |
				       (shift + (ix->window < 4 ? ix->window : ix->window - 6) * 512 + ix->start + i);
		return 0;
	}
	assert(ix->fd == 22 && ix->window >= 4 && ix->window < (mapped_age ? 12U : 8U));
	assert(cmd == (ix->window < 8 ? UP_PRE_INDICES : UP_PRE_ACTIVE_INDICES));
	assert(ix->seq == ix->window + 1 && !(ix->start % 64) && ix->start < 512);
	ix->count = short_result ? 63 : 64;
	for (unsigned i = 0; i < 64; i++)
		ix->index[i] = shift + (ix->window - 4) * 512 + ix->start + i;
	return 0;
}

static void test_file_epoch(void)
{
	struct up_region_file_epoch map = { .first = 8192 };

	map.accessed[0] = 1;
	map.accessed[1023] = 128;
	assert(keep_file_map(&map, 1) == EPROTO);
	map.base.young[1] = 2;
	assert(!keep_file_map(&map, 1));
	assert(file_history[0][1024] == 1 && file_history[0][2047] == 128);
	map.first = 8193;
	assert(keep_file_map(&map, 2) == ERANGE);
	map.first = 1;
	assert(keep_file_map(&map, 2) == ERANGE);
	map.first = 0;
	assert(!keep_file_map(&map, 4));
	assert(file_history[0][0] == 1 && file_history[0][1023] == 128 &&
	       !file_history[0][1024] && !file_history[0][2047]);
}

static void test_heat(void)
{
	int p[2];

	memset(previous_anon, 0, sizeof(previous_anon));
	memset(older_anon, 0, sizeof(older_anon));
	memset(previous_file, 0, sizeof(previous_file));
	memset(older_file, 0, sizeof(older_file));
	memset(young_masks, 0, sizeof(young_masks));
	memset(exclusions, 0, sizeof(exclusions));
	save_heat = 3;
	region_ids[0][0] = 8191;
	for (unsigned i = 0; i < 4; i++) {
		exclusions[2047] = 1U << i;
		young_masks[0][0] = i == 1;
		remember_window();
	}
	assert(last_three.file[2047] == 14 && last_three.anon[1023] == 128);
	save_heat = -1;
	for (unsigned i = 0; i < 7; i++) {
		assert(!pipe2(p, O_CLOEXEC | O_NONBLOCK));
		assert(valid_pipe_end(p[1], O_WRONLY) && !valid_pipe_end(p[0], O_WRONLY));
		if (i == 0)
			assert(write(p[1], "x", 1) == 1);
		else if (i == 1) {
			last_three.version = 2;
			assert(write(p[1], &last_three, sizeof(last_three)) == sizeof(last_three));
		} else {
			assert(!transfer_heat(p[1], 0, 1, 997));
			if (i == 2)
				assert(write(p[1], "x", 1) == 1);
		}
		if (i != 3)
			assert(!close(p[1]));
		use_older = 0;
		assert(transfer_heat(p[0], 1, i == 4 ? 0 : 1, i == 5 ? 998 : 997) ==
		       (i == 6 ? 0 : EINVAL));
		assert(use_older == (i == 6));
		assert(!close(p[0]));
		if (i == 3)
			assert(!close(p[1]));
	}
	assert(older_file[2047] == 14 && older_anon[1023] == 128);
}

int main(void)
{
	struct up_batch_offer q[16] = {};
	union wire_reply buf = {};
	struct reply r = reply_for(&buf, TAIL_HALF);
	unsigned char bits[2049] = {};
	char name[] = "image.XXXXXX";
	int fd = mkstemp(name);

	assert(fd >= 0);
	avoid_bitmap = name;
	for (unsigned w = 4; w < 12; w++) {
		q[w].seq = w+1;
		q[w].limit = 384;
	}
	assert(read_exclusions(name) == EINVAL);
	assert(read_exclusions(".") == EINVAL);
	memset(bits, 255, 16);
	assert(write(fd, bits, sizeof(bits)) == sizeof(bits));
	assert(read_exclusions(name) == EINVAL);
	assert(!ftruncate(fd, 2048) && !read_exclusions(name));
	assert(!select_stride(37, 22, q, r));
	for (unsigned i = 0; i < 8; i++)
		assert(r.masks[4].mask[i] == (i < 2 ? 0 : UINT64_MAX));
	assert(count_marked() == 128 && heat_percent(count_marked()) == 25);
	memset(exclusions, 0, sizeof(exclusions));
	memset(exclusions, 255, 11);
	exclusions[11] = 127;
	exclusions[300] = 255; /* outside the ticket */
	assert(count_marked() == 95 && heat_percent(count_marked()) == 12);
	exclusions[255] = 128; /* the very last candidate */
	assert(count_marked() == 96 && heat_percent(count_marked()) == 25);
	assert(!read_exclusions(name));
	exclusions[16] = 1;
	assert(select_stride(37, 22, q, r) == ENOSPC);
	memset(exclusions, 0, sizeof(exclusions));
	mapped_age = 1;
	exclusions[2048/8+8] = 1;
	assert(!select_stride(37, 22, q, r));
	assert(!r.masks[8].mask[0] && !(r.masks[8].mask[1] & 1));
	assert(r.masks[8].mask[7] == 1 && !count_marked());
	mapped_age = 0;
	shift = 16384-2048;
	assert(!select_stride(37, 22, q, r));
	shift++;
	assert(select_stride(37, 22, q, r) == ERANGE);
	short_result = 1;
	assert(select_stride(37, 22, q, r) == EPROTO);
	anon_bank = 1;
	assert(read_exclusions(name) == EINVAL);
	assert(!ftruncate(fd, 4096) && !read_exclusions(name));
	memset(exclusions, 0, sizeof(exclusions));
	for (unsigned k = 0; k < 8; k++)
		for (unsigned i = 0; i < 512; i++)
			region_ids[k][i] = 512*k + i + (k >= 4 ? 1024 : 0);
	exclusions[2048] = 1; /* sibling only */
	exclusions[3072] = 2;
	previous_anon[0] = 4;
	assert(!select_anon(r));
	assert((r.masks[0].mask[0] & 7) == 1);
	assert(!r.masks[12].mask[0] && r.masks[12].mask[1] == UINT64_MAX);
	memset(previous_anon, 255, 16);
	assert(!select_anon(r));
	exclusions[3072 + 16] = 1;
	assert(select_anon(r) == ENOSPC);
	observe_bank = 1;
	assert(!select_anon(r) && r.masks[0].mask[0] == UINT64_MAX);
	sample_young = 1;
	anon_bank = -1;
	region_fd = 23;
	observe_bank = 0;
	shift = 0;
	assert(region_offsets(37, q) == EPROTO);
	short_result = 0;
	assert(!region_offsets(37, q) && !select_anon(r));
	assert(young_masks[7][7] == (UINT64_C(1) << 63) && region_ids[7][511] == 5119);
	assert(r.masks[0].mask[0] == UINT64_MAX / 2 && r.masks[0].mask[6] == 63);
	assert(!r.masks[12].mask[0] && r.masks[12].mask[1] == UINT64_MAX / 2);
	shift = 3073;
	assert(region_offsets(37, q) == ERANGE);
	memset(young_masks, 255, sizeof(young_masks));
	assert(select_anon(r) == ENOSPC);
	sample_file = mapped_age = delta_file = 1;
	avoid_bitmap = NULL;
	shift = 8192;
	assert(!select_stride(37, -1, q, r) && count_marked() == 128);
	assert(!(r.masks[4].mask[0] & 2) && !(r.masks[8].mask[1] & 2));
	memcpy(previous_file, exclusions, sizeof(previous_file));
	assert(!select_stride(37, -1, q, r) && !count_marked());
	previous_file[1024] = 0;
	assert(count_marked() == 1);
	shift = 16384 - 4096 + 1;
	assert(select_stride(37, -1, q, r) == ERANGE);
	short_result = 1;
	assert(select_stride(37, -1, q, r) == EPROTO);
	/* Direct pooled mode may leave a window empty, never a class short. */
	short_result = 0;
	delta_file = 0;
	range_epoch = 2;
	shift = 0;
	assert(!region_offsets(37, q));
	memset(previous_anon, 0, sizeof(previous_anon));
	memset(young_masks, 0, sizeof(young_masks));
	memset(young_masks[0], 255, sizeof(young_masks[0]));
	assert(select_anon(r) == ENOSPC);
	pooled = 1;
	for (unsigned i = 0; i < 16; i++)
		q[i].limit = 512;
	assert(!select_anon(r));
	for (unsigned j = 0; j < 8; j++) {
		assert(!r.masks[0].mask[j]);
		for (unsigned k = 1; k <= 3; k++)
			assert(r.masks[k].mask[j] == UINT64_MAX);
	}
	previous_anon[512/8] = 1;
	assert(select_anon(r) == ENOSPC);
	previous_anon[512/8] = 0;
	memset(young_masks[4], 255, sizeof(young_masks[4]));
	assert(!select_anon(r));
	young_masks[5][0] = 1;
	assert(select_anon(r) == ENOSPC);

	/* The mock marks offset 1 in every 16. Excluding [0,410) removes
	 * 384 more pages in addition to those 128 current observations.
	 */
	memset(previous_file, 0, sizeof(previous_file));
	memset(previous_file, 255, 51);
	previous_file[51] = 3;
	assert(select_stride(37, -1, q, r) == ENOSPC);
	pool_files = 1;
	assert(!select_stride(37, -1, q, r));
	unsigned picked = 0;
	for (unsigned k = 4; k < 8; k++)
		for (unsigned j = 0; j < 8; j++)
			picked += __builtin_popcountll(r.masks[k].mask[j]);
	assert(picked == 1536);
	previous_file[51] |= 4;
	assert(select_stride(37, -1, q, r) == ENOSPC);
	/* Only the oldest cohort may fill a shortfall. Deliberately
	 * overlap it with both newer cohorts and the active guard.
	 */
	use_older = 1;
	memset(older_file, 255, sizeof(older_file));
	assert(select_stride(37, -1, q, r) == ENOSPC);
	previous_file[51] = 3;
	assert(!select_stride(37, -1, q, r));
	for (unsigned k = 4; k < 12; k++) {
		for (unsigned j = 0; j < 512; j++) {
			unsigned page = (k-4)*512+j;
			int chosen = (r.masks[k].mask[j/64] >> (j%64)) & 1;

			if (k < 8)
				assert(chosen == (page >= 410 && page % 16 != 1));
			else
				assert(chosen == (page >= 2458 && page % 16 != 1));
		}
	}
	memset(older_anon, 255, sizeof(older_anon));
	assert(select_anon(r) == ENOSPC);
	young_masks[5][0] = 0;
	assert(!select_anon(r));
	for (unsigned k = 0; k < 8; k++)
		for (unsigned w = 0; w < 8; w++)
			assert(r.masks[k < 4 ? k : k+8].mask[w] ==
			       (k % 4 ? UINT64_MAX : 0));
	/* Exactly two spare pages are needed. Use the last two, even
	 * when the candidates cross a word or a window boundary.
	 */
	memset(young_masks, 0, sizeof(young_masks));
	memset(older_anon, 0, sizeof(older_anon));
	memset(older_anon, 255, 64);
	older_anon[512/8] = 1;
	older_anon[2047/8] = 128;
	assert(!select_anon(r));
	for (unsigned w = 0; w < 8; w++)
		assert(!r.masks[0].mask[w]);
	assert((r.masks[1].mask[0] & 1) && (r.masks[3].mask[7] >> 63));
	previous_anon[512/8] = 1;
	young_masks[3][7] = UINT64_C(1) << 63;
	assert(!select_anon(r));
	assert(!(r.masks[1].mask[0] & 1) && !(r.masks[3].mask[7] >> 63));
	assert(r.masks[0].mask[7] == (UINT64_C(3) << 62));
	assert(!close(fd) && !unlink(name));
	assert(read_exclusions(name) == ENOENT);
	test_heat();
	test_file_epoch();
	return 0;
}
