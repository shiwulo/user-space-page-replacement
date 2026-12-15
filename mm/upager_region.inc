// SPDX-License-Identifier: GPL-2.0
/* An opt-in range is bound once by its owner. Only offsets and optional
 * accessed bits of nominated pages in this live range can leave the ticket. A reference
 * to the mm descriptor does not keep the exiting task's mappings alive.
 */
struct ub_region {
	struct mutex lock;
	struct mm_struct *mm;
	unsigned long start, end;
};

static bool ub_private_range(struct vm_area_struct *vma, unsigned long end)
{
	return vma && vma->vm_end >= end && vma_is_anonymous(vma) &&
	       (vma->vm_flags & VM_READ) && !(vma->vm_flags & (VM_SHARED | VM_SPECIAL));
}

static long ub_region_set(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ub_region *r = file->private_data;
	struct mm_struct *mm = current->mm;
	struct up_anon_region in;
	unsigned long end;
	bool valid;

	if (cmd != UP_PRE_REGION_SET)
		return -ENOTTY;
	if (!mm || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(&in, (void __user *)arg, sizeof(in)))
		return -EFAULT;
	if (!in.pages || in.pages > 8192 || in.reserved || in.start > ULONG_MAX ||
	    !PAGE_ALIGNED(in.start) ||
	    check_add_overflow((unsigned long)in.start, (unsigned long)in.pages << PAGE_SHIFT, &end))
		return -EINVAL;
	mmap_read_lock(mm);
	valid = ub_private_range(vma_lookup(mm, in.start), end);
	mmap_read_unlock(mm);
	if (!valid)
		return -EINVAL;
	mutex_lock(&r->lock);
	if (r->mm) {
		mutex_unlock(&r->lock);
		return -EBUSY;
	}
	r->start = in.start;
	r->end = end;
	mmgrab(mm);
	smp_store_release(&r->mm, mm);
	mutex_unlock(&r->lock);
	return 0;
}

static int ub_region_close(struct inode *inode, struct file *file)
{
	struct ub_region *r = file->private_data;

	if (r->mm)
		mmdrop(r->mm);
	kfree(r);
	return 0;
}

static const struct file_operations ub_region_ops = {
	.unlocked_ioctl = ub_region_set,
	.release = ub_region_close,
};

static int ub_region_create(void)
{
	struct ub_region *r = kzalloc(sizeof(*r), GFP_KERNEL);
	int fd;

	if (!r)
		return -ENOMEM;
	mutex_init(&r->lock);
	fd = anon_inode_getfd("[upager-region]", &ub_region_ops, r, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		kfree(r);
	return fd;
}

static int ub_region_offsets(struct file *file, struct folio **refs, unsigned int n, u64 *ids, bool sample)
{
	struct ub_region *r = file->private_data;
	struct mm_struct *mm = smp_load_acquire(&r->mm);
	struct vm_area_struct *vma;
	unsigned int i;
	int rc = -EAGAIN;

	if (!mm || !mmget_not_zero(mm))
		return -ESTALE;
	if (!mmap_read_trylock(mm))
		goto put;
	vma = vma_lookup(mm, r->start);
	rc = -EXDEV;
	if (!ub_private_range(vma, r->end))
		goto unlock;
	for (i = 0; i < n; i++) {
		struct folio *f = refs[i];
		unsigned long addr;
		bool present = false, young = false;

		if (!folio_trylock(f)) {
			rc = -EAGAIN;
			goto unlock;
		}
		if (!folio_test_anon(f) || folio_test_large(f) || folio_test_ksm(f) ||
		    !folio_mapped(f)) {
			folio_unlock(f);
			goto unlock;
		}
		/* Check this mm's PTE, without following another mm's
		 * anon_vma. The interval may have been remapped since SET.
		 */
		addr = vma_address(vma, page_pgoff(f, &f->page), 1);
		if (addr >= r->start && addr < r->end) {
			DEFINE_FOLIO_VMA_WALK(pvmw, f, vma, addr, PVMW_SYNC);

			if (page_vma_mapped_walk(&pvmw)) {
				if (pvmw.address == addr && pvmw.pte) {
					pte_t pte = ptep_get(pvmw.pte);

					present = pte_present(pte);
					young = sample && present && pte_young(pte);
				}
				page_vma_mapped_walk_done(&pvmw);
			}
		}
		folio_unlock(f);
		if (!present)
			goto unlock;
		ids[i] = ((addr - r->start) >> PAGE_SHIFT) | (young ? UP_PRE_YOUNG_FLAG : 0);
	}
	rc = 0;
unlock:
	mmap_read_unlock(mm);
put:
	mmput(mm);
	return rc;
}
