/* SPDX-License-Identifier: GPL-2.0 */
/* Owner-local direct and background compression. */
#include <linux/cpu.h>
#include <linux/cache.h>
#include <linux/cpumask.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/interrupt.h>
#include <linux/kthread.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/pzone.h>
#include <linux/mm_inline.h>
#include <linux/pagemap.h>
#include <linux/sched/mm.h>
#include <linux/swap.h>
#include <linux/spinlock.h>
#include <linux/srcu.h>
#include <linux/sched.h>
#include <linux/vmstat.h>
#include <linux/wait.h>

#include "pool.h"
#include "comp_mapping.h"

/* Reuse the exported native putback/free interfaces. */
extern unsigned int move_folios_to_lru(struct lruvec *lruvec,
				       struct list_head *list);
extern void free_unref_page_list(struct list_head *list);
extern void zone_statistics(struct zone *preferred_zone, struct zone *zone,
			    long nr_account);

/* A sleepable read-side section protects the pool and the entire producer
 * transaction. Disable new producers and wait before the exit drain.
 * A per-pool producer token prevents nested compression on the pinned CPU.
 */
DEFINE_STATIC_SRCU(direct_comp_srcu);
static bool direct_comp_enabled;

/* Initialized from the pool's immutable PFN owner capacity before enabling
 * producers. Do not dereference pool storage in the allocator's fast check.
 */
static unsigned long direct_reserve_pages[MY_TOTAL_CPUS];

struct my_bg_comp_worker {
	struct task_struct *task;
	wait_queue_head_t wait;
	atomic_t pending;
	int cpu;
};

static struct my_bg_comp_worker bg_comp_workers[MY_TOTAL_CPUS];
static bool bg_comp_workers_ready;

static unsigned long my_pool_compress_background_batch(struct comp_pool *pool,
		int cpu);
static int my_bg_comp_worker_threadfn(void *data);

bool my_direct_compression_should_refill(struct zone *zone, unsigned int order,
		gfp_t gfp, int migratetype, int cpu)
{
	struct p_zone __percpu *pzones;
	struct p_zone *pzone;
	unsigned long reserve, free;

	/* The caller's pin itself can make in_atomic() true. The actual
	 * compression function checks the context again after that pin drops.
	 */
	if (order || zone_idx(zone) != ZONE_NORMAL ||
	    migratetype < 0 || migratetype >= MIGRATE_PCPTYPES ||
	    !(gfp & __GFP_DIRECT_RECLAIM) || (gfp & __GFP_NOFAIL) ||
	    !in_task() || irqs_disabled() || (current->flags & PF_MEMALLOC) ||
	    (unsigned int)cpu >= MY_TOTAL_CPUS ||
	    zone_to_nid(zone) != cpu_to_node(cpu) ||
	    !my_direct_compression_enabled())
		return false;
	reserve = READ_ONCE(direct_reserve_pages[cpu]);
	if (!reserve)
		return false;
	pzones = my_zone_pzones(zone);
	if (!pzones)
		return false;
	pzone = per_cpu_ptr(pzones, cpu);
	free = READ_ONCE(pzone->p_nr_free_pages) +
	       READ_ONCE(pzone->p_nr_dirty_pages);
	return free <= reserve;
}

bool my_direct_compression_enabled(void)
{
	return smp_load_acquire(&direct_comp_enabled);
}

void my_direct_compression_start(void)
{
	int cpu;

	for (cpu = 0; cpu < MY_TOTAL_CPUS; cpu++) {
		struct comp_pool *pool = my_pool_get(cpu);

		direct_reserve_pages[cpu] = pool ?
			DIV_ROUND_UP(pool->managed_pages * DIRECT_COMP_RESERVE_PCT, 100) : 0;
	}
	if (POOL_LIMIT && !mem_cgroup_disabled())
		smp_store_release(&direct_comp_enabled, true);
}

void my_direct_compression_stop(void)
{
	smp_store_release(&direct_comp_enabled, false);
	synchronize_srcu(&direct_comp_srcu);
}

/* Serialize runtime control writes. The getter reports the effective state,
 * not merely the last value requested by userspace.
 */
static DEFINE_MUTEX(direct_comp_control_lock);

static int compression_enabled_set(const char *val,
				   const struct kernel_param *kp)
{
	bool enable;
	int ret;

	(void)kp;
	ret = kstrtobool(val, &enable);
	if (ret)
		return ret;

	mutex_lock(&direct_comp_control_lock);
	if (enable) {
		if (!my_direct_compression_enabled()) {
			my_direct_compression_start();
			/* POOL_LIMIT=0 or disabled memcg prevents activation. */
			if (!my_direct_compression_enabled())
				ret = -EOPNOTSUPP;
		}
	} else if (my_direct_compression_enabled()) {
		my_direct_compression_stop();
	}
	mutex_unlock(&direct_comp_control_lock);
	return ret;
}

static int compression_enabled_get(char *buffer,
				   const struct kernel_param *kp)
{
	(void)kp;
	return scnprintf(buffer, PAGE_SIZE, "%u\n",
			 my_direct_compression_enabled() ? 1 : 0);
}

static const struct kernel_param_ops compression_enabled_ops = {
	.set = compression_enabled_set,
	.get = compression_enabled_get,
};
module_param_cb(compression_enabled, &compression_enabled_ops, NULL, 0644);
MODULE_PARM_DESC(compression_enabled,
		 "Enable (1) or disable (0) local direct/background compression");

/* First-pass eligibility only. Coldness is not required. This is NOT
 * proof that the data is stable. Called on a referenced, locked, isolated folio.
 * Revalidate mapping, VMA, pins and other references before PTE changes.
 */
static bool my_pool_lru_candidate(struct comp_pool *pool, struct folio *folio,
		int migratetype)
{
	if (folio_test_large(folio) || !folio_test_anon(folio) ||
	    !folio_test_swapbacked(folio) || folio_test_swapcache(folio) ||
	    folio_test_ksm(folio) ||
	    folio_test_unevictable(folio) || folio_test_mlocked(folio) ||
	    folio_test_writeback(folio) || folio_maybe_dma_pinned(folio)) {
		return false;
	}
	if (page_mapcount(&folio->page) != 1) {
		return false;
	}

	/* Compress only folios belonging to this pool's owner Pzone. */
	if (!my_pool_page_is_local(pool->owner_pzone, &folio->page) ||
	    !my_direct_reuse_candidate(&folio->page, migratetype)) {
		return false;
	}
	return true;
}

/* Module-only bounded isolation, using the original isolate_lru_folios()
 * reference/LRU protocol. Caller holds this core's lru_lock with IRQs off.
 * Unlike the reclaim scanner, count ALL visited folios against the budget
 * and never isolate a large, lower-zone or foreign-owner folio. Leave skipped
 * folios on the list; only isolated ones are moved to the private list.
 * Scan one anonymous LRU list at a time (inactive first, active fallback).
 * All isolated folios are order 0 and ZONE_NORMAL, so one native LRU size
 * update exactly matches the number removed.
 */
static unsigned long my_isolate_lru_folios_direct(struct comp_pool *pool,
		struct lruvec *lruvec, struct list_head *dst, enum lru_list lru,
		unsigned long budget, unsigned long *scanned, int migratetype)
{
	struct list_head *src = &lruvec->lists[lru];
	struct folio *folio, *prev;
	unsigned long taken = 0;

	*scanned = 0;
	list_for_each_entry_safe_reverse(folio, prev, src, lru) {
		if (*scanned >= budget)
			break;
		/* Count a large folio as a visited candidate, but never
		 * isolate it. Budget is a limit on examined folio entries.
		 */
		++*scanned;
		if (folio_test_large(folio)) {
			continue;
		}
		if (!folio_test_lru(folio)) {
			continue;
		}
		if (folio_zonenum(folio) != ZONE_NORMAL) {
			continue;
		}
		if (!my_pool_page_is_local(pool->owner_pzone, &folio->page)) {
			continue;
		}
		if (!my_direct_reuse_candidate(&folio->page, migratetype)) {
			continue;
		}
		/* Take the isolation reference before clearing PG_lru, exactly
		 * as the supplied kernel's isolate_lru_folios() does.
		 */
		if (unlikely(!folio_try_get(folio))) {
			continue;
		}
		if (!folio_test_clear_lru(folio)) {
			folio_put(folio);
			continue;
		}
		list_move_tail(&folio->lru, dst);
		taken++;
	}
	if (taken)
		update_lru_size(lruvec, lru, ZONE_NORMAL,
				-(long)taken);
	return taken;
}

/* Process the complete isolated batch, unless stopping or pool capacity
 * prevents further compression. Keep committed folios separate from
 * unsuccessful candidates. Native putback drops the isolation reference;
 * only its zero-reference output can be reused or published as free.
 */
static struct page *my_pool_compress_vec(struct comp_pool *pool,
		struct lruvec *lruvec, struct mem_cgroup *memcg, enum lru_list lru,
		unsigned long budget, unsigned long *scanned, bool *committed,
		unsigned long *nr_compressed, bool direct_reuse,
		int migratetype)
{
	LIST_HEAD(isolated);
	LIST_HEAD(compressed);
	struct folio *folio, *next;
	struct page *reuse = NULL;
	unsigned long nr_taken;
	struct pglist_data *pgdat = lruvec_pgdat(lruvec);

	*scanned = 0;
	spin_lock_irq(&lruvec->lru_lock);
	if (list_empty(&lruvec->lists[lru])) {
		spin_unlock_irq(&lruvec->lru_lock);
		return NULL;
	}
	nr_taken = my_isolate_lru_folios_direct(pool, lruvec, &isolated, lru,
					       budget, scanned, migratetype);
	__mod_node_page_state(pgdat, NR_ISOLATED_ANON, nr_taken);
	spin_unlock_irq(&lruvec->lru_lock);

	list_for_each_entry_safe(folio, next, &isolated, lru) {
		if (!my_direct_compression_enabled() || my_pool_is_full(pool))
			break;
		if (!folio_trylock(folio)) {
			continue;
		}
		if (!my_pool_lru_candidate(pool, folio, migratetype))
			goto unlock;
		/* Aggressive experiment: recency is a scan-order preference,
		 * not an eligibility test. The mapping transaction still
		 * validates the actual PTE, locks, pins and reference counts.
		 */
		if (my_comp_mapping_compress(pool, folio, memcg)) {
			list_move_tail(&folio->lru, &compressed);
			*committed = true;
			if (nr_compressed)
				(*nr_compressed)++;
		}
unlock:
		folio_unlock(folio);
		cond_resched();
	}

	spin_lock_irq(&lruvec->lru_lock);
	move_folios_to_lru(lruvec, &isolated);
	move_folios_to_lru(lruvec, &compressed);
	__mod_node_page_state(pgdat, NR_ISOLATED_ANON, -(long)nr_taken);
	spin_unlock_irq(&lruvec->lru_lock);

	/* The original isolation ref is gone. A committed folio which still
	 * had another ref was put back by move_folios_to_lru() and is NOT
	 * present here. Independently free any uncommitted folio whose last
	 * reference disappeared while it was isolated.
	 */
	if (!list_empty(&compressed)) {
		mem_cgroup_uncharge_list(&compressed);
		if (direct_reuse) {
			list_for_each_entry_safe(folio, next, &compressed, lru) {
				if (!my_direct_reuse_candidate(&folio->page, migratetype) ||
				    !my_pool_page_is_local(pool->owner_pzone, &folio->page))
					continue;
				list_del_init(&folio->lru);
				reuse = my_prepare_direct_reuse(&folio->page);
				/* Only prepare/zero the one frame needed by this allocation.
				 * If preparation rejected it, try another committed frame.
				 */
				if (reuse)
					break;
			}
		}
		/* Direct compression reuses at most one frame. Background
		 * compression reuses none: all recovered frames follow the
		 * ordinary hooked free path into their owner's dirty list.
		 */
		free_unref_page_list(&compressed);
	}
	if (!list_empty(&isolated)) {
		mem_cgroup_uncharge_list(&isolated);
		free_unref_page_list(&isolated);
	}
	return reuse;
}

/*
 * Compress one bounded owner-local batch. The budget is shared across all
 * memcgs for each anonymous LRU pass, so a large memcg hierarchy cannot turn
 * one wake-up into an unbounded scan. Active anonymous pages are considered
 * only when the inactive pass committed no compressed page.
 */
static unsigned long my_pool_compress_background_batch(struct comp_pool *pool,
		int cpu)
{
	struct mem_cgroup *memcg;
	unsigned long total_compressed = 0;
	int nid = cpu_to_node(cpu);
	enum lru_list lru;

	for (lru = LRU_INACTIVE_ANON; ; lru = LRU_ACTIVE_ANON) {
		unsigned long budget = BG_COMP_SCAN_BUDGET;
		unsigned long pass_compressed = 0;

		for (memcg = mem_cgroup_iter(NULL, NULL, NULL); memcg;
		     memcg = mem_cgroup_iter(NULL, memcg, NULL)) {
			struct mem_cgroup_per_node *mz;
			struct lruvec *lruvec;
			unsigned long scanned = 0;
			unsigned long nr_compressed = 0;
			bool committed = false;

			if (!budget || !my_direct_compression_enabled() ||
			    my_pool_is_full(pool)) {
				mem_cgroup_iter_break(NULL, memcg);
				break;
			}

			mz = memcg->nodeinfo[nid];
			if (!mz || !READ_ONCE(mz->is_p_lruvec_use) || !mz->p_lruvec)
				continue;

			lruvec = per_cpu_ptr(mz->p_lruvec, cpu);
			if (lruvec->cpu != cpu || lruvec->pgdat != NODE_DATA(nid) ||
			    lruvec->mz != mz)
				continue;

			my_pool_compress_vec(pool, lruvec, memcg, lru, budget,
					     &scanned, &committed, &nr_compressed,
					     false, MIGRATE_MOVABLE);
			budget -= min(budget, scanned);
			pass_compressed += nr_compressed;
		}

		total_compressed += pass_compressed;
		if (pass_compressed || lru == LRU_ACTIVE_ANON ||
		    !my_direct_compression_enabled() || my_pool_is_full(pool))
			break;
	}

	return total_compressed;
}

/* Run compression in bounded batches. SRCU protects the pool lifetime;
 * pool->compressing serializes the per-CPU Zstd context and scratch buffer
 * against the existing direct-compression path.
 */
static void my_bg_comp_worker_run(int cpu)
{
	while (!kthread_should_stop() && my_direct_compression_enabled()) {
		struct comp_pool *pool;
		struct p_zone *pzone;
		unsigned long free_pages, free_after, high, nr_compressed;
		int idx;

		migrate_disable();
		if (raw_smp_processor_id() != cpu) {
			migrate_enable();
			break;
		}

		idx = srcu_read_lock(&direct_comp_srcu);
		if (!my_direct_compression_enabled())
			goto out_srcu;

		pool = my_pool_get(cpu);
		if (!pool || !pool->owner_pzone)
			goto out_srcu;
		pzone = pool->owner_pzone;

		high = DIV_ROUND_UP(pool->managed_pages * BG_COMP_HIGH_PCT, 100);
		free_pages = READ_ONCE(pzone->p_nr_free_pages) +
			     READ_ONCE(pzone->p_nr_dirty_pages);
		if (free_pages >= high || my_pool_is_full(pool))
			goto out_srcu;

		/* The direct path may own the same codec context. Do not wait
		 * behind it: this worker will retry on the next low-watermark
		 * allocation wake-up.
		 */
		if (atomic_cmpxchg_acquire(&pool->compressing, 0, 1))
			goto out_srcu;

		nr_compressed = my_pool_compress_background_batch(pool, cpu);
		atomic_set_release(&pool->compressing, 0);
		free_after = READ_ONCE(pzone->p_nr_free_pages) +
			     READ_ONCE(pzone->p_nr_dirty_pages);
		srcu_read_unlock(&direct_comp_srcu, idx);
		migrate_enable();

		/* Stop if this batch did not actually increase owner-local free
		 * capacity; do not spin on candidates that cannot be reclaimed.
		 */
		if (!nr_compressed || free_after <= free_pages)
			break;
		cond_resched();
		continue;

out_srcu:
		srcu_read_unlock(&direct_comp_srcu, idx);
		migrate_enable();
		break;
	}
}

static int my_bg_comp_worker_threadfn(void *data)
{
	struct my_bg_comp_worker *worker = data;

	while (!kthread_should_stop()) {
		wait_event_idle(worker->wait,
				kthread_should_stop() ||
				atomic_read(&worker->pending));
		if (kthread_should_stop())
			break;

		/* A wake request arriving during the run remains pending and
		 * causes another pass after this one completes.
		 */
		atomic_set(&worker->pending, 0);
		my_bg_comp_worker_run(worker->cpu);
	}

	return 0;
}

int my_bg_comp_workers_init(void)
{
	int cpu;

	for_each_online_cpu(cpu) {
		struct my_bg_comp_worker *worker = &bg_comp_workers[cpu];
		struct task_struct *task;

		init_waitqueue_head(&worker->wait);
		atomic_set(&worker->pending, 0);
		worker->cpu = cpu;

		task = kthread_create(my_bg_comp_worker_threadfn, worker,
				     "pzone_comp/%d", cpu);
		if (IS_ERR(task)) {
			int ret = PTR_ERR(task);

			pr_err("pool: compression worker creation failed cpu=%d err=%d\n",
			       cpu, ret);
			my_bg_comp_workers_exit();
			return ret;
		}

		kthread_bind(task, cpu);
		WRITE_ONCE(worker->task, task);
		wake_up_process(task);
	}

	smp_store_release(&bg_comp_workers_ready, true);
	pr_info("pool: background compression workers started\n");
	return 0;
}

void my_bg_comp_workers_exit(void)
{
	int cpu;

	smp_store_release(&bg_comp_workers_ready, false);
	for (cpu = 0; cpu < MY_TOTAL_CPUS; cpu++) {
		struct my_bg_comp_worker *worker = &bg_comp_workers[cpu];
		struct task_struct *task = READ_ONCE(worker->task);

		if (task) {
			kthread_stop(task);
			WRITE_ONCE(worker->task, NULL);
		}
		atomic_set(&worker->pending, 0);
	}
}

/* Called from the allocator after its local buddy/PCP locks are released.
 * This is independent of the existing dirty-page refill wake-up policy.
 */
void my_bg_compression_maybe_wake(struct zone *zone, struct p_zone *pzone)
{
	struct my_bg_comp_worker *worker;
	struct comp_pool *pool;
	unsigned long free_pages, low;
	int cpu;

	if (!my_direct_compression_enabled() ||
	    !smp_load_acquire(&bg_comp_workers_ready) ||
	    zone_idx(zone) != ZONE_NORMAL)
		return;

	cpu = pzone->cpu;
	if (cpu < 0 || cpu >= MY_TOTAL_CPUS || cpu_to_node(cpu) != zone_to_nid(zone))
		return;

	pool = my_pool_get(cpu);
	if (!pool || pool->owner_pzone != pzone)
		return;

	free_pages = READ_ONCE(pzone->p_nr_free_pages) +
		     READ_ONCE(pzone->p_nr_dirty_pages);
	low = DIV_ROUND_UP(pool->managed_pages * BG_COMP_LOW_PCT, 100);
	if (free_pages > low)
		return;

	worker = &bg_comp_workers[cpu];
	if (!READ_ONCE(worker->task))
		return;
	if (!atomic_xchg(&worker->pending, 1))
		wake_up(&worker->wait);
}

struct page *my_direct_compress_alloc(struct zone *preferred_zone,
		struct zone *zone, unsigned int order, gfp_t gfp,
		int migratetype, int local_cpu)
{
	struct p_zone __percpu *pzones;
	struct comp_pool *pool;
	struct mem_cgroup *memcg;
	struct page *page = NULL;
	unsigned long budget;
	bool committed = false;
	int cpu, nid, idx;
	enum lru_list lru;

	/* Compression, unlike rmqueue, may reschedule and acquire mmap locks.
	 * Keep all compression eligibility checks here.
	 */
	if (order || zone_idx(zone) != ZONE_NORMAL ||
	    migratetype < 0 || migratetype >= MIGRATE_PCPTYPES ||
	    !(gfp & __GFP_DIRECT_RECLAIM) || (gfp & __GFP_NOFAIL) ||
	    !in_task() || irqs_disabled() || in_atomic() ||
	    (current->flags & PF_MEMALLOC) || !my_direct_compression_enabled())
		return NULL;

	/* The local free-page pass has released its preemption pin.
	 * Do not compress on a different CPU whose local lists were not checked.
	 */
	migrate_disable();
	cpu = raw_smp_processor_id();
	nid = cpu_to_node(cpu);
	if (cpu != local_cpu) {
		goto out;
	}
	if (zone_to_nid(zone) != nid) {
		goto out;
	}

	idx = srcu_read_lock(&direct_comp_srcu);
	if (!my_direct_compression_enabled()) {
		goto out_srcu;
	}
	pzones = my_zone_pzones(zone);
	if (!pzones) {
		goto out_srcu;
	}
	pool = my_pool_get(cpu);
	if (!pool || pool->owner_pzone != per_cpu_ptr(pzones, cpu)) {
		goto out_srcu;
	}
	if (my_pool_is_full(pool)) {
		goto out_srcu;
	}
	if (atomic_cmpxchg_acquire(&pool->compressing, 0, 1)) {
		goto out_srcu;
	}

	/* Exhaust a bounded inactive pass first; give active anonymous pages
	 * a separate bounded pass if no mapping was committed. Complete the
	 * first successful isolated batch, not an unbounded reclaim loop.
	 */
	for (lru = LRU_INACTIVE_ANON; ; lru = LRU_ACTIVE_ANON) {
		budget = DIRECT_COMP_SCAN_BUDGET;
		for (memcg = mem_cgroup_iter(NULL, NULL, NULL); memcg;
		     memcg = mem_cgroup_iter(NULL, memcg, NULL)) {
			struct mem_cgroup_per_node *mz;
			struct lruvec *lruvec;
			unsigned long scanned;

			if (!budget || committed || !my_direct_compression_enabled() ||
			    my_pool_is_full(pool)) {
				mem_cgroup_iter_break(NULL, memcg);
				break;
			}
			mz = memcg->nodeinfo[nid];
			if (!mz || !READ_ONCE(mz->is_p_lruvec_use) || !mz->p_lruvec)
				continue;
			lruvec = per_cpu_ptr(mz->p_lruvec, cpu);
			if (lruvec->cpu != cpu || lruvec->pgdat != NODE_DATA(nid) ||
			    lruvec->mz != mz)
				continue;
			page = my_pool_compress_vec(pool, lruvec, memcg, lru, budget,
						    &scanned, &committed, NULL, true,
						    migratetype);
			budget -= min(budget, scanned);
			if (page || committed) {
				mem_cgroup_iter_break(NULL, memcg);
				break;
			}
		}
		if (page || committed || lru == LRU_ACTIVE_ANON ||
		    !my_direct_compression_enabled() || my_pool_is_full(pool))
			break;
	}
	atomic_set_release(&pool->compressing, 0);
out_srcu:
	srcu_read_unlock(&direct_comp_srcu, idx);
	if (page) {
		unsigned long flags;

		/* Direct reuse does not publish a free frame in the buddy. */
		local_irq_save(flags);
		__count_vm_events(PGFREE, 1);
		__count_zid_vm_events(PGALLOC, page_zonenum(page), 1);
		zone_statistics(preferred_zone, zone, 1);
		local_irq_restore(flags);
	}
out:
	migrate_enable();
	return page;
}





