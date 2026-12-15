// SPDX-License-Identifier: GPL-2.0
/* An opt-in range is bound once by its owner. Only offsets and optional
 * accessed bits of nominated pages in this live range can leave the ticket. A reference
 * to the mm descriptor does not keep the exiting task's mappings alive.
 */
struct ub_region {
	struct mutex lock;
	struct mm_struct *mm;
	unsigned long start, end, file_start, file_end;
	struct file *mapping_file;
};

static bool ub_private_range(struct vm_area_struct *vma, unsigned long end)
{
	return vma && vma->vm_end >= end && vma_is_anonymous(vma) &&
	       (vma->vm_flags & VM_READ) && !(vma->vm_flags & (VM_SHARED | VM_SPECIAL));
}

static bool ub_read_mapping(struct vm_area_struct *vma, unsigned long end)
{
	return vma && vma->vm_end >= end && vma->vm_file &&
	       (vma->vm_flags & VM_READ) && (vma->vm_flags & VM_MAYSHARE) &&
	       !(vma->vm_flags & (VM_WRITE | VM_SPECIAL)) &&
	       S_ISBLK(file_inode(vma->vm_file)->i_mode);
}

static long ub_region_set(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ub_region *r = file->private_data;
	struct mm_struct *mm = current->mm;
	struct up_anon_region in;
	unsigned long end;
	bool valid;

	if (cmd != UP_PRE_REGION_SET && cmd != UP_PRE_REGION_FILE_SET)
		return -ENOTTY;
	if (!mm || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(&in, (void __user *)arg, sizeof(in)))
		return -EFAULT;
	if (!in.pages || in.pages > 8192 || in.reserved || in.start > ULONG_MAX ||
	    !PAGE_ALIGNED(in.start) ||
	    check_add_overflow((unsigned long)in.start, (unsigned long)in.pages << PAGE_SHIFT, &end))
		return -EINVAL;
	if (cmd == UP_PRE_REGION_FILE_SET) {
		struct vm_area_struct *vma;
		int rc = 0;

		mutex_lock(&r->lock);
		mmap_read_lock(mm);
		vma = vma_lookup(mm, in.start);
		if (r->mm != mm)
			rc = -EXDEV;
		else if (r->mapping_file)
			rc = -EBUSY;
		else if (!ub_read_mapping(vma, end))
			rc = -EINVAL;
		else {
			r->file_start = in.start;
			r->file_end = end;
			smp_store_release(&r->mapping_file, get_file(vma->vm_file));
		}
		mmap_read_unlock(mm);
		mutex_unlock(&r->lock);
		return rc;
	}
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

	if (r->mapping_file)
		fput(r->mapping_file);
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

static int ub_region_offsets(struct file *file, struct folio **refs, unsigned int n, u64 *ids, bool sample, bool disk)
{
	struct ub_region *r = file->private_data;
	struct mm_struct *mm = smp_load_acquire(&r->mm);
	struct file *mapped = disk ? smp_load_acquire(&r->mapping_file) : NULL;
	unsigned long start, end;
	struct vm_area_struct *vma;
	unsigned int i;
	int rc = -EAGAIN;

	if (!mm || (disk && !mapped) || !mmget_not_zero(mm))
		return -ESTALE;
	if (!mmap_read_trylock(mm))
		goto put;
	start = disk ? r->file_start : r->start;
	end = disk ? r->file_end : r->end;
	vma = vma_lookup(mm, start);
	rc = -EXDEV;
	if (disk ? (!ub_read_mapping(vma, end) || vma->vm_file != mapped) :
		   !ub_private_range(vma, end))
		goto unlock;
	for (i = 0; i < n; i++) {
		struct folio *f = refs[i];
		unsigned long addr;
		bool present = false, young = false;

		if (!folio_trylock(f)) {
			rc = -EAGAIN;
			goto unlock;
		}
		if ((disk ? folio_mapping(f) != mapped->f_mapping : !folio_test_anon(f)) ||
		    folio_test_large(f) || folio_test_ksm(f) ||
		    !folio_mapped(f)) {
			folio_unlock(f);
			goto unlock;
		}
		/* Check this mm's PTE, without following another mm's
		 * anon_vma. The interval may have been remapped since SET.
		 */
		addr = vma_address(vma, page_pgoff(f, &f->page), 1);
		if (addr >= start && addr < end) {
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
		if (present)
			ids[i] = (disk ? f->index : (addr - start) >> PAGE_SHIFT) |
				 (young ? UP_PRE_YOUNG_FLAG : 0);
		folio_unlock(f);
		if (!present)
			goto unlock;
	}
	rc = 0;
unlock:
	mmap_read_unlock(mm);
put:
	mmput(mm);
	return rc;
}
