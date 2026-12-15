// SPDX-License-Identifier: GPL-2.0
/* Host-side initializer for two or three disjoint 32 MiB ranges using batch-test.h tags. */
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
	if (argc > 2 || (argc == 2 && strcmp(argv[1], "third")))
		return 2;
	unsigned regions = argc == 2 ? 3 : 2;
	unsigned char page[4096];
	FILE *disk = fopen("data.raw", "wbx");

	if (!disk)
		return 1;
	for (unsigned p = 0; p < regions * 8192; p++) {
		for (unsigned i = 0; i < sizeof(page); i++)
			page[i] = 1 + (p * 13 + (p * sizeof(page) + i) / 251) % 251;
		if (fwrite(page, 1, sizeof(page), disk) != sizeof(page))
			return 1;
	}
	return fclose(disk) != 0;
}
