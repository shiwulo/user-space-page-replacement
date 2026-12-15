// SPDX-License-Identifier: GPL-2.0
/* An opt-in range is bound once by its owner. Only offsets and optional
 * accessed bits of nominated pages can leave the ticket. The owner can
 * separately opt in to the registered file range bitmap. A reference
 * to the mm descriptor does not keep the exiting task's mappings alive.
 */
struct ub_region {
#ifdef CONFIG_UPAGER_MGLRU
	struct ub_mglru_scope *mglru;
#endif
	struct mutex lock;
	struct mm_struct *mm;
	unsigned long start, end, file_start, file_end;
	struct file *mapping_file;
	pgoff_t file_index;
	bool allow_epoch, allow_file_map;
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

struct ub_epoch_walk {
	struct up_region_epoch result;
	struct up_region_file_epoch *file_map;
	unsigned long start;
	unsigned int kind;
};

static int ub_epoch_pmd(pmd_t *pmd, unsigned long addr, unsigned long end,
			struct mm_walk *walk)
{
	pmd_t value = pmdp_get_lockless(pmd);

	return pmd_present(value) && !pmd_leaf(value) ? 0 : -EOPNOTSUPP;
}

static int ub_epoch_pte(pte_t *pte, unsigned long addr, unsigned long end,
			struct mm_walk *walk)
{
	struct ub_epoch_walk *state = walk->private;
	pte_t value = ptep_get(pte);

	if (pte_present(value) && vm_normal_page(walk->vma, addr, value)) {
		state->result.present[state->kind]++;
		if (ptep_test_and_clear_young(walk->vma, addr, pte)) {
			state->result.young[state->kind]++;
			if (state->file_map && state->kind) {
				unsigned long i = (addr - state->start) >> PAGE_SHIFT;

				state->file_map->accessed[i / 8] |= BIT(i % 8);
			}
		}
	}
	return 0;
}

#ifdef CONFIG_UPAGER_MGLRU
#include "upager_mglru.inc"
#endif

static const struct mm_walk_ops ub_epoch_ops = {
	.pmd_entry = ub_epoch_pmd,
	.pte_entry = ub_epoch_pte,
	.walk_lock = PGWALK_RDLOCK,
};

/* Cold control path, never invoked by reclaim. Both VMAs must still
 * match the registration before either invalidation is issued.
 */
static long ub_region_flush(struct ub_region *r, bool reset, unsigned long arg,
			    struct up_region_file_epoch *map)
{
	struct file *mapped = smp_load_acquire(&r->mapping_file);
	struct mm_struct *mm;
	struct ub_epoch_walk state = { .file_map = map };
	struct vm_area_struct *anon, *disk;
	int rc = -EXDEV;

	if (reset && !smp_load_acquire(&r->allow_epoch))
		return -EACCES;
	if (!mapped)
		return -ESTALE;
	mm = smp_load_acquire(&r->mm);
	if (!mm || !r->end || !mmget_not_zero(mm))
		return -ESTALE;
	mutex_lock(&r->lock);
	mmap_read_lock(mm);
	anon = vma_lookup(mm, r->start);
	disk = vma_lookup(mm, r->file_start);
	if (ub_private_range(anon, r->end) && ub_read_mapping(disk, r->file_end) &&
	    disk->vm_file == mapped && linear_page_index(disk, r->file_start) == r->file_index) {
		rc = 0;
		if (reset) {
			rc = walk_page_range(mm, r->start, r->end, &ub_epoch_ops, &state);
			state.kind = 1;
			state.start = r->file_start;
			if (!rc)
				rc = walk_page_range(mm, r->file_start, r->file_end, &ub_epoch_ops, &state);
		}
		/* A walk can fail after a partial reset. Flush both ranges
		 * before returning, even when the caller must discard the epoch.
		 */
		flush_tlb_range(anon, r->start, r->end);
		flush_tlb_range(disk, r->file_start, r->file_end);
	}
	mmap_read_unlock(mm);
	mutex_unlock(&r->lock);
	mmput(mm);
	if (!rc && map) {
		map->base = state.result;
		map->first = r->file_index;
		return copy_to_user((void __user *)arg, map, sizeof(*map)) ? -EFAULT : 0;
	}
	if (!rc && reset && copy_to_user((void __user *)arg, &state.result, sizeof(state.result)))
		return -EFAULT;
	return rc;
}

static long ub_region_set(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ub_region *r = file->private_data;
	struct mm_struct *mm = current->mm;
	struct up_anon_region in;
	unsigned long end;
	bool valid;

#ifdef CONFIG_UPAGER_MGLRU
	if (cmd == UP_PRE_MGLRU_ENABLE || cmd == UP_PRE_MGLRU_ENABLE_ANON ||
	    cmd == UP_PRE_MGLRU_ENABLE_FILE || cmd == UP_PRE_MGLRU_EPOCH ||
	    cmd == UP_PRE_MGLRU_REVOKE || cmd == UP_PRE_MGLRU_APPLY ||
	    cmd == UP_PRE_MGLRU_RESULT || cmd == UP_PRE_MGLRU_RING)
		return ub_mglru_ioctl(file, cmd, arg);
#endif
	if (cmd == UP_PRE_REGION_ALLOW_EPOCH || cmd == UP_PRE_REGION_ALLOW_FILE_MAP) {
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (!smp_load_acquire(&r->mapping_file) || r->mm != current->mm)
			return -EXDEV;
		if (cmd == UP_PRE_REGION_ALLOW_FILE_MAP) {
			if (!smp_load_acquire(&r->allow_epoch))
				return -EACCES;
			smp_store_release(&r->allow_file_map, true);
		} else {
			mutex_lock(&r->lock);
#ifdef CONFIG_UPAGER_MGLRU
			if (r->mglru) {
				mutex_unlock(&r->lock);
				return -EBUSY;
			}
#endif
			smp_store_release(&r->allow_epoch, true);
			mutex_unlock(&r->lock);
		}
		return 0;
	}
	if (cmd == UP_PRE_REGION_FILE_EPOCH) {
		struct up_region_file_epoch *map;
		long rc;

		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (!smp_load_acquire(&r->allow_file_map))
			return -EACCES;
		map = kzalloc(sizeof(*map), GFP_KERNEL);
		if (!map)
			return -ENOMEM;
		rc = ub_region_flush(r, true, arg, map);
		kfree(map);
		return rc;
	}
	if (cmd == UP_PRE_REGION_FLUSH || cmd == UP_PRE_REGION_EPOCH)
		return capable(CAP_SYS_ADMIN) ?
			ub_region_flush(r, cmd == UP_PRE_REGION_EPOCH, arg, NULL) : -EPERM;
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
#ifdef CONFIG_UPAGER_MGLRU
		/* The notifier and ring see immutable bounds from ENABLE onward. */
		else if (r->mglru)
			rc = -EBUSY;
#endif
		else if (r->mapping_file)
			rc = -EBUSY;
		else if (!ub_read_mapping(vma, end))
			rc = -EINVAL;
		else {
			r->file_start = in.start;
			r->file_end = end;
			r->file_index = linear_page_index(vma, in.start);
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

#ifdef CONFIG_UPAGER_MGLRU
	ub_mglru_close(r);
#endif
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

	if (!mm || !r->end || (disk && !mapped) || !mmget_not_zero(mm))
		return -ESTALE;
	if (!mmap_read_trylock(mm))
		goto put;
	start = disk ? r->file_start : r->start;
	end = disk ? r->file_end : r->end;
	vma = vma_lookup(mm, start);
	rc = -EXDEV;
	if (disk ? (!ub_read_mapping(vma, end) || vma->vm_file != mapped ||
		    linear_page_index(vma, start) != r->file_index) :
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
