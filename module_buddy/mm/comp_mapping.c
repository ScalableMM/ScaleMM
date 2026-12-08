/* SPDX-License-Identifier: GPL-2.0 */
/* Direct compression using a native migration PTE as the in-progress PTE. */
#include <linux/mm.h>
#include <linux/smp.h>
#include <linux/cpu.h>
#include <linux/memcontrol.h>
#include <linux/fs.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/mmap_lock.h>
#include <linux/mmu_notifier.h>
#include <linux/pagemap.h>
#include <linux/rmap.h>
#include <linux/userfaultfd_k.h>
#include <asm/cacheflush.h>

#include "pool.h"
#include "comp_mapping.h"
#include "comp_pte.h"

#if !defined(CONFIG_X86_64) || !defined(CONFIG_MIGRATION)
#error "Direct compression requires x86-64 and CONFIG_MIGRATION"
#endif

/* The supplied 6.6.8 kernel exports flush_tlb_mm_range. */
extern void flush_tlb_mm_range(struct mm_struct *mm, unsigned long start,
			       unsigned long end, unsigned int stride_shift,
			       bool freed_tables);

struct comp_mapping_walk {
	struct comp_pool *pool;
	struct mem_cgroup *memcg;
	/* On successful begin, mmap_lock and mm_count keep these valid.
	 * No PTE mapping or PTL is retained across the codec.
	 */
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	pmd_t *pmd;
	unsigned long address;
	pte_t saved_pte;
	pte_t migration_pte;

	/* Original exclusivity determines the compressed PTE software flag. */
	bool nonexclusive;
};

/* The exact present PTE is checked before this call. Allow ordinary
 * private file-backed VMAs containing an anonymous COW folio, not file
 * cache folios or special/device/DAX mappings. Ordinary VMA read/write/
 * execute permissions and stack growth are not compression exclusions.
 * The restore path uses current vm_page_prot and flush_icache_page();
 * ordinary PROTNONE resident PTEs are allowed; special, devmap and
 * unsupported PTEs are still rejected.
 * The caller holds mmap_lock and PTL, and retains mmap_lock until finish.
 */
static bool my_comp_vma_supported(struct vm_area_struct *vma)
{
	vm_flags_t flags = READ_ONCE(vma->vm_flags);
	struct file *file = READ_ONCE(vma->vm_file);

	if (!vma_is_anonymous(vma) || file) {
		if (!file)
			return false;
		if (!S_ISREG(file_inode(file)->i_mode) ||
		    IS_DAX(file_inode(file)) || !vma->anon_vma ||
		    !is_cow_mapping(flags))
			return false;
	}
	if (flags & (VM_SHARED | VM_MAYSHARE | VM_LOCKED |
	    VM_SPECIAL | VM_HUGETLB | VM_SHADOW_STACK | VM_UFFD_MISSING |
	    VM_UFFD_WP | VM_UFFD_MINOR))
		return false;
	return true;
}

static bool my_comp_folio_supported(struct comp_mapping_walk *walk,
				    struct folio *folio)
{
	if (!folio_test_locked(folio))
		return false;
	if (folio_test_lru(folio))
		return false;
	if (folio_test_large(folio))
		return false;
	if (!folio_test_anon(folio))
		return false;
	if (!folio_test_swapbacked(folio))
		return false;
	if (folio_test_swapcache(folio))
		return false;
	if (folio_test_ksm(folio))
		return false;
	if (folio_test_unevictable(folio))
		return false;
	if (folio_test_mlocked(folio))
		return false;
	if (folio_test_writeback(folio))
		return false;
	if (PageHWPoison(&folio->page))
		return false;
	if (!my_pool_page_is_local(walk->pool->owner_pzone, &folio->page))
		return false;
	return true;
}

/* Convert a single present anonymous PTE into a native migration PTE.
 * A non-exclusive folio is eligible only with one mapping and a read-only
 * PTE. The ordinary readable migration entry preserves that state.
 * Like try_to_migrate_one(), remove the physical rmap and mapping ref,
 * but retain the resident RSS until the final compression commit (or zap).
 * The caller's locked LRU isolation reference pins the original folio.
 * Faults on the migration entry wait for that folio lock in do_swap_page().
 */
static bool my_comp_begin_locked(struct comp_mapping_walk *walk,
				 struct folio *folio,
				 struct page_vma_mapped_walk *pvmw)
{
	struct vm_area_struct *vma = pvmw->vma;
	struct mm_struct *mm = vma->vm_mm;
	struct page *page = &folio->page;
	unsigned long addr = pvmw->address;
	pte_t saved, migration_pte;
	swp_entry_t entry;
	bool anon_exclusive;

	flush_cache_page(vma, addr, page_to_pfn(page));
	saved = ptep_get_and_clear(mm, addr, pvmw->pte);
	flush_tlb_mm_range(mm, addr, addr + PAGE_SIZE, PAGE_SHIFT, false);
	smp_mb();

	/* Recheck after the synchronous invalidation. A fast GUP must
	 * revalidate its old PTE, and the native anon-exclusive protocol
	 * below rejects pins before we remove the physical mapping.
	 */
	if (!pte_present(saved))
		goto restore;
	if (pte_pfn(saved) != folio_pfn(folio))
		goto restore;
	if (folio_mapcount(folio) != 1)
		goto restore;
	/* A writable anonymous PTE must be exclusive. Recheck the saved
	 * PTE and exclusivity after clearing it and synchronizing the TLB.
	 */
	anon_exclusive = PageAnonExclusive(page);
	if (pte_write(saved) && !anon_exclusive)
		goto restore;
	if (folio_maybe_dma_pinned(folio))
		goto restore;
	if (folio_ref_count(folio) != 2)
		goto restore;
	if (!my_comp_folio_supported(walk, folio))
		goto restore;

	/* Match try_to_migrate_one(): this helper is only valid for an
	 * originally exclusive anonymous page. Do not set the flag on
	 * a non-exclusive page merely because its mapcount is one.
	 */
	if (anon_exclusive && page_try_share_anon_rmap(page))
		goto restore;

	/* No fallible step until the migration entry is installed. */
	if (pte_dirty(saved))
		folio_mark_dirty(folio);
	if (pte_write(saved))
		entry = make_writable_migration_entry(page_to_pfn(page));
	else if (anon_exclusive)
		entry = make_readable_exclusive_migration_entry(page_to_pfn(page));
	else
		entry = make_readable_migration_entry(page_to_pfn(page));
	/* Preserve access state in a native migration entry, just as
	 * try_to_migrate_one() does. The saved PTE is used for rollback.
	 */
	if (pte_young(saved))
		entry = make_migration_entry_young(entry);
	if (pte_dirty(saved))
		entry = make_migration_entry_dirty(entry);
	migration_pte = swp_entry_to_pte(entry);
	if (pte_soft_dirty(saved))
		migration_pte = pte_swp_mksoft_dirty(migration_pte);

	mmgrab(mm);
	walk->mm = mm;
	walk->vma = vma;
	walk->pmd = pvmw->pmd;
	walk->address = addr;
	walk->saved_pte = saved;
	walk->migration_pte = migration_pte;
	walk->nonexclusive = !anon_exclusive;

	set_pte_at(mm, addr, pvmw->pte, migration_pte);
	page_remove_rmap(page, vma, false);
	folio_put(folio); /* drop the old present-PTE reference */
	return true;

restore:
	/* No successful exclusive-to-shared transition has occurred here. */
	set_pte_at(mm, addr, pvmw->pte, saved);
	return false;
}

/* rmap_walk() holds anon_vma read lock. Always try mmap_lock in this
 * reverse order, never wait and never assume the allocator owns it.
 * If the caller already holds this mm's lock, trylock either acquires
 * our own read reference or fails without blocking behind a writer.
 * Retain that reference across compression to stabilize the VMA/PMD.
 * Concurrent read-side zap is allowed.
 */
static bool my_comp_mapping_one(struct folio *folio,
				struct vm_area_struct *vma,
				unsigned long address, void *arg)
{
	struct comp_mapping_walk *walk = arg;
	DEFINE_FOLIO_VMA_WALK(pvmw, folio, vma, address, PVMW_SYNC);
	struct mm_struct *mm = vma->vm_mm;
	pte_t pte;
	bool started = false;

	if (!mmap_read_trylock(mm))
		return false;
	if (unlikely(!atomic_read(&mm->mm_users))) {
		mmap_read_unlock(mm);
		return true;
	}
	if (!page_vma_mapped_walk(&pvmw)) {
		mmap_read_unlock(mm);
		return true;
	}

	if (!pvmw.pte || !pvmw.ptl || !pvmw.pmd)
		goto out;
	pte = ptep_get(pvmw.pte);
	if (!pte_present(pte))
		goto out;
	if (pte_special(pte))
		goto out;
	if (pte_devmap(pte))
		goto out;
	if (pte_pfn(pte) != folio_pfn(folio))
		goto out;
	if (!my_comp_vma_supported(vma))
		goto out;
	if (pte_uffd_wp(pte))
		goto out;
	if (folio_memcg(folio) != walk->memcg)
		goto out;
	if (!my_comp_folio_supported(walk, folio))
		goto out;
	if (folio_mapcount(folio) != 1)
		goto out;
	if (pte_write(pte) && !PageAnonExclusive(&folio->page))
		goto out;
	if (folio_maybe_dma_pinned(folio))
		goto out;
	if (folio_ref_count(folio) != 2)
		goto out;
	if (mm_has_notifiers(mm))
		goto out;

	started = my_comp_begin_locked(walk, folio, &pvmw);
out:
	page_vma_mapped_walk_done(&pvmw);
	if (!started)
		mmap_read_unlock(mm);
	return false;
}

/* Restore the old mapping without adding RSS: a native migration entry
 * retains RSS but owns neither a physical mapcount nor a mapping ref.
 * Normally the PTE is unchanged. If software flags were changed, use
 * the current migration entry's permissions/flags as native migration does.
 */
static void my_comp_rollback_locked(struct comp_mapping_walk *walk,
				    struct folio *folio, pte_t *ptep,
				    pte_t current_pte, swp_entry_t entry)
{
	struct vm_area_struct *vma = walk->vma;
	struct page *page = &folio->page;
	rmap_t rmap_flags = RMAP_NONE;
	pte_t pte;

	/* The migration type records original exclusivity. A normal
	 * readable entry restores a non-exclusive anonymous mapping.
	 */
	if (!is_readable_migration_entry(entry))
		rmap_flags = RMAP_EXCLUSIVE;

	if (pte_same(current_pte, walk->migration_pte)) {
		pte = walk->saved_pte;
	} else {
		pte = mk_pte(page, READ_ONCE(vma->vm_page_prot));
		if (!is_migration_entry_young(entry))
			pte = pte_mkold(pte);
		if (folio_test_dirty(folio) && is_migration_entry_dirty(entry))
			pte = pte_mkdirty(pte);
		if (pte_swp_soft_dirty(current_pte))
			pte = pte_mksoft_dirty(pte);
		if (is_writable_migration_entry(entry)) {
			pte = pte_mkwrite(pte, vma);
		} else {
			/* Never restore a readable migration entry as writable. */
			pte = pte_wrprotect(pte);
			if (pte_swp_uffd_wp(current_pte))
				pte = pte_mkuffd_wp(pte);
		}
	}

	folio_get(folio);
	page_add_anon_rmap(page, vma, walk->address, rmap_flags);
	set_pte_at(walk->mm, walk->address, ptep, pte);
	update_mmu_cache(vma, walk->address, ptep);
}

/* Finish under the original mm's mmap read lock and a freshly acquired
 * PTL. A concurrent zap can remove the migration entry and decrement RSS;
 * in that case do not resurrect the mapping or adjust RSS again.
 * On commit, only RSS and slot ownership change: rmap/ref were removed
 * at begin. No second TLB invalidation is needed for a non-present PTE.
 */
static bool my_comp_finish(struct comp_mapping_walk *walk,
			   struct folio *folio, bool commit, pte_t compressed_pte)
{
	spinlock_t *ptl;
	pte_t *ptep, pte;
	swp_entry_t entry;
	bool installed = false;

	/* mmap_lock keeps the VMA/PMD alive. If no PTE table exists at
	 * this PMD, our entry no longer exists there either.
	 */
	ptep = pte_offset_map_lock(walk->mm, walk->pmd, walk->address, &ptl);
	if (!ptep)
		return false;
	pte = ptep_get(ptep);
	if (!is_swap_pte(pte))
		goto out;
	entry = pte_to_swp_entry(pte);
	if (!is_migration_entry(entry))
		goto out;
	if (pfn_swap_entry_to_page(entry) != &folio->page)
		goto out;

	/* A changed migration PTE must be restored, never left behind. */
	if (!commit)
		goto rollback;
	if (!pte_same(pte, walk->migration_pte))
		goto rollback;
	if (!atomic_read(&walk->mm->mm_users))
		goto rollback;
	if (folio_memcg(folio) != walk->memcg)
		goto rollback;
	if (!my_comp_folio_supported(walk, folio))
		goto rollback;
	if (folio_mapcount(folio))
		goto rollback;
	if (folio_maybe_dma_pinned(folio))
		goto rollback;
	if (folio_ref_count(folio) != 1)
		goto rollback;

	/* Keep the original exclusivity conservative. The slot reference
	 * protocol and fresh-folio restore already support non-exclusive
	 * compressed PTEs (including those produced by fork).
	 */
	if (!walk->nonexclusive)
		compressed_pte = pte_swp_mkexclusive(compressed_pte);
	if (pte_swp_soft_dirty(pte))
		compressed_pte = pte_swp_mksoft_dirty(compressed_pte);
	update_hiwater_rss(walk->mm);
	set_pte_at(walk->mm, walk->address, ptep, compressed_pte);
	dec_mm_counter(walk->mm, MM_ANONPAGES);
	installed = true;
	goto out;
rollback:
	my_comp_rollback_locked(walk, folio, ptep, pte, entry);
out:
	pte_unmap_unlock(ptep, ptl);
	return installed;
}

/* One rmap walk, one synchronous TLB invalidation, no snapshot.
 * All exits after begin finalize the migration PTE before the caller
 * unlocks the folio. The caller owns its LRU isolation reference.
 */
bool my_comp_mapping_compress(struct comp_pool *pool,
			      struct folio *folio,
			      struct mem_cgroup *memcg)
{
	struct comp_mapping_walk walk = {
		.pool = pool,
		.memcg = memcg,
	};
	struct rmap_walk_control rwc = {
		.arg = &walk,
		.rmap_one = my_comp_mapping_one,
		.anon_lock = folio_lock_anon_vma_read,
		.try_lock = true,
	};
	unsigned long slot = 0;
	unsigned long flags;
	size_t compressed_size = 0;
	comp_entry_t entry;
	pte_t compressed_pte = __pte(0);
	bool slot_owned = false, commit = false, installed = false;
	int ret;

	if (!pool || pool->cpu != raw_smp_processor_id())
		return false;
	if (!memcg)
		goto out;
	if (!my_comp_folio_supported(&walk, folio))
		goto out;
	if (folio_mapcount(folio) != 1)
		goto out;
	if (folio_memcg(folio) != memcg)
		goto out;

	rmap_walk(folio, &rwc);
	if (!walk.mm)
		goto out;

	if (folio_mapcount(folio))
		goto finish;
	if (folio_maybe_dma_pinned(folio))
		goto finish;
	if (folio_ref_count(folio) != 1)
		goto finish;

	ret = my_pool_compress_page(pool, &folio->page, &slot,
				    &compressed_size);
	if (ret) {
		if (ret != -E2BIG && ret != -ENOSPC)
			printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
		goto finish;
	}

	slot_owned = true;

	if (comp_entry(pool->cpu, slot, &entry)) {
		printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
		goto finish;
	}
	if (comp_entry_to_pte(entry, &compressed_pte)) {
		printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
		goto finish;
	}

	ret = my_pool_charge_slot(pool, slot, folio);
	if (ret) {
		if (ret != -ENOMEM && ret != -EOPNOTSUPP)
			printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
		goto finish;
	}

	commit = true;

finish:
	installed = my_comp_finish(&walk, folio, commit, compressed_pte);
	if (installed) {
		slot_owned = false;
		/* Count only payloads whose compressed PTE was committed.
		 * A successfully encoded slot that later rolls back is excluded.
		 */
		spin_lock_irqsave(&pool->lock, flags);
		pool->compressed_pages_total++;
		pool->compressed_payload_bytes_total += compressed_size;
		spin_unlock_irqrestore(&pool->lock, flags);
	}

	mmap_read_unlock(walk.mm);
	mmdrop(walk.mm);

	if (slot_owned)
		my_pool_put_slot(pool, slot);
out:
	return installed;
}

