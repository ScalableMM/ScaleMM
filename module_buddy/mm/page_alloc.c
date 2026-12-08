#include <linux/stddef.h>
#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/compiler.h>
#include <linux/kernel.h>
#include <linux/kasan.h>
#include <linux/kmsan.h>
#include <linux/module.h>
#include <linux/suspend.h>
#include <linux/ratelimit.h>
#include <linux/oom.h>
#include <linux/topology.h>
#include <linux/sysctl.h>
#include <linux/cpu.h>
#include <linux/cpuset.h>
#include <linux/memory_hotplug.h>
#include <linux/nodemask.h>
#include <linux/vmstat.h>
#include <linux/fault-inject.h>
#include <linux/compaction.h>
#include <trace/events/kmem.h>
#include <trace/events/oom.h>
#include <linux/prefetch.h>
#include <linux/mm_inline.h>
#include <linux/mmu_notifier.h>
#include <linux/migrate.h>
#include <linux/sched/mm.h>
#include <linux/page_owner.h>
#include <linux/page_table_check.h>
#include <linux/memcontrol.h>
#include <linux/mempolicy.h>
#include <linux/ftrace.h>
#include <linux/lockdep.h>
#include <linux/psi.h>
#include <linux/khugepaged.h>
#include <linux/delayacct.h>
#include <linux/percpu.h>
#include <linux/cache.h>
#include <asm/div64.h>
#include "internal.h"
#include "shuffle.h"
#include "page_reporting.h"

#include <linux/calclock.h>
#include <linux/pzone.h>
#include <linux/err.h>
#include <linux/kthread.h>
#include <linux/wait.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include "pool.h"

/* Exported by the patched built-in fs/proc/meminfo.c (display only). */
DECLARE_PER_CPU(long, modbuddy_pending_zero_pages);

/*
 * Refill hysteresis: the stock zone watermark is a lower bound and the
 * percentages are deliberately conservative first-tuning values.
 * Dirty pages remain unallocatable until CLZERO + SFENCE has completed.
 */
#define MY_CLEAN_REFILL_LOW_PCT  20
#define MY_CLEAN_REFILL_HIGH_PCT 40
#define MY_DIRTY_ZERO_BATCH     256
#define MY_DIRTY_PUBLISH_BATCH  32  /* Bound p_free_lock hold time. */


#if defined(CONFIG_SMP) || defined(CONFIG_PREEMPT_RT)
/*
 * On SMP, spin_trylock is sufficient protection.
 * On PREEMPT_RT, spin_trylock is equivalent on both SMP and UP.
 */
#define pcp_trylock_prepare(flags)	do { } while (0)
#define pcp_trylock_finish(flag)	do { } while (0)
#else

/* UP spin_trylock always succeeds so disable IRQs to prevent re-entrancy. */
#define pcp_trylock_prepare(flags)	local_irq_save(flags)
#define pcp_trylock_finish(flags)	local_irq_restore(flags)
#endif

/*
 * Locking a pcp requires a PCP lookup followed by a spinlock. To avoid
 * a migration causing the wrong PCP to be locked and remote memory being
 * potentially allocated, pin the task to the CPU for the lookup+lock.
 * preempt_disable is used on !RT because it is faster than migrate_disable.
 * migrate_disable is used on RT because otherwise RT spinlock usage is
 * interfered with and a high priority task cannot preempt the allocator.
 */
#ifndef CONFIG_PREEMPT_RT
#define pcpu_task_pin()		preempt_disable()
#define pcpu_task_unpin()	preempt_enable()
#else
#define pcpu_task_pin()		migrate_disable()
#define pcpu_task_unpin()	migrate_enable()
#endif

/*
 * Generic helper to lookup and a per-cpu variable with an embedded spinlock.
 * Return value should be used with equivalent unlock helper.
 */
#define pcpu_spin_lock(type, member, ptr)				\
	({									\
	 type *_ret;							\
	 pcpu_task_pin();						\
	 _ret = this_cpu_ptr(ptr);					\
	 spin_lock(&_ret->member);					\
	 _ret;								\
	 })

#define pcpu_spin_trylock(type, member, ptr)				\
	({									\
	 type *_ret;							\
	 pcpu_task_pin();						\
	 _ret = this_cpu_ptr(ptr);					\
	 if (!spin_trylock(&_ret->member)) {				\
	 pcpu_task_unpin();					\
	 _ret = NULL;						\
	 }								\
	 _ret;								\
	 })

#define pcpu_spin_unlock(member, ptr)					\
	({									\
	 spin_unlock(&ptr->member);					\
	 pcpu_task_unpin();						\
	 })

/* struct per_cpu_pages specific helpers. */
#define pcp_spin_lock(ptr)						\
	pcpu_spin_lock(struct per_cpu_pages, lock, ptr)

#define pcp_spin_trylock(ptr)						\
	pcpu_spin_trylock(struct per_cpu_pages, lock, ptr)

#define pcp_spin_unlock(ptr)						\
	pcpu_spin_unlock(lock, ptr)

atomic_t my_flag1;

inline bool has_unaccepted_memory(void);
bool try_to_accept_memory(struct zone *zone, unsigned int order);
inline bool pcp_allowed_order(unsigned int order);
int __maybe_unused bad_range(struct zone *zone, struct page *page);
inline bool check_new_pages(struct page *page, unsigned int order);
inline void set_buddy_order(struct page *page, unsigned int order);
inline void set_pcppage_migratetype(struct page *page, int migratetype);

typedef int __bitwise fpi_t;

static inline int get_pcppage_migratetype(struct page *page)
{
	return page->index;
}
inline unsigned int order_to_pindex(int migratetype, int order);
inline void zone_statistics(struct zone *preferred_zone, struct zone *z,
		long nr_account);
int find_suitable_fallback(struct free_area *area, unsigned int order,
		int migratetype, bool only_stealable,
		bool *can_steal);


inline struct capture_control *task_capc(struct zone *zone);
inline bool
compaction_capture(struct capture_control *capc, struct page *page,
		int order, int migratetype);
inline int get_pfnblock_migratetype(const struct page *page,
		unsigned long pfn);
inline void del_page_from_free_list(struct page *page, struct zone *zone,
		unsigned int order);

#define FPI_SKIP_REPORT_NOTIFY	((__force fpi_t)BIT(0))
#define FPI_TO_TAIL		((__force fpi_t)BIT(1))
inline bool
buddy_merge_likely(unsigned long pfn, unsigned long buddy_pfn,
		struct page *page, unsigned int order);
inline void add_to_free_list_tail(struct page *page, struct zone *zone,
		unsigned int order, int migratetype);
inline void add_to_free_list(struct page *page, struct zone *zone,
		unsigned int order, int migratetype);



void my_debug_thp_supply(const char *stage)
{
    struct zone *zone;

    for_each_populated_zone(zone) {
        struct p_zone __percpu *pzones;
        unsigned long clean = 0, dirty = 0;
        unsigned long clean_thp = 0, dirty_thp = 0;
        int nid = zone_to_nid(zone);
        int step, order;

        pzones = my_zone_pzones(zone);
        if (!pzones)
            continue;

        for (step = 0; step < MY_CPUS_PER_NODE; step++) {
            int cpu = my_pzone_node_first_cpu(nid) + step;
            struct p_zone *pzone = per_cpu_ptr(pzones, cpu);
            unsigned long flags;

            spin_lock_irqsave(&pzone->p_free_lock, flags);

            clean += pzone->p_nr_free_pages;

            for (order = 9; order <= MAX_ORDER; order++)
                clean_thp +=
                    pzone->p_free_area[order].nr_free
                    << (order - 9);

            spin_unlock_irqrestore(&pzone->p_free_lock, flags);

            spin_lock_irqsave(&pzone->p_dirty_lock, flags);

            dirty += pzone->p_nr_dirty_pages;

            for (order = 9; order <= MAX_ORDER; order++)
                dirty_thp +=
                    pzone->p_dirty_area[order].nr_free
                    << (order - 9);

            spin_unlock_irqrestore(&pzone->p_dirty_lock, flags);
        }

        pr_info("THP-SUPPLY: %s nid=%d zone=%s "
                "clean_pages=%lu dirty_pages=%lu "
                "clean_thp=%lu dirty_thp=%lu\n",
                stage, nid, zone->name,
                clean, dirty, clean_thp, dirty_thp);
    }
}

static void my_global_free_one_page(struct page *page,
		unsigned long pfn,
		struct zone *zone, unsigned int order,
		int migratetype, fpi_t fpi_flags)
{
	struct capture_control *capc = task_capc(zone);
	unsigned long buddy_pfn = 0;
	unsigned long combined_pfn;
	struct page *buddy;
	bool to_tail;

	VM_BUG_ON(!zone_is_initialized(zone));
	VM_BUG_ON_PAGE(page->flags & PAGE_FLAGS_CHECK_AT_PREP, page);

	VM_BUG_ON(migratetype == -1);
	if (likely(!is_migrate_isolate(migratetype)))
		__mod_zone_freepage_state(zone, 1 << order, migratetype);

	VM_BUG_ON_PAGE(pfn & ((1 << order) - 1), page);
	VM_BUG_ON_PAGE(bad_range(zone, page), page);

	while (order < MAX_ORDER) {
		if (compaction_capture(capc, page, order, migratetype)) {
			__mod_zone_freepage_state(zone, -(1 << order),
					migratetype);
			return;
		}

		buddy = find_buddy_page_pfn(page, pfn, order, &buddy_pfn);
		if (!buddy)
			goto done_merging;

		if (unlikely(order >= pageblock_order)) {
			/*
			 * We want to prevent merge between freepages on pageblock
			 * without fallbacks and normal pageblock. Without this,
			 * pageblock isolation could cause incorrect freepage or CMA
			 * accounting or HIGHATOMIC accounting.
			 */
			int buddy_mt = get_pfnblock_migratetype(buddy, buddy_pfn);

			if (migratetype != buddy_mt
					&& (!migratetype_is_mergeable(migratetype) ||
						!migratetype_is_mergeable(buddy_mt)))
				goto done_merging;
		}

		/*
		 * Our buddy is free or it is CONFIG_DEBUG_PAGEALLOC guard page,
		 * merge with it and move up one order.
		 */
		if (page_is_guard(buddy))
			clear_page_guard(zone, buddy, order, migratetype);
		else
			del_page_from_free_list(buddy, zone, order);
		combined_pfn = buddy_pfn & pfn;
		page = page + (combined_pfn - pfn);
		pfn = combined_pfn;
		order++;
	}

done_merging:
	set_buddy_order(page, order);

	if (fpi_flags & FPI_TO_TAIL)
		to_tail = true;
	else if (is_shuffle_order(order))
		to_tail = shuffle_pick_tail();
	else
		to_tail = buddy_merge_likely(pfn, buddy_pfn, page, order);

	if (to_tail)
		add_to_free_list_tail(page, zone, order, migratetype);
	else
		add_to_free_list(page, zone, order, migratetype);

	/* Notify page reporting subsystem of freed page */
	if (!(fpi_flags & FPI_SKIP_REPORT_NOTIFY))
		page_reporting_notify_free(order);
}

void __my_free_one_page(struct page *page,
		unsigned long pfn,
		struct zone *zone, unsigned int order,
		int migratetype, fpi_t fpi_flags);

inline int pindex_to_order(unsigned int pindex);

#define FPI_NONE		((__force fpi_t)0)
void my_free_pcppages_bulk(struct zone *zone, int count,
		struct per_cpu_pages *pcp,
		int pindex)
{
	unsigned int order;
	bool isolated_pageblocks;
	struct page *page;

	/*
	 * Ensure proper count is passed which otherwise would stuck in the
	 * below while (list_empty(list)) loop.
	 */
	count = min(pcp->count, count);

	/* Ensure requested pindex is drained first. */
	pindex = pindex - 1;

	/* The active pzone hook must not acquire zone->lock here. */
	isolated_pageblocks = has_isolate_pageblock(zone);

	while (count > 0) {
		struct list_head *list;
		int nr_pages;

		/* Remove pages from lists in a round-robin fashion. */
		do {
			if (++pindex > NR_PCP_LISTS - 1)
				pindex = 0;
			list = &pcp->lists[pindex];
		} while (list_empty(list));

		order = pindex_to_order(pindex);
		nr_pages = 1 << order;
		do {
			int mt;

			page = list_last_entry(list, struct page, pcp_list);
			mt = get_pcppage_migratetype(page);

			/* must delete to avoid corrupting pcp list */
			list_del(&page->pcp_list);
			count -= nr_pages;
			pcp->count -= nr_pages;

			/* MIGRATE_ISOLATE page should not go to pcplists */
			VM_BUG_ON_PAGE(is_migrate_isolate(mt), page);
			/* Pageblock could have been isolated meanwhile */
			if (unlikely(isolated_pageblocks))
				mt = get_pageblock_migratetype(page);

			__my_free_one_page(page, page_to_pfn(page), zone, order, mt, FPI_NONE);
			trace_mm_page_pcpu_drain(page, order, mt);
		} while (count > 0 && !list_empty(list));
	}

}

struct p_zone;

/* Published before the corresponding pzone becomes active. */
u8 *my_zone_owner_slots[MY_NODES][MAX_NR_ZONES];

extern void drain_all_pages(struct zone *zone);

/* Defined below, reused for page zeroing without allocator locks. */
void my_kernel_init_pages(struct page *page, int numpages);
static void my_zero_page_block(struct page *page, unsigned int order);

static inline long my_zone_watermark_unusable_free(struct zone *zone,
		unsigned int order,
		unsigned int alloc_flags)
{
	long unusable_free = (1UL << order) - 1;

	if (likely(!(alloc_flags & ALLOC_RESERVES)))
		unusable_free += zone->nr_reserved_highatomic;
#ifdef CONFIG_CMA
	if (!(alloc_flags & ALLOC_CMA))
		unusable_free += zone_page_state(zone, NR_FREE_CMA_PAGES);
#endif
#ifdef CONFIG_UNACCEPTED_MEMORY
	unusable_free += zone_page_state(zone, NR_UNACCEPTED);
#endif
	return unusable_free;
}

/* Dirty pages are deliberately absent from NR_FREE_PAGES. Count queued
 * dirty base pages only for the allocator, which can zero them on demand.
 * Detached/zeroing blocks are excluded. Scan only after clean capacity fails.
 */
static bool my_is_use_dirty_area;

static unsigned long my_zone_dirty_pages(struct zone *zone)
{
	struct p_zone __percpu *pzones = my_zone_pzones(zone);
	unsigned long dirty = 0;
	int nid = zone_to_nid(zone);
	int step;

	if (unlikely(!pzones || !READ_ONCE(my_is_use_dirty_area) ||
			has_isolate_pageblock(zone)))
		return 0;

	for (step = 0; step < MY_CPUS_PER_NODE; step++) {
		int cpu = my_pzone_node_first_cpu(nid) + step;
		struct p_zone *pzone = per_cpu_ptr(pzones, cpu);

		dirty += READ_ONCE(pzone->p_nr_dirty_pages);
	}

	return dirty;
}

/*
 * One pinned kthread per online CPU, shared by that CPU's populated zones.
 * pending_zones is a per-CPU, one-bit-per-zone *wake request*, not a refill
 * active/inactive state.  An atomic request bit plus wait_event() prevents
 * a LOW-triggered wake-up from being lost just as a thread falls asleep.
 */
struct my_refill_cpu {
	struct task_struct *task;
	wait_queue_head_t wait;
	atomic_long_t pending_zones;
	atomic_long_t pending_orders[MAX_NR_ZONES];
	int cpu;
	int nid;
};

static struct my_refill_cpu my_refill_cpus[MY_TOTAL_CPUS];

/* LOW/HIGH are per-owner-pzone targets, not whole-zone watermarks. */
static unsigned long my_clean_refill_low(struct zone *zone)
{
	unsigned long managed = zone_managed_pages(zone) / MY_CPUS_PER_NODE;

	return managed * MY_CLEAN_REFILL_LOW_PCT / 100;
}

static unsigned long my_clean_refill_high(struct zone *zone)
{
	unsigned long managed = zone_managed_pages(zone) / MY_CPUS_PER_NODE;

	return managed * MY_CLEAN_REFILL_HIGH_PCT / 100;
}

/*
 * Request a refill only from this pzone's existing pinned worker.
 * No pzone lock is held here.  Reuse the existing pending_zones bitmap,
 * and avoid redundant wake_up() calls while a request is still pending.
 */
static void my_zone_start_refill(struct zone *zone, int cpu,
		unsigned int order, bool order_miss)
{
	struct my_refill_cpu *refill = &my_refill_cpus[cpu];
	unsigned long zone_bit = BIT(zone_idx(zone));

	if (unlikely(!READ_ONCE(my_is_use_dirty_area) ||
				!my_zone_pzone_active(zone)))
		return;

	VM_BUG_ON(!my_pzone_cpu_belongs_to_node(cpu, zone_to_nid(zone)));

	if (order_miss)
		atomic_long_or(BIT(order), &refill->pending_orders[zone_idx(zone)]);

	if (!(atomic_long_fetch_or(zone_bit, &refill->pending_zones) &
				zone_bit))
		wake_up(&refill->wait);
}

/* A miss or shortage is local to this pzone, not a zone allocation veto. */
static void my_zone_maybe_start_refill(struct zone *zone,
		struct p_zone *pzone, bool local_miss, unsigned int order)
{
	if ((local_miss ||
	     READ_ONCE(pzone->p_nr_free_pages) <= my_clean_refill_low(zone)) &&
	    READ_ONCE(pzone->p_nr_dirty_pages))
		my_zone_start_refill(zone, pzone->cpu, order, local_miss);
}

/* Shared zone-level reserve arithmetic, in base pages, for every order. */
static bool my_zone_watermark_capacity_ok(struct zone *zone,
		unsigned int order, unsigned long mark, int highest_zoneidx,
		unsigned int alloc_flags, long free_pages)
{
	long min = mark;

	free_pages -= my_zone_watermark_unusable_free(zone, order, alloc_flags);
	if (unlikely(alloc_flags & ALLOC_RESERVES)) {
		if (alloc_flags & ALLOC_MIN_RESERVE) {
			min -= min / 2;
			if (alloc_flags & ALLOC_NON_BLOCK)
				min -= min / 4;
		}
		if (alloc_flags & ALLOC_OOM)
			min -= min / 2;
	}
	return free_pages > min + (long)zone->lowmem_reserve[highest_zoneidx];
}

/* Allocation-specific watermark: capacity only. my_rmqueue() determines
 * contiguous availability (including PCP, dirty blocks and same-zone cores).
 * A high-order pre-scan of the clean buddy would wrongly exclude dirty/PCP
 * blocks and repeat the allocator's work. No core-local capacity veto.
 */
static bool my_zone_watermark_ok(struct zone *zone, unsigned int order,
		unsigned long mark, int highest_zoneidx,
		unsigned int alloc_flags, long free_pages)
{
	if (my_zone_watermark_capacity_ok(zone, order, mark, highest_zoneidx,
					alloc_flags, free_pages))
		return true;
	return my_zone_watermark_capacity_ok(zone, order, mark, highest_zoneidx,
			alloc_flags, free_pages + (long)my_zone_dirty_pages(zone));
}

/* Non-allocator users (compaction, reclaim, etc.) must not treat unzeroed
 * blocks as immediately free. Keep the clean-only high-order availability test.
 */
bool __my_zone_watermark_ok(struct zone *zone, unsigned int order,
		unsigned long mark, int highest_zoneidx,
		unsigned int alloc_flags, long free_pages)
{
	if (!my_zone_watermark_capacity_ok(zone, order, mark, highest_zoneidx,
					  alloc_flags, free_pages))
		return false;
	return !order || my_pzone_has_suitable_page(zone, order, alloc_flags);
}

/* Module allocator only: the built-in slowpath keeps its existing hook. */
static bool my_zone_watermark_fast(struct zone *zone, unsigned int order,
		unsigned long mark, int highest_zoneidx,
		unsigned int alloc_flags, gfp_t gfp_mask)
{
	long free_pages = zone_page_state(zone, NR_FREE_PAGES);

	(void)gfp_mask;
	/* Preserve the original order-0 clean-capacity fast path. */
	if (!order) {
		long usable_free = free_pages;
		long reserved = my_zone_watermark_unusable_free(zone, 0,
				alloc_flags);

		usable_free -= min(usable_free, reserved);
		if (usable_free > (long)mark +
				(long)zone->lowmem_reserve[highest_zoneidx])
			return true;
	}
	if (my_zone_watermark_ok(zone, order, mark, highest_zoneidx,
				 alloc_flags, free_pages))
		return true;

	/* Preserve the stock special order-0 MIN-reserve boost exception. */
	if (unlikely(!order && (alloc_flags & ALLOC_MIN_RESERVE) &&
			zone->watermark_boost &&
			((alloc_flags & ALLOC_WMARK_MASK) == WMARK_MIN))) {
		mark = zone->_watermark[WMARK_MIN];
		return my_zone_watermark_ok(zone, order, mark, highest_zoneidx,
					     alloc_flags, free_pages);
	}
	return false;
}

static void my_pzone_free_one_page_locked(struct page *page,
		unsigned long pfn,
		struct zone *zone,
		struct p_zone *pzone,
		unsigned int owner_cpu,
		unsigned int order,
		int migratetype,
		fpi_t fpi_flags)
{
	struct capture_control *capc = task_capc(zone);
	unsigned long buddy_pfn = 0;
	unsigned long combined_pfn;
	struct page *buddy;
	bool to_tail;

	//    lockdep_assert_held(&zone->lock);
	//    lockdep_assert_held(&pzone->p_lock);
	//
	//    VM_BUG_ON(!zone_is_initialized(zone));
	//    VM_BUG_ON_PAGE(page->flags & PAGE_FLAGS_CHECK_AT_PREP, page);
	//    VM_BUG_ON(migratetype == -1);
	//    VM_BUG_ON_PAGE(pfn & ((1UL << order) - 1), page);
	//    VM_BUG_ON_PAGE(bad_range(zone, page), page);
	//    VM_BUG_ON(!my_pzone_cpu_belongs_to_node(owner_cpu,
	//                                             zone_to_nid(zone)));

	if (likely(!is_migrate_isolate(migratetype)))
		__mod_zone_freepage_state(zone, 1UL << order, migratetype);

	while (order < MAX_ORDER) {
		if (compaction_capture(capc, page, order, migratetype)) {
			__mod_zone_freepage_state(zone, -(1UL << order),
					migratetype);
			return;
		}

		buddy = find_buddy_page_pfn(page, pfn, order, &buddy_pfn);
		if (!buddy)
			goto done_merging;

		/*
		 * PageBuddy is shared by the global and pzone buddy allocators.
		 * Merge only when the buddy belongs to the same owner pzone.
		 */
		if (!page_is_guard(buddy) &&
				my_page_owner_cpu(buddy) != owner_cpu)
			goto done_merging;

		if (unlikely(order >= pageblock_order)) {
			int buddy_mt = get_pfnblock_migratetype(buddy, buddy_pfn);

			if (migratetype != buddy_mt &&
					(!migratetype_is_mergeable(migratetype) ||
					 !migratetype_is_mergeable(buddy_mt)))
				goto done_merging;
		}

		if (page_is_guard(buddy))
			clear_page_guard(zone, buddy, order, migratetype);
		else
			my_pzone_del_locked(pzone, buddy, order);

		combined_pfn = buddy_pfn & pfn;
		page = page + (combined_pfn - pfn);
		pfn = combined_pfn;
		order++;
	}

done_merging:
	set_buddy_order(page, order);

	if (fpi_flags & FPI_TO_TAIL)
		to_tail = true;
	else if (is_shuffle_order(order))
		to_tail = shuffle_pick_tail();
	else
		to_tail = false;

	my_pzone_add_locked(pzone, page, order, migratetype, to_tail);

	if (!(fpi_flags & FPI_SKIP_REPORT_NOTIFY))
		page_reporting_notify_free(order);
}

void __my_free_one_page(struct page *page,
		unsigned long pfn,
		struct zone *zone, unsigned int order,
		int migratetype, fpi_t fpi_flags)
{
	struct p_zone __percpu *pzones;
	struct p_zone *pzone;
	unsigned int owner_cpu;
	unsigned long flags;

retry:
	if (unlikely(!my_zone_pzone_active(zone)))
		goto global;

	pzones = READ_ONCE(zone->pzones);
	if (unlikely(!pzones))
		goto global;

	owner_cpu = my_free_owner_cpu(zone, page, pfn, order);
	pzone = per_cpu_ptr(pzones, owner_cpu);

	spin_lock_irqsave(&pzone->p_free_lock, flags);

	if (unlikely(!my_zone_pzone_active(zone) ||
				READ_ONCE(zone->pzones) != pzones)) {
		spin_unlock_irqrestore(&pzone->p_free_lock, flags);
		goto global;
	}

	my_pzone_free_one_page_locked(page, pfn, zone, pzone,
			owner_cpu, order,
			migratetype, fpi_flags);

	spin_unlock_irqrestore(&pzone->p_free_lock, flags);
	return;

global:
	/* Only the inactive-zone fallback needs the original zone lock.
	 * A kernel caller already holding zone->lock cannot reach here
	 * while its active-zone hook remains valid.
	 */
	spin_lock_irqsave(&zone->lock, flags);
	if (unlikely(my_zone_pzone_active(zone))) {
		spin_unlock_irqrestore(&zone->lock, flags);
		goto retry;
	}
	if (unlikely(has_isolate_pageblock(zone) ||
		is_migrate_isolate(migratetype)))
		migratetype = get_pfnblock_migratetype(page, pfn);
	my_global_free_one_page(page, pfn, zone, order,
			migratetype, fpi_flags);
	spin_unlock_irqrestore(&zone->lock, flags);
}

/* Dirty blocks have their order in the list index, not compound_order()
 * or buddy_order(). They have already passed free_pages_prepare().
 * No dirty merge: only the clean buddy may merge blocks after zeroing.
 */
static void my_pzone_dirty_add_locked(struct p_zone *pzone, struct page *page,
				     unsigned int order, int mt)
{
	struct free_area *area = &pzone->p_dirty_area[order];

	VM_BUG_ON_PAGE(PageBuddy(page), page);
	VM_BUG_ON_PAGE(page_to_pfn(page) & ((1UL << order) - 1), page);
	VM_BUG_ON_PAGE(my_owner_cpu_for_pfn(pzone->p_original_zone,
			page_to_pfn(page) + (1UL << order) - 1) != pzone->cpu, page);
	set_pcppage_migratetype(page, mt);
	list_add_tail(&page->buddy_list, &area->free_list[mt]);
	area->nr_free++;
	WRITE_ONCE(pzone->p_nr_dirty_pages,
		   pzone->p_nr_dirty_pages + (1UL << order));
	WRITE_ONCE(pzone->p_dirty_orders, pzone->p_dirty_orders | BIT(order));
}

static void my_pzone_dirty_del_locked(struct p_zone *pzone, struct page *page,
				     unsigned int order)
{
	struct free_area *area = &pzone->p_dirty_area[order];

	list_del_init(&page->buddy_list);
	area->nr_free--;
	WRITE_ONCE(pzone->p_nr_dirty_pages,
		   pzone->p_nr_dirty_pages - (1UL << order));
	if (!area->nr_free)
		WRITE_ONCE(pzone->p_dirty_orders,
			   pzone->p_dirty_orders & ~BIT(order));
}

/* One batch contains blocks of one order. Prefer larger dirty blocks so
 * returning a THP need not wait behind a long stream of order-0 frees.
 * The budget is base pages; at least one block is allowed for every order.
 * The batch stays private until all zeroing and the CPU-local fence finish.
 */
static unsigned int my_pzone_zero_dirty_batch(struct p_zone *pzone)
{
	struct zone *zone = pzone->p_original_zone;
	LIST_HEAD(batch);
	struct page *page;
	unsigned long flags;
	unsigned int nr = 0, blocks, block_pages, limit;
	int order, mt;

	spin_lock_irqsave(&pzone->p_dirty_lock, flags);
	if (!pzone->p_dirty_orders) {
		spin_unlock_irqrestore(&pzone->p_dirty_lock, flags);
		return 0;
	}
	order = __fls(pzone->p_dirty_orders);
	block_pages = 1U << order;
	limit = max_t(unsigned int, 1, MY_DIRTY_ZERO_BATCH >> order);
	while (nr < limit && pzone->p_dirty_area[order].nr_free) {
		bool progressed = false;

		for (mt = 0; mt < MIGRATE_PCPTYPES && nr < limit; mt++) {
			struct list_head *list =
				&pzone->p_dirty_area[order].free_list[mt];

			if (list_empty(list))
				continue;
			page = list_first_entry(list, struct page, buddy_list);
			my_pzone_dirty_del_locked(pzone, page, order);
			list_add_tail(&page->buddy_list, &batch);
			nr++;
			progressed = true;
		}
		if (!progressed)
			break;
	}
	atomic_long_add((long)nr * block_pages, &pzone->p_nr_zeroing_pages);
	spin_unlock_irqrestore(&pzone->p_dirty_lock, flags);

	if (!nr)
		return 0;

	if (block_pages <= MY_DIRTY_ZERO_BATCH) {
		/* Preserve batched fencing on the common order-0 path. */
		pcpu_task_pin();
		list_for_each_entry(page, &batch, buddy_list)
			my_kernel_init_pages(page, block_pages);
		asm volatile("sfence" ::: "memory");
		pcpu_task_unpin();
	} else {
		/* Bound the pin duration; do not publish partial blocks. */
		list_for_each_entry(page, &batch, buddy_list) {
			unsigned int offset;

			for (offset = 0; offset < block_pages;
			     offset += MY_DIRTY_ZERO_BATCH) {
				unsigned int chunk = min_t(unsigned int,
					block_pages - offset, MY_DIRTY_ZERO_BATCH);
				pcpu_task_pin();
				my_kernel_init_pages(page + offset, chunk);
				asm volatile("sfence" ::: "memory");
				pcpu_task_unpin();
				cond_resched();
			}
		}
	}

	limit = max_t(unsigned int, 1, MY_DIRTY_PUBLISH_BATCH >> order);
	while (!list_empty(&batch)) {
		spin_lock_irqsave(&pzone->p_free_lock, flags);
		for (blocks = 0; blocks < limit && !list_empty(&batch); blocks++) {
			int type;

			page = list_first_entry(&batch, struct page, buddy_list);
			type = get_pcppage_migratetype(page);
			list_del_init(&page->buddy_list);
			{
				int current_type = get_pageblock_migratetype(page);

				if (unlikely(current_type >= MIGRATE_PCPTYPES ||
					     has_isolate_pageblock(zone)))
					type = current_type;
			}
			my_pzone_free_one_page_locked(page, page_to_pfn(page),
					zone, pzone, pzone->cpu, order,
					type, FPI_NONE);
			this_cpu_sub(modbuddy_pending_zero_pages, block_pages);
			atomic_long_sub(block_pages, &pzone->p_nr_zeroing_pages);
		}
		spin_unlock_irqrestore(&pzone->p_free_lock, flags);
	}
	return nr * block_pages;
}

/* A wake-up asks this CPU to refill only the requested zone(s). */
static int my_pzone_refill_threadfn(void *data)
{
	struct my_refill_cpu *refill = data;
	struct zone *zone;

	while (!kthread_should_stop()) {
		unsigned long requested;

		wait_event_idle(refill->wait,
				kthread_should_stop() ||
				atomic_long_read(&refill->pending_zones));

		/* Atomically consume wake requests; concurrent requests are saved. */
		requested = atomic_long_xchg(&refill->pending_zones, 0);

		for_each_populated_zone(zone) {
			struct p_zone __percpu *pzones;
			struct p_zone *pzone;
			unsigned long orders;
			unsigned int target;

			if (zone_to_nid(zone) != refill->nid ||
					!(requested & BIT(zone_idx(zone))))
				continue;

			pzones = READ_ONCE(zone->pzones);
			if (unlikely(!pzones))
				continue;
			pzone = per_cpu_ptr(pzones, refill->cpu);
			orders = atomic_long_xchg(&refill->pending_orders[zone_idx(zone)], 0);
			target = orders ? __fls(orders) : 0;

			/*
			 * A refill triggered by a local allocation miss must run at
			 * least one batch even if aggregate local clean pages are HIGH:
			 * they may be the wrong migratetype/order for this request.
			 * Continue until HIGH and the requested order are satisfied,
			 * or the dirty queues are exhausted.
			 */
			do {
				if (!my_pzone_zero_dirty_batch(pzone))
					break;
				cond_resched();
			} while (!kthread_should_stop() &&
                                 (READ_ONCE(pzone->p_nr_free_pages) < my_clean_refill_high(zone) ||
                                  (orders && !my_pzone_clean_has_order(pzone, target, 0))));
		}
	}

	return 0;
}

/* Called before any pzone becomes active. */
static int my_start_refill_threads(void)
{
	int cpu;

	for_each_online_cpu(cpu) {
		struct my_refill_cpu *refill = &my_refill_cpus[cpu];
		struct task_struct *task;
		int z;

		init_waitqueue_head(&refill->wait);
		atomic_long_set(&refill->pending_zones, 0);
		for (z = 0; z < MAX_NR_ZONES; z++)
			atomic_long_set(&refill->pending_orders[z], 0);
		refill->cpu = cpu;
		refill->nid = cpu_to_node(cpu);

		task = kthread_create(my_pzone_refill_threadfn, refill,
				"pzone_zero/%d", cpu);
		if (IS_ERR(task)) {
			pr_err("pzone: kthread_create failed cpu=%d err=%ld\n",
					cpu, PTR_ERR(task));
			return PTR_ERR(task);
		}
		kthread_bind(task, cpu);
		refill->task = task;
		wake_up_process(task);
	}

	WRITE_ONCE(my_is_use_dirty_area, true);
	return 0;
}

static void my_stop_refill_threads(void)
{
	int cpu;
	struct zone *zone;

	WRITE_ONCE(my_is_use_dirty_area, false);

	/* Wait for free-side critical sections that saw stopping == false. */
	for_each_populated_zone(zone) {
		struct p_zone __percpu *pzones = READ_ONCE(zone->pzones);
		int nid = zone_to_nid(zone);
		int step;

		if (!pzones)
			continue;
		for (step = 0; step < MY_CPUS_PER_NODE; step++) {
			struct p_zone *pzone = per_cpu_ptr(pzones,
					my_pzone_node_first_cpu(nid) + step);
			unsigned long flags;

			spin_lock_irqsave(&pzone->p_dirty_lock, flags);
			spin_unlock_irqrestore(&pzone->p_dirty_lock, flags);
		}
	}

	for_each_online_cpu(cpu) {
		struct my_refill_cpu *refill = &my_refill_cpus[cpu];

		if (!refill->task)
			continue;
		kthread_stop(refill->task);
		refill->task = NULL;
	}
}

static int my_validate_fixed_topology(void)
{
	int cpu;
	int online_cpus = 0;

	BUILD_BUG_ON(MY_OWNER_BITS != 9);

	for_each_online_cpu(cpu) {
		int expected_nid;

		if (cpu < 0 || cpu >= MY_TOTAL_CPUS) {
			pr_err("pzone: unexpected online cpu=%d\n", cpu);
			return -EINVAL;
		}

		expected_nid = cpu / MY_CPUS_PER_NODE;
		if (cpu_to_node(cpu) != expected_nid) {
			pr_err("pzone: fixed topology mismatch cpu=%d node=%d expected=%d\n",
					cpu, cpu_to_node(cpu), expected_nid);
			return -EINVAL;
		}
		online_cpus++;
	}

	if (online_cpus != MY_TOTAL_CPUS) {
		pr_err("pzone: online cpus=%d, expected=%u\n",
				online_cpus, MY_TOTAL_CPUS);
		return -EINVAL;
	}

	return 0;
}

/* Count valid pages in PFN order; change owner only at buddy boundaries. */
//static unsigned long my_assign_zone_owner_pages(struct zone *zone,
//        u8 *owner_slots, unsigned long pages_per_cpu)
//{
//    const unsigned long start = zone->zone_start_pfn;
//    const unsigned long end = start + zone->spanned_pages;
//    const unsigned long first_pfn_range = start >> MAX_ORDER;
//    unsigned long pfn, valid_pages = 0;
//
//    unsigned long prev_valid_pfn = 0;
//    unsigned long max_invalid_start = 0;
//    unsigned long max_invalid_len = 0;
//    bool has_prev_valid = false;
//
//    printk("[%s] pages_per_cpu=%lu, start=%lu, end=%lu, first_pfn_range=%lu\n",
//            __func__, pages_per_cpu, start, end, first_pfn_range);
//
//    for (pfn = start; pfn < end; pfn++) {
//        struct page *page;
//
//        if (pfn == start || IS_ALIGNED(pfn, 1UL << MAX_ORDER)) {
//            unsigned long slot = min_t(unsigned long,
//                    valid_pages / pages_per_cpu,
//                    MY_CPUS_PER_NODE - 1);
//
//            owner_slots[(pfn >> MAX_ORDER) - first_pfn_range] = slot;
//        }
//
//        page = pfn_to_online_page(pfn);
//
//        if (page && !PageReserved(page) && page_zone(page) == zone) {
//            if (has_prev_valid) {
//                unsigned long invalid_len = pfn - prev_valid_pfn - 1;
//
//                if (invalid_len > max_invalid_len) {
//                    max_invalid_len = invalid_len;
//                    max_invalid_start = prev_valid_pfn + 1;
//                }
//            }
//
//            prev_valid_pfn = pfn;
//            has_prev_valid = true;
//            valid_pages++;
//        }
//    }
//
//    if (max_invalid_len) {
//        pr_info("[%s] node=%d zone=%s "
//                "max_invalid_start=%lu max_invalid_end=%lu "
//                "max_invalid_len=%lu pages\n",
//                __func__, zone_to_nid(zone), zone->name,
//                max_invalid_start,
//                max_invalid_start + max_invalid_len - 1,
//                max_invalid_len);
//    } else {
//        pr_info("[%s] node=%d zone=%s "
//                "no invalid gap between valid pages\n",
//                __func__, zone_to_nid(zone), zone->name);
//    }
//
//    return valid_pages;
//}

/* Count valid pages in PFN order; change owner at PFN range boundaries. */
static unsigned long my_assign_zone_owner_pages(struct zone *zone,
		u8 *owner_slots, unsigned long pages_per_cpu)
{
	const unsigned long start = zone->zone_start_pfn;
	const unsigned long end = start + zone->spanned_pages;
	const unsigned long first_pfn_range = start >> MAX_ORDER;
	unsigned long pfn, valid_pages = 0;
	printk("[%s] pages_per_cpu=%lu, start=%lu, end=%lu, first_pfn_range=%lu\n", __func__,
			pages_per_cpu, start, end, first_pfn_range);

	for (pfn = start; pfn < end; pfn++) {
		struct page *page;

		if (pfn == start || IS_ALIGNED(pfn, 1UL << MAX_ORDER)) {
			unsigned long slot;

			slot = ((pfn >> MAX_ORDER) - first_pfn_range) %
				MY_CPUS_PER_NODE;

			if (zone->zone_start_pfn == 1)
			printk("[%s] slot=%lu, valid_pages/pages_per_cpu=%lu, MY_CPUS_PER_NODE-1=%lu\n",
					__func__, slot, valid_pages/pages_per_cpu, MY_CPUS_PER_NODE-1);

			owner_slots[(pfn >> MAX_ORDER) - first_pfn_range] = slot;
			if (zone->zone_start_pfn == 1)
			printk("[%s] index=%d\n", __func__, (pfn >> MAX_ORDER) - first_pfn_range);
		}

		page = pfn_to_online_page(pfn);
		if (page && !PageReserved(page) && page_zone(page) == zone)
			valid_pages++;
	}
	printk("[%s] valid_page=%lu\n", __func__, valid_pages);

	return valid_pages;
}

/* All lookup bounds are already available in struct zone. */
static int my_build_zone_owner_map(struct zone *zone)
{
	const int nid = zone_to_nid(zone);
	const unsigned long start = zone->zone_start_pfn;
	const unsigned long managed_pages = zone_managed_pages(zone);
	u8 **map = &my_zone_owner_slots[nid][zone_idx(zone)];
	unsigned long nr_pfn_ranges, valid_pages;
	u8 *owner_slots;

	printk("[%s]: start - nid=%d, start=%lu, managed_pages=%lu\n", __func__, nid, start, managed_pages);

	if (WARN_ON_ONCE(!zone->spanned_pages || !managed_pages ||
			READ_ONCE(*map)))
		return -EINVAL;

	nr_pfn_ranges = ((start + zone->spanned_pages - 1) >> MAX_ORDER) -
			(start >> MAX_ORDER) + 1;
	printk("[%s] nr_pfn_ranges=%lu, spanned_pages=%lu, MAX_ORDER=%d\n", __func__,
			nr_pfn_ranges, zone->spanned_pages, MAX_ORDER);
	owner_slots = kvcalloc(nr_pfn_ranges, sizeof(*owner_slots), GFP_KERNEL);
	if (!owner_slots)
		return -ENOMEM;

	valid_pages = my_assign_zone_owner_pages(zone, owner_slots,
			DIV_ROUND_UP(managed_pages, MY_CPUS_PER_NODE));
	if (!valid_pages) {
		pr_err("pzone: no usable pages in node=%d zone=%s\n",
				nid, zone->name);
		kvfree(owner_slots);
		return -EINVAL;
	}

	WRITE_ONCE(*map, owner_slots);
	pr_info("pzone: node=%d zone=%s owner_pages=%lu managed_pages=%lu\n",
			nid, zone->name, valid_pages, managed_pages);
	return 0;
}

static void my_destroy_zone_owner_map(struct zone *zone)
{
	u8 **map = &my_zone_owner_slots[zone_to_nid(zone)][zone_idx(zone)];
	u8 *owner_slots = READ_ONCE(*map);

	WRITE_ONCE(*map, NULL);
	kvfree(owner_slots);
}

static int my_allocate_one_zone_pzones(struct zone *zone)
{
	printk("[%s]: start\n", __func__);
	struct p_zone __percpu *pzones;
	int nid = zone_to_nid(zone);
	int cpu;
	int ret;

	if (!my_pzone_valid_nid(nid)) {
		pr_err("pzone: unsupported populated node %d\n", nid);
		return -EINVAL;
	}

	if (READ_ONCE(zone->pzones)) {
		pr_err("pzone: zone %s already has pzones\n", zone->name);
		return -EBUSY;
	}

	/*
	 * The hooks are already connected, but this zone is still inactive.
	 * Therefore drain_all_pages(zone) uses the stock global buddy path.
	 */
	//drain_all_pages(zone);

	pzones = alloc_percpu(struct p_zone);
	if (!pzones)
		return -ENOMEM;

	for_each_online_cpu(cpu) {
		struct p_zone *pzone;

		if (cpu_to_node(cpu) != nid)
			continue;

		pzone = per_cpu_ptr(pzones, cpu);
		my_pzone_init_one(pzone, cpu);
		pzone->p_original_zone = zone;
	}

	/* Build the immutable PFN-to-CPU map before this zone becomes active. */
	ret = my_build_zone_owner_map(zone);
	if (ret) {
		free_percpu(pzones);
		return ret;
	}

	WRITE_ONCE(zone->pzone_active, false);
	WRITE_ONCE(zone->pzones, pzones);
	return 0;
}

	static unsigned long
my_debug_count_global_free_blocks(struct free_area *area)
{
	unsigned long blocks = 0;
	struct page *page;
	int mt;

	for (mt = 0; mt < MIGRATE_TYPES; mt++) {
		list_for_each_entry(page, &area->free_list[mt], buddy_list)
			blocks++;
	}

	return blocks;
}

static void my_move_zone_to_pzones(struct zone *zone)
{
	struct p_zone __percpu *pzones;
	unsigned long zone_flags;
	unsigned long moved_pages = 0;
	int order;
	int mt;
	int nid = zone_to_nid(zone);

	pzones = READ_ONCE(zone->pzones);
	VM_BUG_ON(!pzones);

	zone_pcp_disable(zone);

	spin_lock_irqsave(&zone->lock, zone_flags);

	for (order = 0; order <= MAX_ORDER; order++) {
		struct free_area *global_area = &zone->free_area[order];
		unsigned long debug_recorded_blocks;
		unsigned long debug_actual_blocks;

		//        debug_recorded_blocks = global_area->nr_free;
		//        debug_actual_blocks =
		//            my_debug_count_global_free_blocks(global_area);
		//
		//        if (debug_recorded_blocks != debug_actual_blocks) {
		//            pr_err("pzone-debug: BEFORE MOVE node=%d zone=%s "
		//                   "order=%d nr_free=%lu actual_list_blocks=%lu "
		//                   "difference=%ld\n",
		//                   nid, zone->name, order,
		//                   debug_recorded_blocks, debug_actual_blocks,
		//                   (long)debug_actual_blocks -
		//                   (long)debug_recorded_blocks);
		//        }

		for (mt = 0; mt < MIGRATE_TYPES; mt++) {
			struct page *page;
			struct page *next;

			list_for_each_entry_safe(page, next,
					&global_area->free_list[mt],
					buddy_list) {
				unsigned int owner_cpu;
				struct p_zone *pzone;

				VM_BUG_ON_PAGE(page_zone(page) != zone, page);
				VM_BUG_ON_PAGE(page_to_nid(page) != nid, page);
				VM_BUG_ON_PAGE(buddy_order(page) != order, page);

				owner_cpu = my_owner_cpu_for_pfn(zone, page_to_pfn(page));

				/* All PFNs in this buddy block must share one home CPU. */
				VM_BUG_ON_PAGE(
						my_owner_cpu_for_pfn(
							zone, page_to_pfn(page) + (1UL << order) - 1) !=
						owner_cpu, page);
				VM_BUG_ON(!my_pzone_cpu_belongs_to_node(owner_cpu, nid));

				pzone = per_cpu_ptr(pzones, owner_cpu);

				/*
				 * Zero every page frame in this free buddy block before
				 * publishing the block in the target pzone.  zone->lock
				 * protects it from concurrent global buddy allocation.
				 * There is deliberately no SFENCE inside this loop.
				 */
				my_kernel_init_pages(page, 1U << order);

				spin_lock(&pzone->p_free_lock);

				list_del(&page->buddy_list);
				global_area->nr_free--;

				my_set_order_owner_cpu(page, order, owner_cpu);

				my_pzone_add_locked(pzone, page, order, mt, true);

				spin_unlock(&pzone->p_free_lock);

				moved_pages += 1UL << order;
			}
		}
	}

	/*
	 * spin_lock_irqsave() has kept this work on a single CPU and
	 * prevented global buddy reuse throughout the transfer.  Ensure
	 * every CLZERO is ordered before making the pzones active.
	 * Exactly one SFENCE per zone, after all its free blocks are zeroed.
	 */
	asm volatile("sfence" ::: "memory");
	my_zone_pzone_set_active(zone);

	spin_unlock_irqrestore(&zone->lock, zone_flags);

	zone_pcp_enable(zone);

	pr_info("pzone: node=%d zone=%s prezeroed=%lu pages active=1\n",
			nid, zone->name, moved_pages);
}

static void my_debug_check_global_free_area(void)
{
	struct zone *zone;

	for_each_populated_zone(zone) {
		unsigned long flags;
		unsigned long total_pages = 0;
		unsigned long total_blocks = 0;
		int order;

		spin_lock_irqsave(&zone->lock, flags);

		for (order = 0; order <= MAX_ORDER; order++) {
			struct free_area *area = &zone->free_area[order];
			unsigned long blocks = area->nr_free;

			if (!blocks)
				continue;

			total_blocks += blocks;
			total_pages += blocks << order;

			pr_warn("pzone-debug: node=%d zone=%s "
					"global order=%d blocks=%lu pages=%lu\n",
					zone_to_nid(zone), zone->name, order,
					blocks, blocks << order);
		}

		spin_unlock_irqrestore(&zone->lock, flags);

		if (total_pages) {
			pr_warn("pzone-debug: node=%d zone=%s "
					"GLOBAL PAGES REMAIN blocks=%lu pages=%lu\n",
					zone_to_nid(zone), zone->name,
					total_blocks, total_pages);
		} else {
			pr_info("pzone-debug: node=%d zone=%s "
					"global free_area empty\n",
					zone_to_nid(zone), zone->name);
		}
	}
}

void my_pzone_exit(void);
void my_pzone_stop_dirty(void);

int my_pzone_init(void)
{
	printk("[%s]: start\n", __func__);
	struct zone *zone;
	int ret = 0;

	//    ret = my_validate_fixed_topology();
	//    if (ret)
	//        return ret;

	ret = my_start_refill_threads();
	if (ret) {
		my_stop_refill_threads();
		return ret;
	}

	for_each_populated_zone(zone) {
		ret = my_allocate_one_zone_pzones(zone);
		if (ret)
			goto out_rollback;

		my_move_zone_to_pzones(zone);
	}

//	for_each_populated_zone(zone) {
//		struct p_zone __percpu *pzones;
//		struct p_zone *pzone;
//		int nid = zone_to_nid(zone);
//		int cpu;
//
//		pzones = READ_ONCE(zone->pzones);
//
//		if (!pzones)
//			continue;
//
//		for_each_online_cpu(cpu) {
//			if (!my_pzone_cpu_belongs_to_node(cpu, nid))
//				continue;
//
//			pzone = per_cpu_ptr(pzones, cpu);
//
//			pr_info("pzone-init: node=%d zone=%s cpu=%d clean=%lu dirty=%lu\n",
//					nid, zone->name, cpu,
//					READ_ONCE(pzone->p_nr_free_pages),
//					READ_ONCE(pzone->p_nr_dirty_pages));
//		}
//	}

	//my_debug_check_global_free_area();
	printk("[%s]: end\n", __func__);
	return ret;

out_rollback:
	/* An active zone may already have queued dirty frees. Drain them. */
	my_pzone_stop_dirty();
	my_pzone_exit();
	return ret;
}

	static unsigned long
my_move_one_pzone_to_global_locked(struct zone *zone,
		struct p_zone __percpu *pzones,
		int cpu)
{
	struct p_zone *pzone = per_cpu_ptr(pzones, cpu);
	unsigned long moved_pages = 0;
	unsigned long pzone_flags;
	int order;
	int mt;
	int nid = zone_to_nid(zone);

	/* Dirty enqueues and workers must have stopped before restoration. */
	spin_lock_irqsave(&pzone->p_dirty_lock, pzone_flags);
	WARN_ON_ONCE(pzone->p_nr_dirty_pages != 0);
	WARN_ON_ONCE(pzone->p_dirty_orders != 0);
	WARN_ON_ONCE(atomic_long_read(&pzone->p_nr_zeroing_pages) != 0);
	for (order = 0; order <= MAX_ORDER; order++) {
		WARN_ON_ONCE(pzone->p_dirty_area[order].nr_free);
		for (mt = 0; mt < MIGRATE_TYPES; mt++)
			WARN_ON_ONCE(!list_empty(&pzone->p_dirty_area[order].free_list[mt]));
	}
	spin_unlock_irqrestore(&pzone->p_dirty_lock, pzone_flags);

	spin_lock_irqsave(&pzone->p_free_lock, pzone_flags);

	for (order = 0; order <= MAX_ORDER; order++) {
		struct free_area *global_area = &zone->free_area[order];
		struct free_area *pzone_area = &pzone->p_free_area[order];

		for (mt = 0; mt < MIGRATE_TYPES; mt++) {
			struct list_head *src = &pzone_area->free_list[mt];
			struct list_head *dst = &global_area->free_list[mt];
			struct page *page;
			unsigned long nr_blocks = 0;

			if (list_empty(src))
				continue;

			list_for_each_entry(page, src, buddy_list) {
				VM_BUG_ON_PAGE(page_zone(page) != zone, page);
				VM_BUG_ON_PAGE(page_to_nid(page) != nid, page);
				VM_BUG_ON_PAGE(buddy_order(page) != order, page);
				VM_BUG_ON_PAGE(my_page_owner_cpu(page) != cpu, page);
				my_clear_page_owner_cpu(page);
				nr_blocks++;
			}

			list_splice_tail_init(src, dst);
			global_area->nr_free += nr_blocks;
			VM_BUG_ON(pzone_area->nr_free < nr_blocks);
			pzone_area->nr_free -= nr_blocks;
			moved_pages += nr_blocks << order;
		}
	}

	for (order = 0; order <= MAX_ORDER; order++)
		VM_WARN_ON_ONCE(pzone->p_free_area[order].nr_free != 0);
	VM_WARN_ON_ONCE(pzone->p_nr_free_pages != moved_pages);
	WRITE_ONCE(pzone->p_nr_free_pages, 0);
	spin_unlock_irqrestore(&pzone->p_free_lock, pzone_flags);

	return moved_pages;
}

static unsigned long my_move_zone_to_global(struct zone *zone)
{
	struct p_zone __percpu *pzones;
	int nid = zone_to_nid(zone);
	unsigned long zone_flags;
	unsigned long moved_pages = 0;
	int cpu;

	pzones = READ_ONCE(zone->pzones);
	if (!pzones)
		return 0;

	/* As on initialization, drain all PCP lists before switching buddies. */
	zone_pcp_disable(zone);
	spin_lock_irqsave(&zone->lock, zone_flags);

	/* New rmqueue/drain calls for this zone use the global buddy path. */
	my_zone_pzone_set_inactive(zone);

	for_each_online_cpu(cpu) {
		if (!my_pzone_cpu_belongs_to_node(cpu, nid))
			continue;

		moved_pages +=
			my_move_one_pzone_to_global_locked(zone, pzones, cpu);
	}

	WRITE_ONCE(zone->pzones, NULL);
	spin_unlock_irqrestore(&zone->lock, zone_flags);

	free_percpu(pzones);
	zone_pcp_enable(zone);

	pr_info("pzone: node=%d zone=%s restored=%lu pages active=0\n",
			nid, zone->name, moved_pages);
	return moved_pages;
}

void my_pzone_exit(void)
{
	struct zone *zone;
	unsigned long total_pages = 0;

	for_each_populated_zone(zone) {
		total_pages += my_move_zone_to_global(zone);
		/* No pzone may use this immutable map after zone restoration. */
		my_destroy_zone_owner_map(zone);
	}

	pr_info("pzone: teardown complete, restored=%lu pages\n",
			total_pages);
}

/*
 * Called before my_pzone_exit().  Stop accepting new dirty pages,
 * synchronize with in-flight free enqueues, stop all pinned kthreads,
 * and synchronously clean any dirty pages still queued in every pzone.
 */
unsigned long modbuddy_pending_zero_total(void);

void my_pzone_stop_dirty(void)
{
	struct zone *zone;


	/* No kthread may still be processing a batch when the drain begins. */
	my_stop_refill_threads();

	for_each_populated_zone(zone) {
		struct p_zone __percpu *pzones = READ_ONCE(zone->pzones);
		u64 background = 0, foreground = 0, worker_runs = 0;
		u64 background_before_drain = 0;
		unsigned long queued_before_drain = 0;
		int nid = zone_to_nid(zone);
		int step;

		if (!pzones)
			continue;
		for (step = 0; step < MY_CPUS_PER_NODE; step++) {
			struct p_zone *pzone = per_cpu_ptr(pzones,
					my_pzone_node_first_cpu(nid) + step);

			queued_before_drain += READ_ONCE(pzone->p_nr_dirty_pages);
			//            background_before_drain +=
			//                atomic64_read(&pzone->p_background_zeroed);
		}
		for (step = 0; step < MY_CPUS_PER_NODE; step++) {
			struct p_zone *pzone = per_cpu_ptr(pzones,
					my_pzone_node_first_cpu(nid) + step);

			while (my_pzone_zero_dirty_batch(pzone))
				cond_resched();
			/* A direct fallback may have detached a block before stop. */
			while (atomic_long_read(&pzone->p_nr_zeroing_pages))
				cond_resched();
			VM_WARN_ON_ONCE(pzone->p_nr_dirty_pages != 0);

			//            background += atomic64_read(&pzone->p_background_zeroed);
			//            foreground += atomic64_read(&pzone->p_foreground_zeroed);
			//            worker_runs += atomic64_read(&pzone->p_worker_runs);
		}
		pr_info("pzone: zone=%s node=%d "
				"worker_runs=%llu queued_before_drain=%lu "
				"background_before_drain=%llu background_total=%llu "
				"foreground_zeroed=%llu clean_pages_after_drain=%ld\n",
				zone->name, nid,
				(unsigned long long)worker_runs,
				queued_before_drain,
				(unsigned long long)background_before_drain,
				(unsigned long long)background,
				(unsigned long long)foreground,
				zone_page_state(zone, NR_FREE_PAGES));
	}

	WARN_ON_ONCE(modbuddy_pending_zero_total() != 0);
}
KTDEF(spinlock__remote_zone);
static int my_rmqueue_bulk_mode(struct zone *zone, unsigned int order,
		unsigned long count, struct list_head *list,
		int migratetype, unsigned int alloc_flags, bool local_only)
{
	ktime_t stopwatch[2];
	struct p_zone __percpu *pzones = my_zone_pzones(zone);
	int nid = zone_to_nid(zone);
	int first_cpu, last_cpu, cpu;
	int scanned = 0, allocated = 0;
	int cma_allocated = 0;

	if (unlikely(!pzones) ||
	    (local_only && cpu_to_node(raw_smp_processor_id()) != nid))
		return 0;

	first_cpu = my_pzone_node_first_cpu(nid);
	last_cpu = first_cpu + MY_CPUS_PER_NODE;

	cpu = local_only ? raw_smp_processor_id() :
		my_pzone_start_cpu(nid, smp_processor_id());

	while (scanned < (local_only ? 1 : MY_CPUS_PER_NODE) && allocated < count) {
		struct p_zone *pzone = per_cpu_ptr(pzones, cpu);
		unsigned long flags;

		/* Avoid locking an empty remote pzone; one block is enough. */
		if (scanned && !my_pzone_check_free_pages(pzone, order))
			goto check_refill;

		ktget(&stopwatch[0]);
		spin_lock_irqsave(&pzone->p_free_lock, flags);
		ktget(&stopwatch[1]);
		ktput(stopwatch, spinlock__remote_zone);


		/* Another CPU may have allocated pages while we waited. */
		if (scanned && !my_pzone_check_free_pages(pzone, order))
			goto unlock;

		while (allocated < count) {
			struct page *page;

			page = my_pzone_rmqueue_locked(zone, pzone, order,
					migratetype, alloc_flags);
			if (!page)
				break;

			list_add_tail(&page->pcp_list, list);

			if (is_migrate_cma(get_pcppage_migratetype(page)))
				cma_allocated++;

			allocated++;
		}

unlock:
		spin_unlock_irqrestore(&pzone->p_free_lock, flags);

check_refill:
		/* Check remote refill even when the buddy lock was skipped. */
		my_zone_maybe_start_refill(zone, pzone, allocated < count, order);
		my_bg_compression_maybe_wake(zone, pzone);

		scanned++;

		/* A partial PCP batch is enough; don't steal from other CPUs. */
		if (allocated)
			break;

		cpu++;
		if (cpu == last_cpu)
			cpu = first_cpu;
	}

	/* This accounting does not require the pzone buddy-list lock. */
	if (cma_allocated)
		__mod_zone_page_state(zone, NR_FREE_CMA_PAGES,
				-((long)cma_allocated << order));
	__mod_zone_page_state(zone, NR_FREE_PAGES,
			-((long)allocated << order));

	return allocated;
}

/* Preserve the built-in conn_rmqueue_bulk ABI. */
int my_rmqueue_bulk(struct zone *zone, unsigned int order,
		unsigned long count, struct list_head *list,
		int migratetype, unsigned int alloc_flags)
{
	int allocated = my_rmqueue_bulk_mode(zone, order, count, list, migratetype,
				    alloc_flags, false);

	return allocated;
}

KTDEF(spinlock__remote_zone2);
static struct page *my_rmqueue_buddy(struct zone *preferred_zone,
		struct zone *zone,
		unsigned int order,
		unsigned int alloc_flags,
		int migratetype, bool local_only)
{
	ktime_t stopwatch[2];
	struct p_zone __percpu *pzones = my_zone_pzones(zone);
	int nid = zone_to_nid(zone);
	struct page *page;

	if (unlikely(!pzones) ||
	    (local_only && cpu_to_node(raw_smp_processor_id()) != nid))
		return NULL;

	do {
		int request_cpu = raw_smp_processor_id();
		int start_cpu = local_only ? request_cpu :
			my_pzone_start_cpu(nid, request_cpu);
		int step;
		bool skipped = false;
		bool retry = false;

		page = NULL;
retry_scan:
		for (step = 0; step < (local_only ? 1 : MY_CPUS_PER_NODE); step++) {
			int cpu = my_pzone_node_first_cpu(nid) +
				((start_cpu - my_pzone_node_first_cpu(nid) + step) %
				 MY_CPUS_PER_NODE);
			struct p_zone *pzone = per_cpu_ptr(pzones, cpu);
			unsigned long flags;
			int page_mt = 0;

			/* Check the free count before locking on both scans. */
			if (step && !my_pzone_check_free_pages(pzone, order)) {
				skipped = true;
				goto check_refill;
			}

			ktget(&stopwatch[0]);
			spin_lock_irqsave(&pzone->p_free_lock, flags);
			ktget(&stopwatch[1]);
			ktput(stopwatch, spinlock__remote_zone2);


			/* Recheck after locking; the unlocked count is only a hint. */
			if (step && !my_pzone_check_free_pages(pzone, order))
				goto unlock;

			if (alloc_flags & ALLOC_HIGHATOMIC)
				page = my_pzone_rmqueue_smallest_locked(zone, pzone,
						order,
						MIGRATE_HIGHATOMIC);
			if (!page)
				page = my_pzone_rmqueue_locked(zone, pzone, order,
						migratetype, alloc_flags);
			if (!page && (alloc_flags & ALLOC_OOM))
				page = my_pzone_rmqueue_smallest_locked(zone, pzone,
						order,
						MIGRATE_HIGHATOMIC);
			if (page)
				page_mt = get_pcppage_migratetype(page);
unlock:
			spin_unlock_irqrestore(&pzone->p_free_lock, flags);
			if (page)
				__mod_zone_freepage_state(zone, -(1UL << order), page_mt);

check_refill:
			/* All visited pzones, including skipped ones, can refill. */
			my_zone_maybe_start_refill(zone, pzone, !page, order);
			my_bg_compression_maybe_wake(zone, pzone);

			if (page)
				break;
		}

		/* Split/merge can transiently lower the unlocked free count. */
		if (!page && skipped && !retry) {
			retry = true;
			goto retry_scan;
		}

		if (!page)
			return NULL;
	} while (check_new_pages(page, order));

	__count_zid_vm_events(PGALLOC, page_zonenum(page), 1UL << order);
	zone_statistics(preferred_zone, zone, 1);
	return page;
}

/* Remove page from the per-cpu list, caller must protect the list */
	static inline
struct page *__my_rmqueue_pcplist(struct zone *zone, unsigned int order,
		int migratetype,
		unsigned int alloc_flags,
		struct per_cpu_pages *pcp,
		struct list_head *list, bool local_only, bool *remote_bulk_miss)
{
	struct page *page;

	do {
		if (list_empty(list)) {
			int batch = READ_ONCE(pcp->batch); //63
			int alloced;

			/*
			 * Scale batch relative to order if batch implies
			 * free pages can be stored on the PCP. Batch can
			 * be 1 for small zones or for boot pagesets which
			 * should never store free pages as the pages may
			 * belong to arbitrary zones.
			 */
			if (order > PAGE_ALLOC_COSTLY_ORDER)
				batch = 1; /* Do not strand a spare high-order block in PCP. */
			else if (batch > 1)
				batch = max(batch >> order, 2);
			alloced = my_rmqueue_bulk_mode(zone, order,
					batch, list,
					migratetype, alloc_flags, local_only);

			pcp->count += alloced << order;
			if (unlikely(list_empty(list))) {
				/* Distinguish a completed node-wide clean scan from
				 * PCP lock failure. Keep the local pass unchanged.
				 */
				if (!local_only && !alloced)
					*remote_bulk_miss = true;
				return NULL;
			}
		}

		page = list_first_entry(list, struct page, pcp_list);
		list_del(&page->pcp_list);
		pcp->count -= 1 << order;
	} while (check_new_pages(page, order));

	return page;
}

inline unsigned int order_to_pindex(int migratetype, int order);
inline void zone_statistics(struct zone *preferred_zone, struct zone *z,
		long nr_account);
int nr_pcp_free(struct per_cpu_pages *pcp, int high, bool free_high);

/* Lock and remove page from the per-cpu list */
static struct page *my_rmqueue_pcplist(struct zone *preferred_zone,
		struct zone *zone, unsigned int order,
		int migratetype, unsigned int alloc_flags, bool local_only,
		bool *remote_bulk_miss)
{
	struct per_cpu_pages *pcp;
	struct list_head *list;
	struct page *page;
	unsigned long __maybe_unused UP_flags;

	/* spin_trylock may fail due to a parallel drain or IRQ reentrancy. */
	pcp_trylock_prepare(UP_flags);
	pcp = pcp_spin_trylock(zone->per_cpu_pageset);
	if (!pcp) {
		pcp_trylock_finish(UP_flags);
		return NULL;
	}

	/*
	 * On allocation, reduce the number of pages that are batch freed.
	 * See nr_pcp_free() where free_factor is increased for subsequent
	 * frees.
	 */
	pcp->free_factor >>= 1;
	list = &pcp->lists[order_to_pindex(migratetype, order)];
	page = __my_rmqueue_pcplist(zone, order, migratetype, alloc_flags,
			pcp, list, local_only, remote_bulk_miss);
	pcp_spin_unlock(pcp);
	pcp_trylock_finish(UP_flags);
	if (page) {
		__count_zid_vm_events(PGALLOC, page_zonenum(page), 1 << order);
		zone_statistics(preferred_zone, zone, 1);
	}
	return page;
}

/* No suitable clean page was found in the preceding scan.
 * A local-only request searches just its own dirty queue; the normal
 * allocator fallback retains the existing node-wide dirty scan.
 */
static struct page *my_dirty_alloc_fallback(struct zone *preferred_zone,
		struct zone *zone, unsigned int order,
		int migratetype, bool local_only)
{
	struct p_zone __percpu *pzones = my_zone_pzones(zone);
	int nid = zone_to_nid(zone);
	int start_cpu, step;

	if (order > MAX_ORDER || !pzones ||
	    !READ_ONCE(my_is_use_dirty_area) || has_isolate_pageblock(zone) ||
	    migratetype < 0 || migratetype >= MIGRATE_PCPTYPES ||
	    (local_only && cpu_to_node(raw_smp_processor_id()) != nid))
		return NULL;
	start_cpu = local_only ? raw_smp_processor_id() :
		my_pzone_start_cpu(nid, raw_smp_processor_id());

	for (step = 0; step < (local_only ? 1 : MY_CPUS_PER_NODE); step++) {
		int cpu = my_pzone_node_first_cpu(nid) +
			((start_cpu - my_pzone_node_first_cpu(nid) + step) %
			 MY_CPUS_PER_NODE);
		struct p_zone *pzone = per_cpu_ptr(pzones, cpu);
		struct page *page = NULL;
		unsigned long flags;
		unsigned int o;
		int mt;

		spin_lock_irqsave(&pzone->p_dirty_lock, flags);
		if (!READ_ONCE(my_is_use_dirty_area) ||
		    !my_zone_pzone_active(zone) ||
		    READ_ONCE(zone->pzones) != pzones || has_isolate_pageblock(zone))
			goto unlock_dirty;

		/* Smallest sufficient block first, using ordinary migratetypes
		 * only. Split a larger dirty block on demand; the remainder
		 * stays dirty, with no PageBuddy or clean free accounting.
		 */
		for (o = order; o <= MAX_ORDER; o++) {
			struct free_area *area = &pzone->p_dirty_area[o];
			bool can_steal;

			if (!area->nr_free)
				continue;
			mt = migratetype;
			if (list_empty(&area->free_list[mt]))
				mt = find_suitable_fallback(area, o, migratetype,
							   false, &can_steal);
			if (mt < 0 || mt >= MIGRATE_PCPTYPES ||
			    list_empty(&area->free_list[mt]))
				continue;
			page = list_first_entry(&area->free_list[mt],
						struct page, buddy_list);
			if (unlikely(get_pageblock_migratetype(page) >= MIGRATE_PCPTYPES)) {
				page = NULL;
				continue;
			}
			my_pzone_dirty_del_locked(pzone, page, o);
			while (o > order) {
				o--;
				my_pzone_dirty_add_locked(pzone, page + (1UL << o), o, mt);
			}
			set_pcppage_migratetype(page, mt);
			atomic_long_add(1UL << order, &pzone->p_nr_zeroing_pages);
			break;
		}
unlock_dirty:
		spin_unlock_irqrestore(&pzone->p_dirty_lock, flags);
		if (!page)
			continue;

		/* No allocator lock is held; never expose a partially zeroed
		 * block. The existing non-sleeping fallback works for all orders.
		 */
		my_zero_page_block(page, order);
		pcpu_task_pin();
		this_cpu_sub(modbuddy_pending_zero_pages, 1UL << order);
		pcpu_task_unpin();
		if (unlikely(check_new_pages(page, order))) {
			atomic_long_sub(1UL << order, &pzone->p_nr_zeroing_pages);
			return NULL;
		}
		atomic_long_sub(1UL << order, &pzone->p_nr_zeroing_pages);

		__count_zid_vm_events(PGALLOC, page_zonenum(page), 1UL << order);
		zone_statistics(preferred_zone, zone, 1);
		return page;
	}
	return NULL;
}

KTDEF(rmqueue_pcplist);
KTDEF(rmqueue_buddy);
atomic_t cpu_cnt[256];
	__no_sanitize_memory
struct page *my_rmqueue(struct zone *preferred_zone,
		struct zone *zone, unsigned int order,
		gfp_t gfp_flags, unsigned int alloc_flags,
		int migratetype)
{
	ktime_t stopwatch[2];
	struct page *page;
	bool local_only = true;
	bool remote_bulk_miss = false;
	bool compression_tried = false;
	int cpu;

	alloc_flags &= ~ALLOC_NOFRAGMENT;

	/* We most definitely don't want callers attempting to
	 * allocate greater than order-1 page units with __GFP_NOFAIL.
	 */
	WARN_ON_ONCE((gfp_flags & __GFP_NOFAIL) && (order > 1));

	/* Keep one CPU throughout the local pass. */
	pcpu_task_pin();
	cpu = raw_smp_processor_id();

	/* Preserve local free capacity for compressed faults. Never compress
	 * with the PCP/preemption pin held. On a miss, use the ordinary local
	 * free lists (soft reserve), and do not repeat the same compression.
	 */
//	if (unlikely(my_direct_compression_should_refill(zone, order, gfp_flags,
//							 migratetype, cpu))) {
//		pcpu_task_unpin();
//		page = my_direct_compress_alloc(preferred_zone, zone, order,
//				gfp_flags, migratetype, cpu);
//		if (page) {
//			local_only = false; /* No local pin to release at out. */
//			goto out;
//		}
//		pcpu_task_pin();
//		compression_tried = cpu == raw_smp_processor_id();
//		cpu = raw_smp_processor_id();
//	}

retry:
	if (likely(pcp_allowed_order(order))) {
		ktget(&stopwatch[0]);
		page = my_rmqueue_pcplist(preferred_zone, zone, order,
				migratetype, alloc_flags, local_only,
				&remote_bulk_miss);
		ktget(&stopwatch[1]);
		ktput(stopwatch, rmqueue_pcplist);
		if (likely(page))
			goto out;
	}

	/* A failed node-wide PCP refill already searched the ordinary clean
	 * buddy lists. Do not repeat that scan unless the direct buddy path
	 * can use HIGHATOMIC reserves (which the PCP refill cannot use).
	 * If PCP was unavailable or its order was unsupported, still scan.
	 */
	if (!remote_bulk_miss || (alloc_flags & (ALLOC_HIGHATOMIC | ALLOC_OOM))) {
		ktget(&stopwatch[0]);
		page = my_rmqueue_buddy(preferred_zone, zone, order, alloc_flags,
				migratetype, local_only);
		ktget(&stopwatch[1]);
		ktput(stopwatch, rmqueue_buddy);
	} else {
		page = NULL;
	}

	if (unlikely(!page))
		page = my_dirty_alloc_fallback(preferred_zone, zone,
				order, migratetype, local_only);

	/* Local allocation failed: try compression without the local pin,
	 * unless this CPU already attempted the proactive batch. Retain the
	 * existing node-wide fallback exactly once.
	 */
	if (unlikely(!page && local_only)) {
		pcpu_task_unpin();
		local_only = false;
		if (!compression_tried)
			page = my_direct_compress_alloc(preferred_zone, zone,
					order, gfp_flags, migratetype, cpu);
		if (!page)
			goto retry;
	}

out:
	if (local_only)
		pcpu_task_unpin();

	/* Keep the existing diagnostic ABI; raw_smp_processor_id() avoids the
	 * debug CPU-id check in this frequently called allocation path.
	 */
	atomic_inc(&cpu_cnt[raw_smp_processor_id()]);
	/* Separate test+clear to avoid unnecessary atomics */
	if ((alloc_flags & ALLOC_KSWAPD) &&
			unlikely(test_bit(ZONE_BOOSTED_WATERMARK, &zone->flags))) {
		clear_bit(ZONE_BOOSTED_WATERMARK, &zone->flags);
		wakeup_kswapd(zone, 0, 0, zone_idx(zone));
	}

	VM_BUG_ON_PAGE(page && bad_range(zone, page), page);
	return page;
}

bool zone_allows_reclaim(struct zone *local_zone, struct zone *zone);
void prep_new_page(struct page *page, unsigned int order, gfp_t gfp_flags,
		unsigned int alloc_flags);
void reserve_highatomic_pageblock(struct page *page, struct zone *zone);
inline bool should_skip_init(gfp_t flags);
inline bool should_skip_kasan_unpoison(gfp_t flags);
void kernel_init_pages(struct page *page, int numpages);

#include <asm/cpufeature.h>
#define MY_CACHELINE_SIZE 64

static __always_inline void my_clzero(void *addr)
{
	asm volatile(
			".byte 0x0f, 0x01, 0xfc"
			:
			: "a"(addr)
			: "memory"
		    );
}

static __always_inline void my_clear_page_clzero(void *addr)
{
	if (boot_cpu_has(X86_FEATURE_CLZERO)) {
		unsigned long p = (unsigned long)addr;
		unsigned long end = p + PAGE_SIZE;

		for (; p < end; p += MY_CACHELINE_SIZE)
			my_clzero((void *)p);
	} else {
		clear_page(addr);
	}

	//asm volatile("sfence" ::: "memory");
}

KTDEF(kmap_local_page);
KTDEF(clear_page);
static inline void my_clear_highpage_kasan_tagged(struct page *page)
{
	ktime_t stopwatch[2];
	ktget(&stopwatch[0]);
	void *kaddr = kmap_local_page(page);
	ktget(&stopwatch[1]);
	ktput(stopwatch, kmap_local_page);

	ktget(&stopwatch[0]);
	//clear_page(kasan_reset_tag(kaddr));
	my_clear_page_clzero(kasan_reset_tag(kaddr));
	ktget(&stopwatch[1]);
	ktput(stopwatch, clear_page);
	kunmap_local(kaddr);
}

void my_kernel_init_pages(struct page *page, int numpages)
{
	int i;

	/* s390's use of memset() could override KASAN redzones. */
	kasan_disable_current();
	for (i = 0; i < numpages; i++)
		my_clear_highpage_kasan_tagged(page + i);
	kasan_enable_current();
}

/* CLZERO and SFENCE must execute on the same CPU. */
static void my_zero_page_block(struct page *page, unsigned int order)
{
	pcpu_task_pin();
	my_kernel_init_pages(page, 1U << order);
	asm volatile("sfence" ::: "memory");
	pcpu_task_unpin();
}

/* Called once after free_pages_prepare(), before PCP/buddy publication.
 * Normal frees of any order enter the dirty queue intact. Exceptional frees
 * retain synchronous zeroing and continue through the original free path.
 */
KTDEF(spinlock__pzone_lock_free);
KTDEF(my_zero_page_block);
bool my_defer_free_page_internal(struct page *page, unsigned int order,
		int migratetype, fpi_t fpi_flags)
{
	ktime_t stopwatch[2];
	struct zone *zone = page_zone(page);
	struct p_zone __percpu *pzones;
	struct p_zone *pzone;
	unsigned int owner_cpu;
	unsigned long flags;

	if (unlikely(!my_zone_pzone_active(zone)))
		return false;

	if (order <= MAX_ORDER && migratetype >= 0 &&
			migratetype < MIGRATE_PCPTYPES && fpi_flags == FPI_NONE &&
			!has_isolate_pageblock(zone) && !task_capc(zone)) {
		pzones = READ_ONCE(zone->pzones);
		if (likely(pzones)) {
			bool dirty_was_empty;

			owner_cpu = my_free_owner_cpu(zone, page,
					page_to_pfn(page), order);
			pzone = per_cpu_ptr(pzones, owner_cpu);

			ktget(&stopwatch[0]);
			spin_lock_irqsave(&pzone->p_dirty_lock, flags);
			ktget(&stopwatch[1]);
			if (likely(READ_ONCE(my_is_use_dirty_area) &&
						my_zone_pzone_active(zone) &&
						READ_ONCE(zone->pzones) == pzones &&
						!has_isolate_pageblock(zone))) {
				/* PageBuddy stays cleared; the dirty block is not allocatable. */
				dirty_was_empty = !pzone->p_nr_dirty_pages;
				my_pzone_dirty_add_locked(pzone, page, order, migratetype);
				/* Logical free: base pages for meminfo, not NR_FREE_PAGES. */
				this_cpu_add(modbuddy_pending_zero_pages, 1UL << order);

				spin_unlock_irqrestore(&pzone->p_dirty_lock, flags);
				ktput(stopwatch, spinlock__pzone_lock_free);

				/* A returned high-order block can satisfy a local order miss
				 * even if the aggregate clean capacity is above LOW.
				 */
				if (order && !my_pzone_clean_has_order(pzone, order, 0))
					my_zone_start_refill(zone, pzone->cpu, order, true);
				else if (unlikely(dirty_was_empty))
					my_zone_maybe_start_refill(zone, pzone, false, order);
				return true;
			}
			spin_unlock_irqrestore(&pzone->p_dirty_lock, flags);
			ktput(stopwatch, spinlock__pzone_lock_free);
		}
	}

	/* Slow, exceptional path: preserve the existing PCP/buddy handling. */
	ktget(&stopwatch[0]);
	my_zero_page_block(page, order);
	ktget(&stopwatch[1]);
	ktput(stopwatch, my_zero_page_block);
	return false;
}

KTDEF(my_defer_free_page);
bool my_defer_free_page(struct page *page, unsigned int order,
		int migratetype, fpi_t fpi_flags)
{
	bool tmp;
	ktime_t stopwatch[2];

	ktget(&stopwatch[0]);
	tmp = my_defer_free_page_internal(page, order, migratetype, fpi_flags);
	ktget(&stopwatch[1]);
	ktput(stopwatch, my_defer_free_page);
	return tmp;
}


/*
 * Adapter for the EXISTING kernel conn_defer_free_page ABI.
 *
 * In the supplied built-in page_alloc.c, free_unref_page_prepare() calls
 * this hook for high orders or special migratetypes and IGNORES the return.
 * Never transfer ownership on such calls. PCP-compatible high-order frees
 * normally go through conn_free_unref_page -> my_free_unref_page instead,
 * which honors the result of my_defer_free_page() for every order.
 *
 * The built-in free_the_page() selects __free_pages_ok() for non-PCP
 * orders. That path honors a true result, so ordinary non-PCP blocks can
 * be queued intact through this existing hook without any new symbol.
 * In the original built-in free path, order-0 normal commit/free_one_page
 * also honors the return. Exceptional types and FPI flags stay synchronous.
 */
bool my_defer_free_page_kernel(struct page *page, unsigned int order,
		int migratetype, fpi_t fpi_flags)
{
	if ((order && pcp_allowed_order(order)) ||
	    migratetype < 0 || migratetype >= MIGRATE_PCPTYPES) {
		if (my_zone_pzone_active(page_zone(page)))
			my_zero_page_block(page, order);
		return false;
	}

	return my_defer_free_page(page, order, migratetype, fpi_flags);
}

KTDEF(my_post_alloc_hook__0);
KTDEF(my_post_alloc_hook__1);
KTDEF(my_post_alloc_hook__2);
KTDEF(my_post_alloc_hook__3);
KTDEF(my_post_alloc_hook__4);
KTDEF(my_post_alloc_hook__5);
KTDEF(my_post_alloc_hook__6);
KTDEF(my_post_alloc_hook__7);
inline void my_post_alloc_hook(struct page *page, unsigned int order,
		gfp_t gfp_flags)
{
	ktime_t stopwatch[2];

	ktget(&stopwatch[0]);
	bool init = !want_init_on_free() && want_init_on_alloc(gfp_flags) &&
		!should_skip_init(gfp_flags);
	ktget(&stopwatch[1]);
	ktput(stopwatch, my_post_alloc_hook__0);
	bool zero_tags = init && (gfp_flags & __GFP_ZEROTAGS);
	int i;

	ktget(&stopwatch[0]);
	set_page_private(page, 0);
	set_page_refcounted(page);
	ktget(&stopwatch[1]);
	ktput(stopwatch, my_post_alloc_hook__1);

	ktget(&stopwatch[0]);
	arch_alloc_page(page, order);
	debug_pagealloc_map_pages(page, 1 << order);

	/*
	 * Page unpoisoning must happen before memory initialization.
	 * Otherwise, the poison pattern will be overwritten for __GFP_ZERO
	 * allocations and the page unpoisoning code will complain.
	 */
	kernel_unpoison_pages(page, 1 << order);
	ktget(&stopwatch[1]);
	ktput(stopwatch, my_post_alloc_hook__2);

	/*
	 * As memory initialization might be integrated into KASAN,
	 * KASAN unpoisoning and memory initializion code must be
	 * kept together to avoid discrepancies in behavior.
	 */

	/*
	 * If memory tags should be zeroed
	 * (which happens only when memory should be initialized as well).
	 */
	ktget(&stopwatch[0]);
	if (zero_tags) {
		/* Initialize both memory and memory tags. */
		for (i = 0; i != 1 << order; ++i)
			tag_clear_highpage(page + i);

		/* Take note that memory was initialized by the loop above. */
		init = false;
	}
	ktget(&stopwatch[1]);
	ktput(stopwatch, my_post_alloc_hook__3);

	ktget(&stopwatch[0]);
	if (!should_skip_kasan_unpoison(gfp_flags) &&
			kasan_unpoison_pages(page, order, init)) {
		/* Take note that memory was initialized by KASAN. */
		if (kasan_has_integrated_init())
			init = false;
	} else {
		/*
		 * If memory tags have not been set by KASAN, reset the page
		 * tags to ensure page_address() dereferencing does not fault.
		 */
		for (i = 0; i != 1 << order; ++i)
			page_kasan_tag_reset(page + i);
	}
	ktget(&stopwatch[1]);
	ktput(stopwatch, my_post_alloc_hook__4);
	/* If memory is still not initialized, initialize it now. */
	ktget(&stopwatch[0]);
	if (init && (!my_zone_pzone_active(page_zone(page)) ||
		     page_poisoning_enabled_static()))
		my_zero_page_block(page, order);
	ktget(&stopwatch[1]);
	ktput(stopwatch, my_post_alloc_hook__5);


	ktget(&stopwatch[0]);
	set_page_owner(page, order, gfp_flags);
	ktget(&stopwatch[1]);
	ktput(stopwatch, my_post_alloc_hook__6);

	ktget(&stopwatch[0]);
	page_table_check_alloc(page, order);
	ktget(&stopwatch[1]);
	ktput(stopwatch, my_post_alloc_hook__7);
}

void prep_compound_page(struct page *page, unsigned int order);

KTDEF(my_post_alloc_hook);
KTDEF(prep_compound_page);
KTDEF(set_page_pfmemalloc);
KTDEF(clear_page_pfmemalloc);
void my_prep_new_page(struct page *page, unsigned int order, gfp_t gfp_flags,
		unsigned int alloc_flags)
{
	ktime_t stopwatch[2];

	ktget(&stopwatch[0]);
	my_post_alloc_hook(page, order, gfp_flags);
	ktget(&stopwatch[1]);
	ktput(stopwatch, my_post_alloc_hook);

	if (order && (gfp_flags & __GFP_COMP)) {
		ktget(&stopwatch[0]);
		prep_compound_page(page, order);
		ktget(&stopwatch[1]);
		ktput(stopwatch, prep_compound_page);
	}

	/*
	 * page is set pfmemalloc when ALLOC_NO_WATERMARKS was necessary to
	 * allocate the page. The expectation is that the caller is taking
	 * steps that will free more memory. The caller should avoid the page
	 * being used for !PFMEMALLOC purposes.
	 */
	if (alloc_flags & ALLOC_NO_WATERMARKS) {
		ktget(&stopwatch[0]);
		set_page_pfmemalloc(page);
		ktget(&stopwatch[1]);
		ktput(stopwatch, set_page_pfmemalloc);
	} else {
		ktget(&stopwatch[0]);
		clear_page_pfmemalloc(page);
		ktget(&stopwatch[1]);
		ktput(stopwatch, clear_page_pfmemalloc);
	}
}

/* Pool pages are reserved only after the pzones have become active.
 * Count the fixed home PFNs using the same eligibility test as
 * my_assign_zone_owner_pages(), rather than dividing a free-page snapshot.
 * The first implementation deliberately leaves DMA and DMA32 alone.
 */
int my_pool_get_normal_pzones(struct p_zone **owners,
                              unsigned long *managed, unsigned int nr)
{
    struct zone *zone;
    struct p_zone __percpu *pzones;
    unsigned long pfn, end;
    int cpu, nid;

    if (num_online_cpus() != MY_TOTAL_CPUS)
        return -EINVAL;

    /* Assign each CPU to its local Normal zone. */
    for_each_online_cpu(cpu) {
        if (cpu >= nr || cpu >= MY_TOTAL_CPUS)
            return -EINVAL;

        nid = cpu_to_node(cpu);
        zone = &NODE_DATA(nid)->node_zones[ZONE_NORMAL];
        pzones = my_zone_pzones(zone);

        if (!pzones || !zone_managed_pages(zone))
            return -EINVAL;

        owners[cpu] = per_cpu_ptr(pzones, cpu);
    }

    /* Count owned pages across all NUMA nodes. */
    for_each_online_node(nid) {
        zone = &NODE_DATA(nid)->node_zones[ZONE_NORMAL];

        if (!zone_managed_pages(zone))
            continue;

        end = zone->zone_start_pfn + zone->spanned_pages;

        for (pfn = zone->zone_start_pfn; pfn < end; pfn++) {
            struct page *page = pfn_to_online_page(pfn);

            if (page && !PageReserved(page) &&
                page_zone(page) == zone) {

                cpu = my_owner_cpu_for_pfn(zone, pfn);

                if (cpu < 0 || cpu >= nr ||
                    !owners[cpu] || cpu_to_node(cpu) != nid)
                    return -EINVAL;

                managed[cpu]++;
            }

            if (!(pfn & 4095))
                cond_resched();
        }
    }

    return 0;
}

/* Use the immutable PFN map rather than the execution CPU or a stale tag. */
bool my_pool_page_is_local(struct p_zone *pzone, struct page *page)
{
	struct zone *zone = pzone->p_original_zone;

	return page_zone(page) == zone && my_zone_pzone_active(zone) &&
	       my_owner_cpu_for_pfn(zone, page_to_pfn(page)) == pzone->cpu;
}

/* Non-recursive, owner-only order-0 allocation for the new pools.
 * Unlike my_rmqueue(), this cannot scan another CPU, enter reclaim, or
 * request compression. Reuse normal buddy bookkeeping and prep_new_page.
 */
struct page *my_pool_alloc_local_page(struct p_zone *pzone)
{
	struct zone *zone = pzone->p_original_zone;
	struct page *page;
	unsigned long flags;
	int mt;

	if (!my_zone_pzone_active(zone))
		return NULL;

	spin_lock_irqsave(&pzone->p_free_lock, flags);
	page = my_pzone_rmqueue_locked(zone, pzone, 0, MIGRATE_UNMOVABLE, 0);
	if (page) {
		mt = get_pcppage_migratetype(page);
		__mod_zone_freepage_state(zone, -1, mt);
	}
	spin_unlock_irqrestore(&pzone->p_free_lock, flags);
	if (!page)
		return NULL;

	/* Same bad-page check and allocation preparation as the existing
	 * rmqueue path. A corrupt free page must not be republished.
	 */
	if (unlikely(check_new_pages(page, 0))) {
		printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
		return NULL;
	}
	my_prep_new_page(page, 0, GFP_KERNEL, 0);
	local_irq_save(flags);
	__count_zid_vm_events(PGALLOC, page_zonenum(page), 1);
	zone_statistics(zone, zone, 1);
	local_irq_restore(flags);
	if (unlikely(!my_pool_page_is_local(pzone, page))) {
		printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
		put_page(page);
		return NULL;
	}
	return page;
}

KTDEF(rmqueue);
KTDEF(prep_new_page);
	struct page *
my_get_page_from_freelist(gfp_t gfp_mask, unsigned int order, int alloc_flags,
		const struct alloc_context *ac)
{
	ktime_t stopwatch[2];
	struct zoneref *z;
	struct zone *zone;
	struct pglist_data *last_pgdat = NULL;
	bool last_pgdat_dirty_ok = false;
	bool no_fallback;

retry:
	/*
	 * Scan zonelist, looking for a zone with enough free.
	 * See also cpuset_node_allowed() comment in kernel/cgroup/cpuset.c.
	 */
	no_fallback = alloc_flags & ALLOC_NOFRAGMENT;
	z = ac->preferred_zoneref;
	for_next_zone_zonelist_nodemask(zone, z, ac->highest_zoneidx,
			ac->nodemask) {
		struct page *page;
		unsigned long mark;

		if (cpusets_enabled() &&
				(alloc_flags & ALLOC_CPUSET) &&
				!__cpuset_zone_allowed(zone, gfp_mask))
			continue;
		/*
		 * When allocating a page cache page for writing, we
		 * want to get it from a node that is within its dirty
		 * limit, such that no single node holds more than its
		 * proportional share of globally allowed dirty pages.
		 * The dirty limits take into account the node's
		 * lowmem reserves and high watermark so that kswapd
		 * should be able to balance it without having to
		 * write pages from its LRU list.
		 *
		 * XXX: For now, allow allocations to potentially
		 * exceed the per-node dirty limit in the slowpath
		 * (spread_dirty_pages unset) before going into reclaim,
		 * which is important when on a NUMA setup the allowed
		 * nodes are together not big enough to reach the
		 * global limit.  The proper fix for these situations
		 * will require awareness of nodes in the
		 * dirty-throttling and the flusher threads.
		 */
		if (ac->spread_dirty_pages) {
			if (last_pgdat != zone->zone_pgdat) {
				last_pgdat = zone->zone_pgdat;
				last_pgdat_dirty_ok = node_dirty_ok(zone->zone_pgdat);
			}

			if (!last_pgdat_dirty_ok)
				continue;
		}

		if (no_fallback && nr_online_nodes > 1 &&
				zone != ac->preferred_zoneref->zone) {
			int local_nid;

			/*
			 * If moving to a remote node, retry but allow
			 * fragmenting fallbacks. Locality is more important
			 * than fragmentation avoidance.
			 */
			local_nid = zone_to_nid(ac->preferred_zoneref->zone);
			if (zone_to_nid(zone) != local_nid) {
				alloc_flags &= ~ALLOC_NOFRAGMENT;
				goto retry;
			}
		}

		mark = wmark_pages(zone, alloc_flags & ALLOC_WMARK_MASK);
		if (!my_zone_watermark_fast(zone, order, mark,
					ac->highest_zoneidx, alloc_flags,
					gfp_mask)) {
			int ret;

			if (has_unaccepted_memory()) {
				if (try_to_accept_memory(zone, order))
					goto try_this_zone;
			}

#ifdef CONFIG_DEFERRED_STRUCT_PAGE_INIT
			/*
			 * Watermark failed for this zone, but see if we can
			 * grow this zone if it contains deferred pages.
			 */
			if (deferred_pages_enabled()) {
				if (_deferred_grow_zone(zone, order))
					goto try_this_zone;
			}
#endif
			/* Checked here to keep the fast path fast */
			BUILD_BUG_ON(ALLOC_NO_WATERMARKS < NR_WMARK);
			if (alloc_flags & ALLOC_NO_WATERMARKS)
				goto try_this_zone;

			if (!node_reclaim_enabled() ||
					!zone_allows_reclaim(ac->preferred_zoneref->zone, zone))
				continue;

			ret = node_reclaim(zone->zone_pgdat, gfp_mask, order);
			switch (ret) {
				case NODE_RECLAIM_NOSCAN:
					/* did not scan */
					continue;
				case NODE_RECLAIM_FULL:
					/* scanned but unreclaimable */
					continue;
				default:
					/* did we reclaim enough */
					if (my_zone_watermark_ok(zone, order, mark,
								ac->highest_zoneidx, alloc_flags,
								zone_page_state(zone, NR_FREE_PAGES)))
						goto try_this_zone;

					continue;
			}
		}

try_this_zone:
		ktget(&stopwatch[0]);
		page = my_rmqueue(ac->preferred_zoneref->zone, zone, order,
				gfp_mask, alloc_flags, ac->migratetype);
		ktget(&stopwatch[1]);
		ktput(stopwatch, rmqueue);
		if (page) {
			ktget(&stopwatch[0]);
			//prep_new_page(page, order, gfp_mask, alloc_flags);
			my_prep_new_page(page, order, gfp_mask, alloc_flags);
			ktget(&stopwatch[1]);
			ktput(stopwatch, prep_new_page);

			/*
			 * If this is a high-order atomic allocation then check
			 * if the pageblock should be reserved for the future
			 */
			if (unlikely(alloc_flags & ALLOC_HIGHATOMIC))
				reserve_highatomic_pageblock(page, zone);

			return page;
		} else {
			if (has_unaccepted_memory()) {
				if (try_to_accept_memory(zone, order))
					goto try_this_zone;
			}

#ifdef CONFIG_DEFERRED_STRUCT_PAGE_INIT
			/* Try again if zone has deferred pages */
			if (deferred_pages_enabled()) {
				if (_deferred_grow_zone(zone, order))
					goto try_this_zone;
			}
#endif
		}
	}

	/*
	 * It's possible on a UMA machine to get through all zones that are
	 * fragmented. If avoiding fragmentation, reset and try again.
	 */
	if (no_fallback) {
		alloc_flags &= ~ALLOC_NOFRAGMENT;
		goto retry;
	}

	return NULL;
}

/*
 * This is the 'heart' of the zoned buddy allocator.
 */
inline unsigned int gfp_to_alloc_flags_cma(gfp_t gfp_mask,
		unsigned int alloc_flags);

KTDEF(prepare_alloc_pages__1);
KTDEF(prepare_alloc_pages__2);
KTDEF(prepare_alloc_pages__3);
KTDEF(prepare_alloc_pages__4);
static inline bool prepare_alloc_pages(gfp_t gfp_mask, unsigned int order,
		int preferred_nid, nodemask_t *nodemask,
		struct alloc_context *ac, gfp_t *alloc_gfp,
		unsigned int *alloc_flags)
{
	ktime_t stopwatch[2];
	ktget(&stopwatch[0]);
	int pid = smp_processor_id();
	ac->highest_zoneidx = gfp_zone(gfp_mask);
	ac->zonelist = node_zonelist(preferred_nid, gfp_mask);
	ac->nodemask = nodemask;
	ac->migratetype = gfp_migratetype(gfp_mask);
	ktget(&stopwatch[1]);
	ktput(stopwatch, prepare_alloc_pages__1);

	if (cpusets_enabled()) {
		*alloc_gfp |= __GFP_HARDWALL;
		/*
		 * When we are in the interrupt context, it is irrelevant
		 * to the current task context. It means that any node ok.
		 */
		if (in_task() && !ac->nodemask)
			ac->nodemask = &cpuset_current_mems_allowed;
		else
			*alloc_flags |= ALLOC_CPUSET;
	}

	ktget(&stopwatch[0]);
	//might_alloc(gfp_mask);
	ktget(&stopwatch[1]);
	ktput(stopwatch, prepare_alloc_pages__2);

	ktget(&stopwatch[0]);
	if (should_fail_alloc_page(gfp_mask, order)) {
		ktget(&stopwatch[1]);
		ktput(stopwatch, prepare_alloc_pages__3);

		return false;
	}
	ktget(&stopwatch[1]);
	ktput(stopwatch, prepare_alloc_pages__3);

	ktget(&stopwatch[0]);
	*alloc_flags = gfp_to_alloc_flags_cma(gfp_mask, *alloc_flags);

	/* Dirty zone balancing only done in the fast path */
	ac->spread_dirty_pages = (gfp_mask & __GFP_WRITE);

	/*
	 * The preferred zone is used for statistics but crucially it is
	 * also used as the starting point for the zonelist iterator. It
	 * may get reset for allocations that ignore memory policies.
	 */
	ac->preferred_zoneref = first_zones_zonelist(ac->zonelist,
			ac->highest_zoneidx, ac->nodemask);
	ktget(&stopwatch[1]);
	ktput(stopwatch, prepare_alloc_pages__4);
	//	printk("[%s](%d) NODE_DATA(%d)->node_zones[%d].name=%s, node_id=%d, node->nr_zones=%d\n", __func__, pid,
	//			preferred_nid,
	//			ac->preferred_zoneref->zone_idx,
	//			NODE_DATA(preferred_nid)->node_zones[ac->preferred_zoneref->zone_idx].name,
	//			NODE_DATA(preferred_nid)->node_zones[ac->preferred_zoneref->zone_idx].zone_pgdat->node_id,
	//			NODE_DATA(preferred_nid)->node_zones[ac->preferred_zoneref->zone_idx].zone_pgdat->nr_zones);
	//	printk("[%s](%d) ac->preferred_zoneref->zone->name=%s, ac->preferred_zoneref->zone_idx=%d, node_id=%d, node->nr_zones=%d\n",
	//			__func__, pid, ac->preferred_zoneref->zone->name, ac->preferred_zoneref->zone_idx,
	//			ac->preferred_zoneref->zone->zone_pgdat->node_id,
	//			ac->preferred_zoneref->zone->zone_pgdat->nr_zones);
	//
	return true;
}

inline struct page *
__alloc_pages_slowpath(gfp_t gfp_mask, unsigned int order,
		struct alloc_context *ac);
inline unsigned int
alloc_flags_nofragment(struct zone *zone, gfp_t gfp_mask);

KTDEF(my_get_page_from_freelist__1);
KTDEF(__alloc_pages_slowpath);
KTDEF(__my_alloc_pages__0);
KTDEF(__my_alloc_pages__1);
KTDEF(__my_alloc_pages__2);
KTDEF(__my_alloc_pages__3);
struct page *__my_alloc_pages(gfp_t gfp, unsigned int order, int preferred_nid,
		nodemask_t *nodemask)
{
	ktime_t stopwatch[2];
	struct page *page;
	unsigned int alloc_flags = ALLOC_WMARK_LOW;
	gfp_t alloc_gfp; /* The gfp_t that was actually used for allocation */
	struct alloc_context ac = { };

	/*
	 * There are several places where we assume that the order value is sane
	 * so bail out early if the request is out of bound.
	 */
	if (WARN_ON_ONCE_GFP(order > MAX_ORDER, gfp))
		return NULL;

	gfp &= gfp_allowed_mask;
	/*
	 * Apply scoped allocation constraints. This is mainly about GFP_NOFS
	 * resp. GFP_NOIO which has to be inherited for all allocation requests
	 * from a particular context which has been marked by
	 * memalloc_no{fs,io}_{save,restore}. And PF_MEMALLOC_PIN which ensures
	 * movable zones are not used during allocation.
	 */
	ktget(&stopwatch[0]);
	gfp = current_gfp_context(gfp);
	alloc_gfp = gfp;
	ktget(&stopwatch[1]);
	ktput(stopwatch, __my_alloc_pages__0);

	ktget(&stopwatch[0]);
	if (!prepare_alloc_pages(gfp, order, preferred_nid, nodemask, &ac,
				&alloc_gfp, &alloc_flags)) {
		ktget(&stopwatch[1]);
		ktput(stopwatch, __my_alloc_pages__1);
		return NULL;
	}
	ktget(&stopwatch[1]);
	ktput(stopwatch, __my_alloc_pages__1);

	/*
	 * Forbid the first pass from falling back to types that fragment
	 * memory until all local zones are considered.
	 */
	ktget(&stopwatch[0]);
	alloc_flags |= alloc_flags_nofragment(ac.preferred_zoneref->zone, gfp);
	ktget(&stopwatch[1]);
	ktput(stopwatch, __my_alloc_pages__2);

	/* The common my_rmqueue() owns both local allocation and compression. */
	ktget(&stopwatch[0]);
	page = my_get_page_from_freelist(alloc_gfp, order, alloc_flags, &ac);
	ktget(&stopwatch[1]);
	ktput(stopwatch, my_get_page_from_freelist__1);
	if (likely(page))
		goto out;

	alloc_gfp = gfp;
	ac.spread_dirty_pages = false;

	/*
	 * Restore the original nodemask if it was potentially replaced with
	 * &cpuset_current_mems_allowed to optimize the fast-path attempt.
	 */
	ac.nodemask = nodemask;

	ktget(&stopwatch[0]);
	page = __alloc_pages_slowpath(alloc_gfp, order, &ac);
	ktget(&stopwatch[1]);
	ktput(stopwatch, __alloc_pages_slowpath);

out:
	ktget(&stopwatch[0]);
	if (memcg_kmem_online() && (gfp & __GFP_ACCOUNT) && page &&
			unlikely(__memcg_kmem_charge_page(page, gfp, order) != 0)) {
		__free_pages(page, order);
		page = NULL;
	}

	trace_mm_page_alloc(page, order, alloc_gfp, ac.migratetype);
	kmsan_alloc_page(page, order, alloc_gfp);
	ktget(&stopwatch[1]);
	ktput(stopwatch, __my_alloc_pages__3);

	return page;
}

atomic_t dbg_cnt = ATOMIC_INIT(0);

KTDEF(__my_alloc_pages);
struct folio *__my_folio_alloc(gfp_t gfp, unsigned int order, int preferred_nid,
		nodemask_t *nodemask)
{
	ktime_t stopwatch[2];
	//if ((order == 0) && (preferred_nid==0) && atomic_cmpxchg(&dbg_cnt, 0, 1) == 0)
	//	if (atomic_cmpxchg(&dbg_cnt, 0, 1) == 0)
	//		printk("[%s] order=%d, preferred_nid=%d\n", __func__, order, preferred_nid);

	ktget(&stopwatch[0]);
	struct page *page = __my_alloc_pages(gfp | __GFP_COMP, order,
			preferred_nid, nodemask);
	ktget(&stopwatch[1]);
	ktput(stopwatch, __my_alloc_pages);
	struct folio *folio = (struct folio *)page;

	if (folio && order > 1)
		folio_prep_large_rmappable(folio);
	return folio;
}


__inline bool free_pages_prepare(struct page *page,
		unsigned int order, fpi_t fpi_flags);

/* Experimental fallback: reuse frames across ordinary migratetypes.
 * Never reuse a special pageblock (CMA, HIGHATOMIC, ISOLATE, etc.).
 * Do not retag the pageblock; the existing preparation keeps its actual type.
 * Revalidate before reuse. Concurrent memory offlining is unsupported.
 */
bool my_direct_reuse_candidate(struct page *page, int migratetype)
{
	int mt = get_pfnblock_migratetype(page, page_to_pfn(page));

	return migratetype >= 0 && migratetype < MIGRATE_PCPTYPES &&
	       mt >= 0 && mt < MIGRATE_PCPTYPES && !PageHWPoison(page);
}

/* Return the same unprepared frame contract as rmqueue_buddy():
 * refcount zero, no mapping or LRU state, no new allocation preparation.
 * Clear the former user's data while the old allocation is still mapped;
 * free_pages_prepare() can poison or unmap it, so do not write afterward.
 * The upper allocator calls its normal prep_new_page() exactly once.
 */
struct page *my_prepare_direct_reuse(struct page *page)
{
	int mt;

	if (WARN_ON_ONCE(page_ref_count(page) != 0 || page_mapcount(page) ||
			 PageLRU(page) || PageLocked(page)))
		return NULL;
	my_zero_page_block(page, 0);
	if (!free_pages_prepare(page, 0, FPI_NONE))
		return NULL;
	mt = get_pfnblock_migratetype(page, page_to_pfn(page));
	set_pcppage_migratetype(page, mt);
	if (unlikely(check_new_pages(page, 0)))
		return NULL;
	return page;
}

static bool my_free_unref_page_prepare(struct page *page, unsigned long pfn,
		unsigned int order)
{
	int migratetype;

	if (!free_pages_prepare(page, order, FPI_NONE))
		return false;

	migratetype = get_pfnblock_migratetype(page, pfn);
	set_pcppage_migratetype(page, migratetype);

	return true;
}

static void my_free_one_page(struct zone *zone,
		struct page *page, unsigned long pfn,
		unsigned int order,
		int migratetype, fpi_t fpi_flags)
{

	/* The block has already passed the defer/zero hook exactly once. */
	if (unlikely(has_isolate_pageblock(zone) || is_migrate_isolate(migratetype)))
		migratetype = get_pfnblock_migratetype(page, pfn);
	__my_free_one_page(page, pfn, zone, order, migratetype, fpi_flags);
}

int nr_pcp_high(struct per_cpu_pages *pcp, struct zone *zone,
		bool free_high);

static void my_free_unref_page_commit(struct zone *zone, struct per_cpu_pages *pcp,
		struct page *page, int migratetype,
		unsigned int order)
{
	int high;
	int pindex;
	bool free_high;

	__count_vm_events(PGFREE, 1 << order);

	pindex = order_to_pindex(migratetype, order);
	list_add(&page->pcp_list, &pcp->lists[pindex]);
	pcp->count += 1 << order;

	/*
	 * As high-order pages other than THP's stored on PCP can contribute
	 * to fragmentation, limit the number stored when PCP is heavily
	 * freeing without allocation. The remainder after bulk freeing
	 * stops will be drained from vmstat refresh context.
	 */
	free_high = (pcp->free_factor && order && order <= PAGE_ALLOC_COSTLY_ORDER);

	high = nr_pcp_high(pcp, zone, free_high);
	if (pcp->count >= high) {
		my_free_pcppages_bulk(zone, nr_pcp_free(pcp, high, free_high), pcp, pindex);
	}
}

void my_free_unref_page(struct page *page, unsigned int order)
{
	unsigned long __maybe_unused UP_flags;
	struct per_cpu_pages *pcp;
	struct zone *zone;
	unsigned long pfn = page_to_pfn(page);
	int migratetype, pcpmigratetype;

	if (!my_free_unref_page_prepare(page, pfn, order))
		return;

	/*
	 * We only track unmovable, reclaimable and movable on pcp lists.
	 * Place ISOLATE pages on the isolated list because they are being
	 * offlined but treat HIGHATOMIC and CMA as movable pages so we can
	 * get those areas back if necessary. Otherwise, we may have to free
	 * excessively into the page allocator
	 */
	migratetype = pcpmigratetype = get_pcppage_migratetype(page);
	zone = page_zone(page);

	/* Every normal order goes directly to the fixed PFN owner's dirty
	 * queue. A false hook result means it did not enqueue (exceptional
	 * active frees were synchronously zeroed). Do not invoke it again.
	 */
	if (my_zone_pzone_active(zone) &&
	    my_defer_free_page(page, order, migratetype, FPI_NONE)) {
		__count_vm_events(PGFREE, 1UL << order);
		return;
	}

	if (unlikely(migratetype >= MIGRATE_PCPTYPES)) {
		if (unlikely(is_migrate_isolate(migratetype))) {
			__count_vm_events(PGFREE, 1UL << order);
			my_free_one_page(page_zone(page), page, pfn, order, migratetype, FPI_NONE);
			return;
		}
		pcpmigratetype = MIGRATE_MOVABLE;
	}

	pcp_trylock_prepare(UP_flags);
	pcp = pcp_spin_trylock(zone->per_cpu_pageset);
	if (pcp) {
		my_free_unref_page_commit(zone, pcp, page, pcpmigratetype, order);
		pcp_spin_unlock(pcp);
	} else {
		__count_vm_events(PGFREE, 1UL << order);
		my_free_one_page(zone, page, pfn, order, migratetype, FPI_NONE);
	}
	pcp_trylock_finish(UP_flags);
}

/*
 * Free a list of order-0 pages. Active zones enqueue or publish directly;
 * inactive zones retain the stock batched PCP path.
 */
void my_free_unref_page_list(struct list_head *list)
{
	LIST_HEAD(pcp_pages);
	unsigned long __maybe_unused UP_flags;
	struct page *page, *next;
	struct per_cpu_pages *pcp = NULL;
	struct zone *locked_zone = NULL;
	int batch_count = 0;
	int migratetype;

	/* Prepare each page, then enqueue normal order-0 pages without a PCP lock. */
	list_for_each_entry_safe(page, next, list, lru) {
		struct zone *zone = page_zone(page);
		unsigned long pfn = page_to_pfn(page);

		if (!my_free_unref_page_prepare(page, pfn, 0)) {
			list_del(&page->lru);
			continue;
		}

		migratetype = get_pcppage_migratetype(page);

		if (my_zone_pzone_active(zone)) {
			/* lru and buddy_list alias; detach before handing off. */
			list_del(&page->lru);
			trace_mm_page_free_batched(page);
			if (!my_defer_free_page(page, 0, migratetype, FPI_NONE))
				my_free_one_page(zone, page, pfn, 0, migratetype, FPI_NONE);
			__count_vm_events(PGFREE, 1);
			continue;
		}
		if (unlikely(is_migrate_isolate(migratetype))) {
			list_del(&page->lru);
			my_free_one_page(zone, page, pfn, 0, migratetype, FPI_NONE);
			continue;
		}

		/* Keep uncommon frees for the original batched PCP path. */
		list_move_tail(&page->lru, &pcp_pages);
	}

	/* Only exceptional or inactive-zone pages reach this loop. */
	list_for_each_entry_safe(page, next, &pcp_pages, lru) {
		struct zone *zone = page_zone(page);

		list_del(&page->lru);
		migratetype = get_pcppage_migratetype(page);

		/* Reuse the PCP lock for consecutive pages in the same zone. */
		if (zone != locked_zone || batch_count == SWAP_CLUSTER_MAX) {
			if (pcp) {
				pcp_spin_unlock(pcp);
				pcp_trylock_finish(UP_flags);
			}

			batch_count = 0;

			/* Trylock is needed for IRQ/SoftIRQ free contexts. */
			pcp_trylock_prepare(UP_flags);
			pcp = pcp_spin_trylock(zone->per_cpu_pageset);
			if (unlikely(!pcp)) {
				pcp_trylock_finish(UP_flags);
				my_free_one_page(zone, page, page_to_pfn(page),
						0, migratetype, FPI_NONE);
				locked_zone = NULL;
				continue;
			}
			locked_zone = zone;
		}

		/* Non-isolated special types use the movable PCP list. */
		if (unlikely(migratetype >= MIGRATE_PCPTYPES))
			migratetype = MIGRATE_MOVABLE;

		trace_mm_page_free_batched(page);
		my_free_unref_page_commit(zone, pcp, page, migratetype, 0);
		batch_count++;
	}

	if (pcp) {
		pcp_spin_unlock(pcp);
		pcp_trylock_finish(UP_flags);
	}
}















