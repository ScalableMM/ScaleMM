#include <linux/kernel_stat.h>
#include <linux/mm.h>
#include <linux/mm_inline.h>
#include <linux/sched/mm.h>
#include <linux/sched/coredump.h>
#include <linux/sched/numa_balancing.h>
#include <linux/sched/task.h>
#include <linux/hugetlb.h>
#include <linux/mman.h>
#include <linux/swap.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include <linux/memremap.h>
#include <linux/kmsan.h>
#include <linux/ksm.h>
#include <linux/rmap.h>
#include <linux/export.h>
#include <linux/delayacct.h>
#include <linux/init.h>
#include <linux/pfn_t.h>
#include <linux/writeback.h>
#include <linux/memcontrol.h>
#include <linux/mmu_notifier.h>
#include <linux/swapops.h>
#include <linux/elf.h>
#include <linux/gfp.h>
#include <linux/migrate.h>
#include <linux/string.h>
#include <linux/memory-tiers.h>
#include <linux/debugfs.h>
#include <linux/userfaultfd_k.h>
#include <linux/dax.h>
#include <linux/oom.h>
#include <linux/numa.h>
#include <linux/perf_event.h>
#include <linux/ptrace.h>
#include <linux/vmalloc.h>
#include <linux/sched/sysctl.h>

#include <trace/events/kmem.h>

#include <asm/io.h>
#include <asm/mmu_context.h>
#include <asm/pgalloc.h>
#include <linux/uaccess.h>
#include <asm/tlb.h>
#include <asm/tlbflush.h>

#include "pgalloc-track.h"
#include "internal.h"
#include "swap.h"
#include "pool.h"
#include "comp_pte.h"

#include <linux/calclock.h>

bool vmf_orig_pte_uffd_wp(struct vm_fault *vmf);
bool vmf_pte_changed(struct vm_fault *vmf);

void my_folio_add_lru_vma(struct folio *folio, struct vm_area_struct *vma);

pte_t *__my_pte_offset_map_lock(struct mm_struct *mm, pmd_t *pmd,
			unsigned long addr, spinlock_t **ptlp);
static inline pte_t *my_pte_offset_map_lock(struct mm_struct *mm, pmd_t *pmd,
			unsigned long addr, spinlock_t **ptlp)
{
	pte_t *pte;

	__cond_lock(*ptlp, pte = __my_pte_offset_map_lock(mm, pmd, addr, ptlp));
	return pte;
}


int
try_restore_exclusive_pte(pte_t *src_pte, struct vm_area_struct *vma,
			unsigned long addr);

unsigned long
my_copy_nonpresent_pte(struct mm_struct *dst_mm, struct mm_struct *src_mm,
		pte_t *dst_pte, pte_t *src_pte, struct vm_area_struct *dst_vma,
		struct vm_area_struct *src_vma, unsigned long addr, int *rss)
{
	unsigned long vm_flags = dst_vma->vm_flags;
	pte_t orig_pte = ptep_get(src_pte);
	pte_t pte = orig_pte;
	struct page *page;
	swp_entry_t entry = pte_to_swp_entry(orig_pte);

	/* Both source and destination PTLs are held by copy_pte_range().
	 * Compressed payloads are immutable. Each PTE owns one slot ref;
	 * a later fault restores a private page for that particular mapping.
	 * Only resident pages contribute to MM_ANONPAGES in this prototype.
	 */
	if (is_comp_pte(orig_pte)) {
		comp_entry_t compressed;

		if (unlikely(!pte_to_comp_entry(orig_pte, &compressed) ||
			     !comp_entry_get(compressed))) {
			printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
			return -EIO;
		}
		if (pte_swp_exclusive(orig_pte)) {
			pte = pte_swp_clear_exclusive(orig_pte);
			set_pte_at(src_mm, addr, src_pte, pte);
		}
		if (!userfaultfd_wp(dst_vma))
			pte = pte_swp_clear_uffd_wp(pte);
		set_pte_at(dst_mm, addr, dst_pte, pte);
		return 0;
	}

	if (likely(!non_swap_entry(entry))) {
		if (swap_duplicate(entry) < 0)
			return -EIO;

		/* make sure dst_mm is on swapoff's mmlist. */
		if (unlikely(list_empty(&dst_mm->mmlist))) {
			spin_lock(&mmlist_lock);
			if (list_empty(&dst_mm->mmlist))
				list_add(&dst_mm->mmlist,
						&src_mm->mmlist);
			spin_unlock(&mmlist_lock);
		}
		/* Mark the swap entry as shared. */
		if (pte_swp_exclusive(orig_pte)) {
			pte = pte_swp_clear_exclusive(orig_pte);
			set_pte_at(src_mm, addr, src_pte, pte);
		}
		rss[MM_SWAPENTS]++;
	} else if (is_migration_entry(entry)) {
		page = pfn_swap_entry_to_page(entry);

		rss[mm_counter(page)]++;

		if (!is_readable_migration_entry(entry) &&
				is_cow_mapping(vm_flags)) {
			/*
			 * COW mappings require pages in both parent and child
			 * to be set to read. A previously exclusive entry is
			 * now shared.
			 */
			entry = make_readable_migration_entry(
							swp_offset(entry));
			pte = swp_entry_to_pte(entry);
			if (pte_swp_soft_dirty(orig_pte))
				pte = pte_swp_mksoft_dirty(pte);
			if (pte_swp_uffd_wp(orig_pte))
				pte = pte_swp_mkuffd_wp(pte);
			set_pte_at(src_mm, addr, src_pte, pte);
		}
	} else if (is_device_private_entry(entry)) {
		page = pfn_swap_entry_to_page(entry);

		/*
		 * Update rss count even for unaddressable pages, as
		 * they should treated just like normal pages in this
		 * respect.
		 *
		 * We will likely want to have some new rss counters
		 * for unaddressable pages, at some point. But for now
		 * keep things as they are.
		 */
		get_page(page);
		rss[mm_counter(page)]++;
		/* Cannot fail as these pages cannot get pinned. */
		BUG_ON(page_try_dup_anon_rmap(page, false, src_vma));

		/*
		 * We do not preserve soft-dirty information, because so
		 * far, checkpoint/restore is the only feature that
		 * requires that. And checkpoint/restore does not work
		 * when a device driver is involved (you cannot easily
		 * save and restore device driver state).
		 */
		if (is_writable_device_private_entry(entry) &&
		    is_cow_mapping(vm_flags)) {
			entry = make_readable_device_private_entry(
							swp_offset(entry));
			pte = swp_entry_to_pte(entry);
			if (pte_swp_uffd_wp(orig_pte))
				pte = pte_swp_mkuffd_wp(pte);
			set_pte_at(src_mm, addr, src_pte, pte);
		}
	} else if (is_device_exclusive_entry(entry)) {
		/*
		 * Make device exclusive entries present by restoring the
		 * original entry then copying as for a present pte. Device
		 * exclusive entries currently only support private writable
		 * (ie. COW) mappings.
		 */
		VM_BUG_ON(!is_cow_mapping(src_vma->vm_flags));
		if (try_restore_exclusive_pte(src_pte, src_vma, addr))
			return -EBUSY;
		return -ENOENT;
	} else if (is_pte_marker_entry(entry)) {
		pte_marker marker = copy_pte_marker(entry, dst_vma);

		if (marker)
			set_pte_at(dst_mm, addr, dst_pte,
				   make_pte_marker(marker));
		return 0;
	}
	if (!userfaultfd_wp(dst_vma))
		pte = pte_swp_clear_uffd_wp(pte);
	set_pte_at(dst_mm, addr, dst_pte, pte);
	return 0;
}

inline void init_rss_vec(int *rss);
inline bool should_zap_page(struct zap_details *details, struct page *page);
inline void
zap_install_uffd_wp_if_needed(struct vm_area_struct *vma,
			      unsigned long addr, pte_t *pte,
			      struct zap_details *details, pte_t pteval);
void print_bad_pte(struct vm_area_struct *vma, unsigned long addr,
			  pte_t pte, struct page *page);
inline bool should_zap_cows(struct zap_details *details);
inline bool zap_drop_file_uffd_wp(struct zap_details *details);
inline void add_mm_rss_vec(struct mm_struct *mm, int *rss);

unsigned long my_zap_pte_range(struct mmu_gather *tlb,
				struct vm_area_struct *vma, pmd_t *pmd,
				unsigned long addr, unsigned long end,
				struct zap_details *details)
{
	struct mm_struct *mm = tlb->mm;
	int force_flush = 0;
	int rss[NR_MM_COUNTERS];
	spinlock_t *ptl;
	pte_t *start_pte;
	pte_t *pte;
	swp_entry_t entry;

	tlb_change_page_size(tlb, PAGE_SIZE);
	init_rss_vec(rss);
	start_pte = pte = pte_offset_map_lock(mm, pmd, addr, &ptl);
	if (!pte)
		return addr;

	flush_tlb_batched_pending(mm);
	arch_enter_lazy_mmu_mode();
	do {
		pte_t ptent = ptep_get(pte);
		struct page *page;

		if (pte_none(ptent))
			continue;

		if (need_resched())
			break;

		if (pte_present(ptent)) {
			unsigned int delay_rmap;

			page = vm_normal_page(vma, addr, ptent);
			if (unlikely(!should_zap_page(details, page)))
				continue;
			ptent = ptep_get_and_clear_full(mm, addr, pte,
							tlb->fullmm);
			arch_check_zapped_pte(vma, ptent);
			tlb_remove_tlb_entry(tlb, pte, addr);
			zap_install_uffd_wp_if_needed(vma, addr, pte, details,
						      ptent);
			if (unlikely(!page)) {
				ksm_might_unmap_zero_page(mm, ptent);
				continue;
			}

			delay_rmap = 0;
			if (!PageAnon(page)) {
				if (pte_dirty(ptent)) {
					set_page_dirty(page);
					if (tlb_delay_rmap(tlb)) {
						delay_rmap = 1;
						force_flush = 1;
					}
				}
				if (pte_young(ptent) && likely(vma_has_recency(vma)))
					mark_page_accessed(page);
			}
			rss[mm_counter(page)]--;
			if (!delay_rmap) {
				page_remove_rmap(page, vma, false);
				if (unlikely(page_mapcount(page) < 0))
					print_bad_pte(vma, addr, ptent, page);
			}
			if (unlikely(__tlb_remove_page(tlb, page, delay_rmap))) {
				force_flush = 1;
				addr += PAGE_SIZE;
				break;
			}
			continue;
		}

		/* An installed compressed PTE owns a slot reference, not a
		 * physical-page reference. Clear the mapping before putting it.
		 * A fault that already holds a temporary ref can finish safely.
		 */
		if (is_comp_pte(ptent)) {
			comp_entry_t compressed;
			bool valid;

			if (!should_zap_cows(details))
				continue;
			valid = pte_to_comp_entry(ptent, &compressed);
			pte_clear_not_present_full(mm, addr, pte, tlb->fullmm);
			zap_install_uffd_wp_if_needed(vma, addr, pte, details,
						      ptent);
			if (likely(valid)) {
				comp_entry_put(compressed);
			} else
				printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
			/* No resident RSS or physical rmap to remove. */
			continue;
		}

		entry = pte_to_swp_entry(ptent);
		if (is_device_private_entry(entry) ||
		    is_device_exclusive_entry(entry)) {
			page = pfn_swap_entry_to_page(entry);
			if (unlikely(!should_zap_page(details, page)))
				continue;
			/*
			 * Both device private/exclusive mappings should only
			 * work with anonymous page so far, so we don't need to
			 * consider uffd-wp bit when zap. For more information,
			 * see zap_install_uffd_wp_if_needed().
			 */
			WARN_ON_ONCE(!vma_is_anonymous(vma));
			rss[mm_counter(page)]--;
			if (is_device_private_entry(entry))
				page_remove_rmap(page, vma, false);
			put_page(page);
		} else if (!non_swap_entry(entry)) {
			/* Genuine swap entry, hence a private anon page */
			if (!should_zap_cows(details))
				continue;
			rss[MM_SWAPENTS]--;
			if (unlikely(!free_swap_and_cache(entry)))
				print_bad_pte(vma, addr, ptent, NULL);
		} else if (is_migration_entry(entry)) {
			page = pfn_swap_entry_to_page(entry);
			if (!should_zap_page(details, page))
				continue;
			rss[mm_counter(page)]--;
		} else if (pte_marker_entry_uffd_wp(entry)) {
			/*
			 * For anon: always drop the marker; for file: only
			 * drop the marker if explicitly requested.
			 */
			if (!vma_is_anonymous(vma) &&
			    !zap_drop_file_uffd_wp(details))
				continue;
		} else if (is_hwpoison_entry(entry) ||
			   is_poisoned_swp_entry(entry)) {
			if (!should_zap_cows(details))
				continue;
		} else {
			/* We should have covered all the swap entry types */
			WARN_ON_ONCE(1);
		}
		pte_clear_not_present_full(mm, addr, pte, tlb->fullmm);
		zap_install_uffd_wp_if_needed(vma, addr, pte, details, ptent);
	} while (pte++, addr += PAGE_SIZE, addr != end);

	add_mm_rss_vec(mm, rss);
	arch_leave_lazy_mmu_mode();

	/* Do the actual TLB flush before dropping ptl */
	if (force_flush) {
		tlb_flush_mmu_tlbonly(tlb);
		tlb_flush_rmaps(tlb, vma);
	}
	pte_unmap_unlock(start_pte, ptl);

	/*
	 * If we forced a TLB flush (either due to running out of
	 * batch buffers or because we needed to flush dirty TLB
	 * entries before releasing the ptl), free the batched
	 * memory too. Come back again if we didn't do everything.
	 */
	if (force_flush)
		tlb_flush_mmu(tlb);

	return addr;
}


KTDEF(vma_alloc_zeroed_movable_folio);
KTDEF(folio_add_lru_vma);
KTDEF(my_do_anonymous_page__1);
KTDEF(my_do_anonymous_page__2);
KTDEF(my_do_anonymous_page__3);
KTDEF(my_do_anonymous_page__4);
KTDEF(my_do_anonymous_page__5);
KTDEF(my_do_anonymous_page__6);
KTDEF(my_do_anonymous_page__7);
KTDEF(my_do_anonymous_page__8);
static vm_fault_t my_do_anonymous_page(struct vm_fault *vmf)
{
    ktime_t stopwatch[2];
	bool uffd_wp = vmf_orig_pte_uffd_wp(vmf);
	struct vm_area_struct *vma = vmf->vma;
	struct folio *folio;
	vm_fault_t ret = 0;
	pte_t entry;

	/* File mapping without ->vm_ops ? */
	if (vma->vm_flags & VM_SHARED)
		return VM_FAULT_SIGBUS;

	/*
	 * Use pte_alloc() instead of pte_alloc_map(), so that OOM can
	 * be distinguished from a transient failure of pte_offset_map().
	 */
	if (pte_alloc(vma->vm_mm, vmf->pmd)) {
		return VM_FAULT_OOM;
    }

	/* Use the zero-page for reads */
	if (!(vmf->flags & FAULT_FLAG_WRITE) &&
			!mm_forbids_zeropage(vma->vm_mm)) {
		entry = pte_mkspecial(pfn_pte(my_zero_pfn(vmf->address),
						vma->vm_page_prot));
		vmf->pte = my_pte_offset_map_lock(vma->vm_mm, vmf->pmd,
				vmf->address, &vmf->ptl);
		if (!vmf->pte) {
			goto unlock;
        }
		if (vmf_pte_changed(vmf)) {
			update_mmu_tlb(vma, vmf->address, vmf->pte);
			goto unlock;
		}
		ret = check_stable_address_space(vma->vm_mm);
		if (ret) {
			goto unlock;
        }
		/* Deliver the page fault to userland, check inside PT lock */
		if (userfaultfd_missing(vma)) {
			pte_unmap_unlock(vmf->pte, vmf->ptl);
            vm_fault_t tmp = handle_userfault(vmf, VM_UFFD_MISSING);
            return tmp;
			//return handle_userfault(vmf, VM_UFFD_MISSING);
		}

		goto setpte;
	}

	/* Allocate our own private page. */
	if (unlikely(anon_vma_prepare(vma)))
		goto oom;
    ktget(&stopwatch[0]);
	folio = vma_alloc_zeroed_movable_folio(vma, vmf->address);
    ktget(&stopwatch[1]);
    ktput(stopwatch, vma_alloc_zeroed_movable_folio);
	if (!folio)
		goto oom;

    ktget(&stopwatch[0]);
	if (mem_cgroup_charge(folio, vma->vm_mm, GFP_KERNEL)) {
        ktget(&stopwatch[1]);
        ktput(stopwatch, my_do_anonymous_page__1);
		goto oom_free_page;
    }
    ktget(&stopwatch[1]);
    ktput(stopwatch, my_do_anonymous_page__1);

	folio_throttle_swaprate(folio, GFP_KERNEL);

	/*
	 * The memory barrier inside __folio_mark_uptodate makes sure that
	 * preceding stores to the page contents become visible before
	 * the set_pte_at() write.
	 */
	__folio_mark_uptodate(folio);

	entry = mk_pte(&folio->page, vma->vm_page_prot);
	entry = pte_sw_mkyoung(entry);


    ktget(&stopwatch[0]);
	if (vma->vm_flags & VM_WRITE)
		entry = pte_mkwrite(pte_mkdirty(entry), vma);
    ktget(&stopwatch[1]);
    ktput(stopwatch, my_do_anonymous_page__2);


    ktget(&stopwatch[0]);
	vmf->pte = my_pte_offset_map_lock(vma->vm_mm, vmf->pmd, vmf->address,
			&vmf->ptl);
	if (!vmf->pte) {
    ktget(&stopwatch[1]);
    ktput(stopwatch, my_do_anonymous_page__3);

		goto release;
    }
    ktget(&stopwatch[1]);
    ktput(stopwatch, my_do_anonymous_page__3);

    ktget(&stopwatch[0]);
	if (vmf_pte_changed(vmf)) {
		update_mmu_tlb(vma, vmf->address, vmf->pte);
    ktget(&stopwatch[1]);
    ktput(stopwatch, my_do_anonymous_page__4);

		goto release;
	}
    ktget(&stopwatch[1]);
    ktput(stopwatch, my_do_anonymous_page__4);


    ktget(&stopwatch[0]);
	ret = check_stable_address_space(vma->vm_mm);
	if (ret) {
    ktget(&stopwatch[1]);
    ktput(stopwatch, my_do_anonymous_page__5);

		goto release;
    }
    ktget(&stopwatch[1]);
    ktput(stopwatch, my_do_anonymous_page__6);


	/* Deliver the page fault to userland, check inside PT lock */
    ktget(&stopwatch[0]);
	if (userfaultfd_missing(vma)) {
		pte_unmap_unlock(vmf->pte, vmf->ptl);
		folio_put(folio);
        vm_fault_t tmp = handle_userfault(vmf, VM_UFFD_MISSING);
    ktget(&stopwatch[1]);
    ktput(stopwatch, my_do_anonymous_page__7);

        return tmp;

		//return handle_userfault(vmf, VM_UFFD_MISSING);
	}

	inc_mm_counter(vma->vm_mm, MM_ANONPAGES);

	folio_add_new_anon_rmap(folio, vma, vmf->address);
    ktget(&stopwatch[1]);
    ktput(stopwatch, my_do_anonymous_page__7);

    ktget(&stopwatch[0]);
	my_folio_add_lru_vma(folio, vma);
    ktget(&stopwatch[1]);
    ktput(stopwatch, folio_add_lru_vma);

setpte:
    ktget(&stopwatch[0]);
	if (uffd_wp)
		entry = pte_mkuffd_wp(entry);
	set_pte_at(vma->vm_mm, vmf->address, vmf->pte, entry);

	/* No need to invalidate - it was non-present before */
	update_mmu_cache_range(vmf, vma, vmf->address, vmf->pte, 1);
    ktget(&stopwatch[1]);
    ktput(stopwatch, my_do_anonymous_page__8);
unlock:
	if (vmf->pte)
		pte_unmap_unlock(vmf->pte, vmf->ptl);
	return ret;
release:
	folio_put(folio);
	goto unlock;
oom_free_page:
	folio_put(folio);
oom:
	return VM_FAULT_OOM;
}

vm_fault_t do_fault(struct vm_fault *vmf);

KTDEF(my_do_anonymous_page);
static vm_fault_t my_do_pte_missing(struct vm_fault *vmf)
{
    ktime_t stopwatch[2];
    vm_fault_t tmp;

	if (vma_is_anonymous(vmf->vma)) {
		//return my_do_anonymous_page(vmf);

        ktget(&stopwatch[0]);
		tmp = my_do_anonymous_page(vmf);
        ktget(&stopwatch[1]);
        ktput(stopwatch, my_do_anonymous_page);
        return tmp;
    } else
		return do_fault(vmf);
}

vm_fault_t do_numa_page(struct vm_fault *vmf);
vm_fault_t do_wp_page(struct vm_fault *vmf)
	__releases(vmf->ptl);

/* Common restore body for a real fault and an explicit drain.
 * The caller holds mmap_lock and owns no PTE mapping or PTL. PTL
 * protects the PTE and its mapping reference; a second reference
 * protects the immutable payload while PTL is dropped. installed is
 * optional and is set only when this call publishes a present PTE.
 */
static vm_fault_t my_comp_restore_page(struct vm_fault *vmf, bool *installed)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	struct comp_pool *pool;
	struct page *page;
	struct folio *folio;
	comp_entry_t compressed;
	pte_t entry;
	vm_fault_t ret = 0;

	/* Revalidate the full PTE under PTL before acquiring a slot ref. */
	vmf->pte = my_pte_offset_map_lock(mm, vmf->pmd,
					  vmf->address, &vmf->ptl);
	if (!vmf->pte)
		return 0;
	if (!pte_same(ptep_get(vmf->pte), vmf->orig_pte))
		goto unlock_initial;
	if (unlikely(!pte_to_comp_entry(vmf->orig_pte, &compressed) ||
		     !comp_entry_get(compressed))) {
		printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
		ret = VM_FAULT_SIGBUS;
		goto unlock_initial;
	}
	pte_unmap_unlock(vmf->pte, vmf->ptl);
	vmf->pte = NULL;

	pool = my_pool_get(comp_pool_id(compressed));
	/* A validated compressed entry represents a private anonymous
	 * folio, which may have originated from COW in a file-backed VMA.
	 * Do not reject it solely because of the current VMA type.
	 */
	if (unlikely(!pool ||
		     (vma->vm_flags & (VM_SHARED | VM_MAYSHARE | VM_SPECIAL |
				      VM_HUGETLB | VM_SHADOW_STACK)))) {
		printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
		ret = VM_FAULT_SIGBUS;
		goto out_ref;
	}
	if (unlikely(anon_vma_prepare(vma))) {
		ret = VM_FAULT_OOM;
		goto out_ref;
	}

	/* The normal VMA allocator retains NUMA policy and uses my_rmqueue().
	 * The source pool identifies data, not the destination CPU. No PTL
	 * is held. During drain the common compression producer is stopped.
	 */
	folio = vma_alloc_zeroed_movable_folio(vma, vmf->address);
	if (!folio) {
		ret = VM_FAULT_OOM;
		goto out_ref;
	}
	page = &folio->page;
	if (mem_cgroup_charge(folio, mm, GFP_KERNEL)) {
		ret = VM_FAULT_OOM;
		goto out_page;
	}
	if (unlikely(my_pool_decompress_page(pool,
				    comp_slot_id(compressed), page))) {
		printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
		ret = VM_FAULT_SIGBUS;
		goto out_page;
	}
	__folio_mark_uptodate(folio);
	flush_icache_page(vma, page);

	/* Use the current VMA permissions, not a saved writable PTE.
	 * Every restore allocates a fresh private folio, including after
	 * fork. Read faults remain write protected. Preserve existing
	 * software flags and let the native WP path handle special cases.
	 */
	entry = pte_wrprotect(mk_pte(page, vma->vm_page_prot));
	entry = pte_sw_mkyoung(entry);
	if (pte_swp_soft_dirty(vmf->orig_pte))
		entry = pte_mksoft_dirty(entry);
	if (pte_swp_uffd_wp(vmf->orig_pte))
		entry = pte_mkuffd_wp(entry);
	else if (vmf->flags & FAULT_FLAG_WRITE)
		entry = maybe_mkwrite(pte_mkdirty(entry), vma);

	vmf->pte = my_pte_offset_map_lock(mm, vmf->pmd,
					  vmf->address, &vmf->ptl);
	if (!vmf->pte)
		goto out_page;
	/* Another fault/zap/permission change may have won. The temporary
	 * slot ref prevents slot reuse while we compare the full PTE.
	 */
	if (!pte_same(ptep_get(vmf->pte), vmf->orig_pte))
		goto unlock_page;
	ret = check_stable_address_space(mm);
	if (ret)
		goto unlock_page;

	inc_mm_counter(mm, MM_ANONPAGES);
	folio_add_new_anon_rmap(folio, vma, vmf->address);
	my_folio_add_lru_vma(folio, vma);
	set_pte_at(mm, vmf->address, vmf->pte, entry);
	if (installed)
		*installed = true;
	/* Transfer the allocation ref to the new mapping and drop the
	 * old compressed mapping ref only after installing the PTE.
	 */
	comp_entry_put(compressed);
	vmf->orig_pte = entry;
	if ((vmf->flags & FAULT_FLAG_WRITE) && !pte_write(entry)) {
		/* do_wp_page() releases PTL and unmaps the PTE. */
		ret = do_wp_page(vmf);
	} else {
		update_mmu_cache_range(vmf, vma, vmf->address, vmf->pte, 1);
		pte_unmap_unlock(vmf->pte, vmf->ptl);
	}
	vmf->pte = NULL;
	comp_entry_put(compressed); /* temporary fault reference */
	return ret;

unlock_page:
	pte_unmap_unlock(vmf->pte, vmf->ptl);
	vmf->pte = NULL;
out_page:
	/* The mapping still owns its ref unless another thread removed
	 * it. Drop only our allocation and temporary references here.
	 */
	folio_put(folio);
out_ref:
	comp_entry_put(compressed);
	return ret;

unlock_initial:
	pte_unmap_unlock(vmf->pte, vmf->ptl);
	vmf->pte = NULL;
	return ret;
}

/* Preserve the existing fault-entry and VMA-lock retry contract. */
static vm_fault_t my_do_comp_page(struct vm_fault *vmf)
{
	pte_unmap(vmf->pte);
	vmf->pte = NULL;
	if (vmf->flags & FAULT_FLAG_VMA_LOCK) {
		vma_end_read(vmf->vma);
		return VM_FAULT_RETRY;
	}
	return my_comp_restore_page(vmf, NULL);
}

/* Drain one mapping, not a synthetic user access. The caller pins
 * mm_users and holds mmap_lock for the entire call, but has already
 * dropped its PTL/PTE mapping. orig is a value snapshot, not a PTE
 * pointer. The common body reacquires PTL and checks it twice.
 * Return 1 if installed, 0 if raced, or a negative errno on failure.
 */
int my_comp_restore_pte(struct vm_area_struct *vma, pud_t *pud,
			 pmd_t *pmd, unsigned long address, pte_t orig)
{
	struct vm_fault vmf = {
		.vma = vma,
		.address = address & PAGE_MASK,
		.real_address = address,
		.pgoff = linear_page_index(vma, address),
		.gfp_mask = GFP_KERNEL,
		.flags = FAULT_FLAG_REMOTE | FAULT_FLAG_ORIG_PTE_VALID,
		.pud = pud,
		.pmd = pmd,
		.orig_pte = orig,
	};
	bool installed = false;
	vm_fault_t ret;

	mmap_assert_locked(vma->vm_mm);
	if (!is_comp_pte(orig))
		return -EINVAL;
	/* No WRITE/UNSHARE/ALLOW_RETRY flags: do not enter do_wp_page()
	 * or release the caller's mmap_lock as part of a fault retry.
	 */
	ret = my_comp_restore_page(&vmf, &installed);
	if (ret & VM_FAULT_OOM)
		return -ENOMEM;
	if (ret)
		return -EIO;
	return installed ? 1 : 0;
}

static vm_fault_t my_handle_pte_fault_internal(struct vm_fault *vmf)
{
	pte_t entry;

	if (unlikely(pmd_none(*vmf->pmd))) {
		/*
		 * Leave __pte_alloc() until later: because vm_ops->fault may
		 * want to allocate huge page, and if we expose page table
		 * for an instant, it will be difficult to retract from
		 * concurrent faults and from rmap lookups.
		 */
		vmf->pte = NULL;
		vmf->flags &= ~FAULT_FLAG_ORIG_PTE_VALID;
	} else {
		/*
		 * A regular pmd is established and it can't morph into a huge
		 * pmd by anon khugepaged, since that takes mmap_lock in write
		 * mode; but shmem or file collapse to THP could still morph
		 * it into a huge pmd: just retry later if so.
		 */
		vmf->pte = pte_offset_map_nolock(vmf->vma->vm_mm, vmf->pmd,
						 vmf->address, &vmf->ptl);
		if (unlikely(!vmf->pte))
			return 0;
		vmf->orig_pte = ptep_get_lockless(vmf->pte);
		vmf->flags |= FAULT_FLAG_ORIG_PTE_VALID;

		if (pte_none(vmf->orig_pte)) {
			pte_unmap(vmf->pte);
			vmf->pte = NULL;
		}
	}

	if (!vmf->pte)
		return my_do_pte_missing(vmf);

	if (!pte_present(vmf->orig_pte)) {
		if (is_comp_pte(vmf->orig_pte))
			return my_do_comp_page(vmf);
		return do_swap_page(vmf);
	}

	if (pte_protnone(vmf->orig_pte) && vma_is_accessible(vmf->vma))
		return do_numa_page(vmf);

	spin_lock(vmf->ptl);
	entry = vmf->orig_pte;
	if (unlikely(!pte_same(ptep_get(vmf->pte), entry))) {
		update_mmu_tlb(vmf->vma, vmf->address, vmf->pte);
		goto unlock;
	}
	if (vmf->flags & (FAULT_FLAG_WRITE|FAULT_FLAG_UNSHARE)) {
		if (!pte_write(entry))
			return do_wp_page(vmf);
		else if (likely(vmf->flags & FAULT_FLAG_WRITE))
			entry = pte_mkdirty(entry);
	}
	entry = pte_mkyoung(entry);
	if (ptep_set_access_flags(vmf->vma, vmf->address, vmf->pte, entry,
				vmf->flags & FAULT_FLAG_WRITE)) {
		update_mmu_cache_range(vmf, vmf->vma, vmf->address,
				vmf->pte, 1);
	} else {
		/* Skip spurious TLB flush for retried page fault */
		if (vmf->flags & FAULT_FLAG_TRIED)
			goto unlock;
		/*
		 * This is needed only for protection faults but the arch code
		 * is not yet telling us if this is a protection fault or not.
		 * This still avoids useless tlb flushes for .text page faults
		 * with threads.
		 */
		if (vmf->flags & FAULT_FLAG_WRITE)
			flush_tlb_fix_spurious_fault(vmf->vma, vmf->address,
						     vmf->pte);
	}
unlock:
	pte_unmap_unlock(vmf->pte, vmf->ptl);
	return 0;
}


KTDEF(my_handle_pte_fault);
vm_fault_t my_handle_pte_fault(struct vm_fault *vmf)
{
    vm_fault_t tmp;
    ktime_t stopwatch[2];

    ktget(&stopwatch[0]);
    tmp = my_handle_pte_fault_internal(vmf);
    ktget(&stopwatch[1]);
    ktput(stopwatch, my_handle_pte_fault);
    return tmp;
}





