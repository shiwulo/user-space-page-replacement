// SPDX-License-Identifier: GPL-2.0
/* Host-side capabilities only. No VM, vCPU, perf event or MSR write. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

enum {
	MSR_PERF_CAPABILITIES = 0x345, MSR_PEBS_ENABLE = 0x3f1,
	MSR_PEBS_DATA_CFG = 0x3f2, MSR_LD_LAT_THRESHOLD = 0x3f6,
	MSR_DS_AREA = 0x600, MAX_MSRS = 4096
};

static bool listed(const struct kvm_msr_list *l, unsigned index)
{
	for (unsigned i = 0; i < l->nmsrs; i++)
		if (l->indices[i] == index)
			return true;
	return false;
}

int main(void)
{
	int kvm = open("/dev/kvm", O_RDONLY | O_CLOEXEC);
	struct kvm_msrs *ms;
	struct kvm_msr_list *list;
	int result = 1;

	if (kvm < 0) {
		perror("open /dev/kvm");
		return 1;
	}
	ms = calloc(1, sizeof(*ms) + sizeof(ms->entries[0]));
	list = calloc(1, sizeof(*list) + MAX_MSRS * sizeof(list->indices[0]));
	if (!ms || !list) {
		perror("calloc");
		goto out;
	}
	list->nmsrs = MAX_MSRS;
	if (ioctl(kvm, KVM_GET_MSR_INDEX_LIST, list) < 0) {
		perror("KVM_GET_MSR_INDEX_LIST");
		goto out;
	}
	if (list->nmsrs > MAX_MSRS)
		goto out;

	ms->nmsrs = 1;
	ms->entries[0].index = MSR_PERF_CAPABILITIES;
	int n = ioctl(kvm, KVM_GET_MSRS, ms);

	if (n != 1) {
		if (n < 0)
			perror("KVM_GET_MSRS");
		else
			fprintf(stderr, "KVM did not return IA32_PERF_CAPABILITIES\n");
		goto out;
	}
	unsigned long long caps = ms->entries[0].data;

	printf("KVM_PEBS_CAP perf_cap=0x%llx format=%u baseline=%u "
	       "ds_area_listed=%u enable_listed=%u data_cfg_listed=%u ldlat_listed=%u\n",
	       caps, (unsigned)(caps >> 8) & 15, (unsigned)(caps >> 14) & 1,
	       listed(list, MSR_DS_AREA), listed(list, MSR_PEBS_ENABLE),
	       listed(list, MSR_PEBS_DATA_CFG), listed(list, MSR_LD_LAT_THRESHOLD));
	result = 0;
out:
	free(list);
	free(ms);
	close(kvm);
	return result;
}
