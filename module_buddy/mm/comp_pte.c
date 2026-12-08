/* SPDX-License-Identifier: GPL-2.0 */
/* Stage 3a: independent compressed-entry API and synthetic PTE tests.
 * Reuse the architecture encoding, not the existing storage subsystem.
 */
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/highmem.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/huge_mm.h>
#include <linux/hugetlb.h>
#include <linux/moduleparam.h>
#include <linux/rcupdate.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/vmalloc.h>

#include "pool.h"
#include "comp_pte.h"

#ifndef CONFIG_X86_64
#error "Compression PTE encoding is currently supported on x86-64 only"
#endif
#ifndef COMP_PTE_TYPE
#error "Reserve COMP_PTE_TYPE in include/linux/swap.h and rebuild the kernel"
#endif
#ifndef COMP_PTE_TYPE_NUM
#error "Reserve one compressed PTE type in include/linux/swap.h"
#endif

int comp_entry(unsigned int pool_id, unsigned long slot_id, comp_entry_t *entry)
{
	if (!entry)
		return -EINVAL;
	if (pool_id > COMP_POOL_MASK || slot_id > COMP_SLOT_MASK)
		return -ERANGE;

	entry->val = ((unsigned long)pool_id << COMP_SLOT_BITS) | slot_id;
	return 0;
}

unsigned int comp_pool_id(comp_entry_t entry)
{
	return (entry.val >> COMP_SLOT_BITS) & COMP_POOL_MASK;
}

unsigned long comp_slot_id(comp_entry_t entry)
{
	return entry.val & COMP_SLOT_MASK;
}

int comp_entry_to_pte(comp_entry_t entry, pte_t *pte)
{
	if (!pte)
		return -EINVAL;
	if (entry.val > COMP_ENTRY_MASK)
		return -ERANGE;

	/* The generic entry and architecture conversion are confined here. */
	*pte = swp_entry_to_pte(swp_entry(COMP_PTE_TYPE, entry.val));
	return 0;
}

bool is_comp_pte(pte_t pte)
{
	if (pte_none(pte) || pte_present(pte))
		return false;
	return swp_type(pte_to_swp_entry(pte)) == COMP_PTE_TYPE;
}

bool pte_to_comp_entry(pte_t pte, comp_entry_t *entry)
{
	swp_entry_t encoded;
	unsigned long offset;

	if (!entry || pte_none(pte) || pte_present(pte))
		return false;
	encoded = pte_to_swp_entry(pte);
	if (swp_type(encoded) != COMP_PTE_TYPE)
		return false;

	/* pte_to_swp_entry() strips the existing software flag bits. */
	offset = swp_offset(encoded);
	if (offset > COMP_ENTRY_MASK)
		return false;
	entry->val = offset;
	return true;
}

/* Layout validity does not imply that a corresponding READY slot exists. */
static struct comp_pool *comp_entry_pool(comp_entry_t entry)
{
	struct comp_pool *pool;

	if (entry.val > COMP_ENTRY_MASK)
		return NULL;
	pool = my_pool_get(comp_pool_id(entry));
	if (!pool || comp_slot_id(entry) >= pool->nr_total_slots)
		return NULL;
	return pool;
}

bool comp_entry_get(comp_entry_t entry)
{
	struct comp_pool *pool = comp_entry_pool(entry);

	return pool && my_pool_get_slot(pool, comp_slot_id(entry));
}

void comp_entry_put(comp_entry_t entry)
{
	struct comp_pool *pool = comp_entry_pool(entry);

	if (!pool) {
		printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
		return;
	}
	my_pool_put_slot(pool, comp_slot_id(entry));
}

static bool comp_pte_roundtrip(unsigned int cpu, unsigned long slot)
{
	comp_entry_t entry, decoded;
	pte_t pte;

	if (comp_entry(cpu, slot, &entry) ||
	    comp_entry_to_pte(entry, &pte) ||
	    !is_comp_pte(pte) || !pte_to_comp_entry(pte, &decoded) ||
	    decoded.val != entry.val || comp_pool_id(decoded) != cpu ||
	    comp_slot_id(decoded) != slot)
		return false;

	/* These software bits must not alter the pool/slot ID. This test does
	 * not implement actual VMA permission, COW or userfaultfd handling.
	 */
	pte = pte_swp_mkexclusive(pte);
	pte = pte_swp_mksoft_dirty(pte);
	pte = pte_swp_mkuffd_wp(pte);
	return is_comp_pte(pte) && pte_to_comp_entry(pte, &decoded) &&
	       decoded.val == entry.val;
}

static int comp_pte_layout_test(void)
{
	comp_entry_t entry;
	pte_t pte;
	unsigned int type;

	BUILD_BUG_ON(COMP_PTE_TYPE_NUM != 1);
	BUILD_BUG_ON(COMP_PTE_TYPE != (1UL << MAX_SWAPFILES_SHIFT) - 1);
	BUILD_BUG_ON(COMP_PTE_TYPE != SWP_PTE_MARKER + SWP_PTE_MARKER_NUM);
	BUILD_BUG_ON(COMP_ENTRY_BITS > SWP_TYPE_SHIFT);
	BUILD_BUG_ON(COMP_ENTRY_BITS > 64 - SWP_OFFSET_FIRST_BIT - SWP_TYPE_BITS);

	if (!comp_pte_roundtrip(0, 0) ||
	    !comp_pte_roundtrip(9, 362955) ||
	    !comp_pte_roundtrip(255, 1234567) ||
	    !comp_pte_roundtrip(COMP_POOL_MASK, COMP_SLOT_MASK))
		return -EIO;

	if (comp_entry(COMP_POOL_MASK + 1, 0, &entry) != -ERANGE ||
	    comp_entry(0, COMP_SLOT_MASK + 1, &entry) != -ERANGE)
		return -EIO;
	entry.val = COMP_ENTRY_MASK + 1;
	if (comp_entry_to_pte(entry, &pte) != -ERANGE)
		return -EIO;

	/* Synthetic empty and present PTE values, never installed. */
	pte = __pte(0);
	if (is_comp_pte(pte) || pte_to_comp_entry(pte, &entry))
		return -EIO;
	pte = __pte(_PAGE_PRESENT);
	if (is_comp_pte(pte) || pte_to_comp_entry(pte, &entry))
		return -EIO;

	/* All other types must remain distinguishable. */
	for (type = 0; type < COMP_PTE_TYPE; type++) {
		pte = swp_entry_to_pte(swp_entry(type, 1));
		if (is_comp_pte(pte) || pte_to_comp_entry(pte, &entry))
			return -EIO;
	}
	/* Recognize our type but reject payload bits outside the ID layout. */
	pte = swp_entry_to_pte(swp_entry(COMP_PTE_TYPE, COMP_ENTRY_MASK + 1));
	if (!is_comp_pte(pte) || pte_to_comp_entry(pte, &entry))
		return -EIO;

	return 0;
}

int my_comp_pte_init(void)
{
	int ret = comp_pte_layout_test();

	if (ret)
		return ret;
	pr_info("comp_pte: type=%u pool_bits=%u slot_bits=%u layout=PASS\n",
		COMP_PTE_TYPE, COMP_POOL_BITS, COMP_SLOT_BITS);
	return 0;
}

/* Walk existing user page tables. The diagnostic pass is read-only;
 * the restore pass additionally uses the common restore body outside
 * PTL. Neither pass splits THPs or provides an atomic system snapshot.
 */

/* One reference to mm_count per collected task, not mm_users: collecting
 * the list must not keep all exiting processes' address spaces alive.
 * The task lock stabilizes task->mm while acquiring its mm_count reference.
 */
static int my_comp_scan_collect(struct mm_struct ***result, size_t *nr)
{
	struct task_struct *group, *task;
	struct mm_struct **mms, *mm;
	size_t capacity = 32, count = 0;
	int ret = 0;

	/* Reserve outside RCU, with room for ordinary task-list growth. */
	rcu_read_lock();
	for_each_process_thread(group, task)
		capacity++;
	rcu_read_unlock();

	mms = kvmalloc_array(capacity, sizeof(*mms), GFP_KERNEL);
	if (!mms)
		return -ENOMEM;

	rcu_read_lock();
	for_each_process_thread(group, task) {
		task_lock(task);
		mm = task->mm;
		if (mm && !(task->flags & PF_KTHREAD)) {
			if (count == capacity) {
				task_unlock(task);
				ret = -EAGAIN;
				goto out_unlock;
			}
			mmgrab(mm);
			mms[count++] = mm;
		}
		task_unlock(task);
	}
out_unlock:
	rcu_read_unlock();
	if (ret) {
		while (count)
			mmdrop(mms[--count]);
		kvfree(mms);
		return ret;
	}
	*result = mms;
	*nr = count;
	return 0;
}

static int my_comp_scan_mm_cmp(const void *a, const void *b)
{
	unsigned long x = (unsigned long)*(struct mm_struct * const *)a;
	unsigned long y = (unsigned long)*(struct mm_struct * const *)b;

	return (x > y) - (x < y);
}

/* mmap_lock and a live mm_users reference stabilize the address space.
 * Skip holes at the corresponding table level. Walk existing base-page
 * tables directly instead of asking a generic walker to split huge PMDs.
 * This module supports x86-64, including folded p4d levels.
 */
static void my_comp_scan_vma(struct vm_area_struct *vma,
			     struct comp_scan_stats *stats, bool restore)
{
	struct mm_struct *mm = vma->vm_mm;
	unsigned long addr = vma->vm_start, end = vma->vm_end;
	unsigned long next, pos;
	pgd_t *pgd, pgdval;
	p4d_t *p4d, p4dval;
	pud_t *pud, pudval;
	pmd_t *pmd, pmdval;
	pte_t *pte, *ptep;
	spinlock_t *ptl;

	/* Compressed mappings are base PTEs, never hugetlb entries. */
	if (is_vm_hugetlb_page(vma))
		return;
	stats->vmas++;

	while (addr < end) {
		next = pgd_addr_end(addr, end);
		pgd = pgd_offset(mm, addr);
		pgdval = READ_ONCE(*pgd);
		if (pgd_none(pgdval))
			goto advance;
		if (!pgd_present(pgdval) || pgd_bad(pgdval))
			goto bad;

		next = p4d_addr_end(addr, end);
		p4d = p4d_offset(pgd, addr);
		p4dval = READ_ONCE(*p4d);
		if (p4d_none(p4dval))
			goto advance;
		if (!p4d_present(p4dval) || p4d_bad(p4dval))
			goto bad;

		next = pud_addr_end(addr, end);
		pud = pud_offset(&p4dval, addr);
		pudval = READ_ONCE(*pud);
		if (pud_none(pudval) || !pud_present(pudval) ||
		    pud_leaf(pudval) || pud_trans_huge(pudval) ||
		    pud_devmap(pudval))
			goto advance;
		if (pud_bad(pudval))
			goto bad;

		next = pmd_addr_end(addr, end);
		pmd = pmd_offset(&pudval, addr);
		pmdval = pmdp_get_lockless(pmd);
		if (pmd_none(pmdval) || !pmd_present(pmdval) ||
		    pmd_leaf(pmdval) || pmd_trans_huge(pmdval) ||
		    pmd_devmap(pmdval))
			goto advance;
		if (pmd_bad(pmdval))
			goto bad;

		/* The v8 helper rechecks PMD identity after acquiring PTL.
		 * A disappearing table or a concurrent THP replacement may
		 * make it return NULL. Such changes are revisited next pass.
		 */
		pte = pte_offset_map_lock(mm, pmd, addr, &ptl);
		if (!pte)
			goto advance;
		for (pos = addr, ptep = pte; pos < next;
		     pos += PAGE_SIZE, ptep++) {
			pte_t val = ptep_get(ptep);
			comp_entry_t entry;

			stats->ptes++;
			if (!is_comp_pte(val))
				continue;
			stats->comp_ptes++;
			if (!pte_to_comp_entry(val, &entry)) {
				stats->malformed++;
				continue;
			}
			if (restore) {
				int ret;

				/* Allocation, charging and decompression may sleep.
				 * Drop both PTL and the PTE's RCU mapping. Never
				 * reuse ptep after that; resume by virtual address.
				 */
				pte_unmap_unlock(pte, ptl);
				ret = my_comp_restore_pte(vma, pud, pmd, pos, val);
				if (ret == 1)
					stats->restored++;
				else if (!ret)
					stats->restore_raced++;
				else if (ret == -ENOMEM)
					stats->restore_oom++;
				else
					stats->restore_errors++;
				/* Rewalk the remaining PTEs, including those in
				 * this PMD. Retry failed/raced entries next pass.
				 */
				next = pos + PAGE_SIZE;
				goto advance;
			}
		}
		pte_unmap_unlock(pte, ptl);
		goto advance;
bad:
		/* Diagnostics only: do not clear unexpected upper entries. */
		stats->bad_tables++;
advance:
		addr = next;
		cond_resched();
	}
}

static int my_comp_scan_all(struct comp_scan_stats *stats, bool restore)
{
	struct mm_struct **mms, *mm;
	struct vm_area_struct *vma;
	size_t nr, i;
	int ret;

	memset(stats, 0, sizeof(*stats));
	ret = my_comp_scan_collect(&mms, &nr);
	if (ret)
		return ret;

	/* CLONE_VM tasks share page tables. Retain the collected mm_count
	 * references until the end, so sorted pointer identities cannot be
	 * recycled during this pass.
	 */
	if (nr > 1)
		sort(mms, nr, sizeof(*mms), my_comp_scan_mm_cmp, NULL);
	for (i = 0; i < nr; i++) {
		mm = mms[i];
		if (i && mm == mms[i - 1])
			continue;
		stats->mm_snapshot++;
		if (!mmget_not_zero(mm)) {
			stats->mm_gone++;
			continue;
		}
		/* Only the current address space is pinned with mm_users.
		 * Unload must finish draining even if its caller is signaled.
		 * Keep the diagnostic read interruptible as before.
		 */
		if (restore) {
			mmap_read_lock(mm);
		} else {
			ret = mmap_read_lock_killable(mm);
			if (ret) {
				mmput(mm);
				break;
			}
		}
		{
			VMA_ITERATOR(vmi, mm, 0);

			for_each_vma(vmi, vma)
				my_comp_scan_vma(vma, stats, restore);
		}
		mmap_read_unlock(mm);
		stats->mm_scanned++;
		mmput(mm);
		cond_resched();
	}
	for (i = 0; i < nr; i++) {
		mmdrop(mms[i]);
		cond_resched();
	}
	kvfree(mms);
	return ret;
}

int my_comp_restore_pass(struct comp_scan_stats *stats)
{
	return my_comp_scan_all(stats, true);
}

/* Sample all initialized pools, including those belonging to an offline
 * CPU. Take each pool lock separately; do not hold it across a scan,
 * allocation, mmap_lock or a sleep. Once all producers have joined,
 * occupied slots cannot be newly allocated. A fork can only add a
 * reference to an already occupied slot.
 *
 * These counts say nothing about consumers which have already dropped
 * their last slot reference but have not yet returned from the hook.
 */
static void my_comp_drain_counts(unsigned long *used, unsigned long *charged)
{
	struct comp_pool *pool;
	unsigned long flags;
	int cpu;

	*used = 0;
	*charged = 0;
	for_each_possible_cpu(cpu) {
		pool = my_pool_get(cpu);
		if (!pool)
			continue;
		spin_lock_irqsave(&pool->lock, flags);
		*used += pool->nr_used_slots;
		*charged += pool->nr_charged_slots;
		spin_unlock_irqrestore(&pool->lock, flags);
	}
}

/* Exit-time drain only. All compression producers MUST have stopped and
 * joined before this function is called. Keep the pool and the existing
 * fault, copy, zap, allocation and LRU paths alive throughout the drain.
 *
 * An exit callback cannot veto module removal by returning an errno.
 * Do not return on allocation failure, an invalid entry, an interrupted
 * scan, or a nonzero count. Retry without spinning when no progress can
 * be made. A permanently un-restorable mapping can prevent rmmod from
 * completing; freeing its compressed data is not a valid fallback.
 *
 * Returning means the mappings are drained, NOT that module callbacks
 * have finished. The caller must separately disconnect and synchronize
 * all relevant hooks before freeing pools or module code.
 */
void my_comp_drain_all(void)
{
	struct comp_scan_stats stats;
	unsigned long used_before, charged_before, used, charged;
	unsigned long pass = 0, total_restored = 0;
	int ret;

	my_comp_drain_counts(&used_before, &charged_before);
	pr_info("comp_drain: begin used_slots=%lu charged_slots=%lu\n",
		used_before, charged_before);

	for (;;) {
		pass++;
		ret = my_comp_restore_pass(&stats);
		total_restored += stats.restored;
		my_comp_drain_counts(&used, &charged);

		/* Require a successful, clean pass after the last restore.
		 * A snapshot can miss a concurrent fork/exec or a dying mm;
		 * the occupied-slot counts cover their outstanding refs.
		 * Neither condition alone establishes completion.
		 */
		if (!ret && !stats.comp_ptes && !stats.malformed &&
		    !stats.bad_tables && !used && !charged) {
			pr_info("comp_drain: mappings drained passes=%lu total_restored=%lu used_slots=0 charged_slots=0\n",
				pass, total_restored);
			return;
		}

		if (!ret && !stats.malformed && !stats.bad_tables &&
		    (stats.restored || used < used_before ||
		     charged < charged_before)) {
			pr_info("comp_drain: pass=%lu mm=%lu comp_ptes=%lu restored=%lu raced=%lu oom=%lu errors=%lu used_slots=%lu charged_slots=%lu\n",
				pass, stats.mm_scanned, stats.comp_ptes,
				stats.restored, stats.restore_raced,
				stats.restore_oom, stats.restore_errors,
				used, charged);
			cond_resched();
		} else {
			pr_warn_ratelimited("comp_drain: retry pass=%lu ret=%d mm=%lu comp_ptes=%lu restored=%lu raced=%lu oom=%lu errors=%lu malformed=%lu bad_tables=%lu used_slots=%lu charged_slots=%lu\n",
				pass, ret, stats.mm_scanned, stats.comp_ptes,
				stats.restored, stats.restore_raced,
				stats.restore_oom, stats.restore_errors,
				stats.malformed, stats.bad_tables, used, charged);
			/* Uninterruptible delay: a signal to rmmod must not
			 * turn a failed drain into a successful module exit.
			 */
			msleep(100);
		}
		used_before = used;
		charged_before = charged;
	}
}

/* Temporary read-only diagnostic. Not a prepare-unload interface.
 * Run with the module loaded; do not run concurrently with rmmod.
 */
static int my_comp_scan_get(char *buf, const struct kernel_param *kp)
{
	struct comp_scan_stats stats;
	int ret;

	ret = my_comp_scan_all(&stats, false);
	if (ret)
		return ret;

	return scnprintf(buf, PAGE_SIZE,
		"mm_snapshot=%lu mm_scanned=%lu mm_gone=%lu "
		"vmas=%lu ptes=%lu comp_ptes=%lu malformed=%lu bad_tables=%lu\n",
		stats.mm_snapshot, stats.mm_scanned, stats.mm_gone,
		stats.vmas, stats.ptes, stats.comp_ptes, stats.malformed,
		stats.bad_tables);
}

static const struct kernel_param_ops pool_comp_pte_scan_ops = {
	.get = my_comp_scan_get,
};
module_param_cb(pool_comp_pte_scan, &pool_comp_pte_scan_ops, NULL, 0400);
MODULE_PARM_DESC(pool_comp_pte_scan,
		 "Read-only count of compressed PTEs in live user address spaces");

