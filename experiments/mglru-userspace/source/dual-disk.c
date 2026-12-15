// SPDX-License-Identifier: GPL-2.0
/* Host-side initializer for two disjoint 32 MiB ranges using batch-test.h tags. */
#include <stdio.h>

int main(void)
{
	unsigned char page[4096];
	FILE *disk = fopen("data.raw", "wbx");

	if (!disk)
		return 1;
	for (unsigned p = 0; p < 16384; p++) {
		for (unsigned i = 0; i < sizeof(page); i++)
			page[i] = 1 + (p * 13 + (p * sizeof(page) + i) / 251) % 251;
		if (fwrite(page, 1, sizeof(page), disk) != sizeof(page))
			return 1;
	}
	return fclose(disk) != 0;
}
