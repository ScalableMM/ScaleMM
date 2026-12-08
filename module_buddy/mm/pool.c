/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/bitmap.h>
#include <linux/log2.h>
#include <linux/cpu.h>
#include <linux/errno.h>
#include <linux/highmem.h>
#include <linux/kernel.h>
#include <linux/memcontrol.h>
#include <linux/zstd.h>
#include <linux/smp.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/overflow.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/moduleparam.h>
#include <linux/calclock.h>

#include "pool.h"

#if !IS_REACHABLE(CONFIG_ZSTD_COMPRESS) || !IS_REACHABLE(CONFIG_ZSTD_DECOMPRESS)
#error "module_buddy pool requires CONFIG_ZSTD_COMPRESS and CONFIG_ZSTD_DECOMPRESS"
#endif

/* Published only after all pools have been initialized. */
static struct comp_pool *pools;
static unsigned int nr_pools;

/* Read-only aggregate snapshot of the preallocated payload pools.
 * Buddy allocated bytes count the full power-of-two block capacity assigned
 * to live objects, including internal fragmentation. Payload bytes are
 * reported separately and are never used to calculate Pool utilization.
 */
static int pool_stats_get(char *buffer, const struct kernel_param *kp)
{
	struct comp_pool *all;
	u64 reserved_bytes = 0;
	u64 buddy_used_bytes = 0;
	u64 buddy_free_bytes = 0;
	u64 live_payload_bytes = 0;
	u64 compressed_pages = 0;
	u64 compressed_payload_bytes = 0;
	u64 live_compressed_pages = 0;
	u64 buddy_utilization_x100 = 0;
	unsigned int nr, cpu;
	unsigned long flags;

	(void)kp;
	all = smp_load_acquire(&pools);
	nr = READ_ONCE(nr_pools);

	if (all) {
		for (cpu = 0; cpu < nr; cpu++) {
			struct comp_pool *pool = &all[cpu];
			u64 pool_reserved;
			u64 pool_used;
			u64 pool_free;

			if (!READ_ONCE(pool->owner_pzone))
				continue;

			spin_lock_irqsave(&pool->lock, flags);
			pool_reserved = (u64)pool->nr_pool_pages * PAGE_SIZE;
			if (WARN_ON_ONCE(pool->nr_free_units >
					 pool->nr_total_slots)) {
				spin_unlock_irqrestore(&pool->lock, flags);
				continue;
			}
			pool_free = (u64)pool->nr_free_units * POOL_MIN_SIZE;
			pool_used = (u64)(pool->nr_total_slots -
					  pool->nr_free_units) * POOL_MIN_SIZE;
			if (WARN_ON_ONCE(pool_used + pool_free != pool_reserved)) {
				spin_unlock_irqrestore(&pool->lock, flags);
				continue;
			}
			if (WARN_ON_ONCE(pool->live_payload_bytes > pool_used)) {
				spin_unlock_irqrestore(&pool->lock, flags);
				continue;
			}

			reserved_bytes += pool_reserved;
			buddy_used_bytes += pool_used;
			buddy_free_bytes += pool_free;
			live_payload_bytes += pool->live_payload_bytes;
			live_compressed_pages += pool->nr_ready_slots;
			compressed_pages += pool->compressed_pages_total;
			compressed_payload_bytes += pool->compressed_payload_bytes_total;
			spin_unlock_irqrestore(&pool->lock, flags);
		}
	}

	if (reserved_bytes)
		buddy_utilization_x100 =
			(buddy_used_bytes * 10000) / reserved_bytes;

	return scnprintf(buffer, PAGE_SIZE,
			 "pool_reserved_bytes=%llu\n"
			 "pool_used_bytes=%llu\n"
			 "pool_buddy_allocated_bytes=%llu\n"
			 "pool_buddy_free_bytes=%llu\n"
			 "pool_buddy_utilization_pct=%llu.%02llu\n"
			 "pool_utilization_pct=%llu.%02llu\n"
			 "pool_live_payload_bytes=%llu\n"
			 "pool_buddy_internal_fragmentation_bytes=%llu\n"
			 "compressed_pages_total=%llu\n"
			 "compressed_payload_bytes_total=%llu\n"
			 "live_compressed_pages=%llu\n",
			 (unsigned long long)reserved_bytes,
			 (unsigned long long)buddy_used_bytes,
			 (unsigned long long)buddy_used_bytes,
			 (unsigned long long)buddy_free_bytes,
			 (unsigned long long)(buddy_utilization_x100 / 100),
			 (unsigned long long)(buddy_utilization_x100 % 100),
			 (unsigned long long)(buddy_utilization_x100 / 100),
			 (unsigned long long)(buddy_utilization_x100 % 100),
			 (unsigned long long)live_payload_bytes,
			 (unsigned long long)(buddy_used_bytes - live_payload_bytes),
			 (unsigned long long)compressed_pages,
			 (unsigned long long)compressed_payload_bytes,
			 (unsigned long long)live_compressed_pages);
}

static const struct kernel_param_ops pool_stats_ops = {
	.get = pool_stats_get,
};
module_param_cb(pool_stats, &pool_stats_ops, NULL, 0444);
MODULE_PARM_DESC(pool_stats,
		 "Read Pool backing capacity, Buddy allocated/free capacity, utilization, live payload, and cumulative compression totals");

/* All buddy metadata changes are protected by pool->lock.
 * Tree bits are arranged by order: the root (one 4 KiB block) is bit 0,
 * its two children bits 1..2, and so on. The bit within an order denotes
 * a block index, not a minimum-unit index.
 */
static unsigned int pool_order_start(unsigned int order)
{
	return (POOL_UNITS_PER_PAGE >> order) - 1;
}

static unsigned int pool_order_end(unsigned int order)
{
	return pool_order_start(order) + (POOL_UNITS_PER_PAGE >> order);
}

static unsigned int pool_buddy_bit(unsigned int order, unsigned int unit)
{
	return pool_order_start(order) + (unit >> order);
}

static void pool_buddy_add(struct comp_pool *pool, struct pool_frame *frame,
			   unsigned int order, unsigned int unit)
{
	__set_bit(pool_buddy_bit(order, unit), frame->free_map);
	if (list_empty(&frame->free_link[order]))
		list_add(&frame->free_link[order], &pool->free_area[order]);
}

static void pool_buddy_del(struct pool_frame *frame, unsigned int order,
			   unsigned int unit)
{
	unsigned int end = pool_order_end(order);

	__clear_bit(pool_buddy_bit(order, unit), frame->free_map);
	if (find_next_bit(frame->free_map, end, pool_order_start(order)) == end)
		list_del_init(&frame->free_link[order]);
}

/* Select the smallest available order, then split within one frame.
 * The frame-list head makes the search bounded by the number of orders;
 * the per-frame bitmap search is bounded by POOL_TREE_BITS.
 */
static int my_pool_alloc_slot(struct comp_pool *pool, unsigned int order,
			      unsigned long *id)
{
	struct pool_frame *frame;
	struct pool_entry *entry;
	struct list_head *link;
	unsigned long flags, slot;
	unsigned int found, unit, bit;

	if (unlikely(order > POOL_MAX_ALLOC_ORDER))
		return -EINVAL;
	spin_lock_irqsave(&pool->lock, flags);
	for (found = order; found <= POOL_MAX_ORDER; found++)
		if (!list_empty(&pool->free_area[found]))
			break;
	if (found > POOL_MAX_ORDER) {
		spin_unlock_irqrestore(&pool->lock, flags);
		return -ENOSPC;
	}

	link = pool->free_area[found].next;
	frame = container_of(link, struct pool_frame, free_link[found]);
	bit = find_next_bit(frame->free_map, pool_order_end(found),
			    pool_order_start(found));
	if (WARN_ON_ONCE(bit == pool_order_end(found))) {
		spin_unlock_irqrestore(&pool->lock, flags);
		return -EIO;
	}
	unit = (bit - pool_order_start(found)) << found;
	slot = (unsigned long)(frame - pool->frames) * POOL_UNITS_PER_PAGE + unit;
	entry = &pool->entries[slot];
	if (WARN_ON_ONCE(entry->state != POOL_ENTRY_FREE || entry->objcg ||
			 refcount_read(&entry->refs))) {
		spin_unlock_irqrestore(&pool->lock, flags);
		return -EIO;
	}
	pool_buddy_del(frame, found, unit);
	while (found > order) {
		found--;
		pool_buddy_add(pool, frame, found, unit + (1U << found));
	}
	entry->state = POOL_ENTRY_RESERVED;
	entry->size = 0;
	entry->order = order;
	refcount_set(&entry->refs, 1);
	pool->nr_used_slots++;
	pool->nr_free_units -= 1UL << order;
	spin_unlock_irqrestore(&pool->lock, flags);
	*id = slot;
	return 0;
}

/* The final object reference is gone. Merge free buddies, never crossing
 * a backing frame boundary. Neither the original system buddy nor any
 * other core's allocator participates in this operation.
 */
static void pool_buddy_free(struct comp_pool *pool, unsigned long slot,
			    unsigned int order)
{
	struct pool_frame *frame = &pool->frames[slot / POOL_UNITS_PER_PAGE];
	unsigned int unit = slot % POOL_UNITS_PER_PAGE;
	unsigned int buddy;

	pool->nr_free_units += 1UL << order;
	while (order < POOL_MAX_ORDER) {
		buddy = unit ^ (1U << order);
		if (!test_bit(pool_buddy_bit(order, buddy), frame->free_map))
			break;
		pool_buddy_del(frame, order, buddy);
		unit = min(unit, buddy);
		order++;
	}
	pool_buddy_add(pool, frame, order, unit);
}

bool my_pool_get_slot(struct comp_pool *pool, unsigned long slot)
{
	unsigned long flags;
	bool got = false;

	if (unlikely(slot >= pool->nr_total_slots))
		return false;

	spin_lock_irqsave(&pool->lock, flags);
	if (pool->entries[slot].state == POOL_ENTRY_READY) {
		refcount_inc(&pool->entries[slot].refs);
		got = true;
	}
	spin_unlock_irqrestore(&pool->lock, flags);
	return got;
}

/* Charge the allocated buddy block capacity to the original folio's memcg,
 * not the requesting task's current memcg. Root memcg has no limited charge.
 * The caller
 * holds the folio lock and isolation ref, but no PTL, rmap or LRU lock.
 * Avoid reclaim/OOM recursion while holding a folio lock. A failed charge
 * is a normal skip, and the caller puts the uncommitted slot.
 */
int my_pool_charge_slot(struct comp_pool *pool, unsigned long slot,
			struct folio *folio)
{
#ifdef CONFIG_MEMCG
	struct mem_cgroup *memcg;

	if (!pool || !folio || slot >= pool->nr_total_slots)
		return -EINVAL;
	memcg = folio_memcg(folio);
	if (!memcg)
		return -EOPNOTSUPP;
	if (mem_cgroup_is_root(memcg))
		return 0;
#ifdef CONFIG_MEMCG_KMEM
	{
		struct obj_cgroup *objcg;
		struct pool_entry *entry;
		unsigned long flags;
		unsigned int capacity;
		int ret;

		/* The producer still owns the only reference; order is immutable. */
		entry = &pool->entries[slot];
		if (unlikely(entry->state != POOL_ENTRY_READY ||
			     entry->order > POOL_MAX_ALLOC_ORDER))
			return -EIO;
		capacity = POOL_MIN_SIZE << entry->order;
		objcg = get_obj_cgroup_from_folio(folio);
		if (!objcg)
			return -EOPNOTSUPP;
		ret = obj_cgroup_charge(objcg, GFP_NOWAIT | __GFP_NOWARN,
					capacity);
		if (ret) {
			obj_cgroup_put(objcg);
			return ret;
		}

		spin_lock_irqsave(&pool->lock, flags);
		entry = &pool->entries[slot];
		if (unlikely(entry->state != POOL_ENTRY_READY || entry->objcg ||
			     refcount_read(&entry->refs) != 1)) {
			spin_unlock_irqrestore(&pool->lock, flags);
			obj_cgroup_uncharge(objcg, capacity);
			obj_cgroup_put(objcg);
			printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
			return -EIO;
		}
		entry->objcg = objcg;
		pool->nr_charged_slots++;
		spin_unlock_irqrestore(&pool->lock, flags);
		return 0;
	}
#endif
#endif
	return -EOPNOTSUPP;
}

void my_pool_put_slot(struct comp_pool *pool, unsigned long slot)
{
	unsigned long flags;
	struct pool_entry *entry;
#ifdef CONFIG_MEMCG_KMEM
	struct obj_cgroup *objcg = NULL;
	unsigned int capacity = 0;
#endif

	if (WARN_ON_ONCE(slot >= pool->nr_total_slots))
		return;
	spin_lock_irqsave(&pool->lock, flags);
	entry = &pool->entries[slot];
	if (WARN_ON_ONCE((entry->state != POOL_ENTRY_RESERVED &&
			 entry->state != POOL_ENTRY_READY) ||
			 entry->order > POOL_MAX_ALLOC_ORDER ||
			 !refcount_read(&entry->refs))) {
		spin_unlock_irqrestore(&pool->lock, flags);
		return;
	}
	if (refcount_dec_and_test(&entry->refs)) {
#ifdef CONFIG_MEMCG_KMEM
		/* Save the charge before making this block reusable. */
		objcg = entry->objcg;
		if (objcg) {
			capacity = POOL_MIN_SIZE << entry->order;
			entry->objcg = NULL;
			pool->nr_charged_slots--;
		}
#endif
		if (entry->state == POOL_ENTRY_READY) {
			pool->nr_ready_slots--;
			if (WARN_ON_ONCE(pool->live_payload_bytes < entry->size))
				pool->live_payload_bytes = 0;
			else
				pool->live_payload_bytes -= entry->size;
		}
		pool_buddy_free(pool, slot, entry->order);
		entry->size = 0;
		entry->order = 0;
		entry->state = POOL_ENTRY_FREE;
		pool->nr_used_slots--;
	}
	spin_unlock_irqrestore(&pool->lock, flags);
#ifdef CONFIG_MEMCG_KMEM
	/* Zap may hold PTL. Preserve the original non-sleeping uncharge. */
	if (objcg) {
		obj_cgroup_uncharge(objcg, capacity);
		obj_cgroup_put(objcg);
	}
#endif
}

KTDEF(compress_time);
int my_pool_compress_page(struct comp_pool *pool, struct page *page,
			  unsigned long *slot, size_t *compressed_size)
{
	ktime_t stopwatch[2];
	unsigned long flags, id;
	unsigned int order, offset;
	void *src, *dst;
	int ret;
	size_t size;

	if (!pool || !page || !slot || !compressed_size)
		return -EINVAL;
	*compressed_size = 0;

	/* The existing local producer token serializes the context and
	 * scratch buffer. Do not hold the pool lock across the codec.
	 */
	src = kmap_local_page(page);
	ktget(&stopwatch[0]);
	size = zstd_compress_cctx(pool->cctx, pool->compress_buf,
				  pool->compress_buf_size, src, PAGE_SIZE,
				  &pool->zstd_params);
	ktget(&stopwatch[1]);
	ktput(stopwatch, compress_time);
	kunmap_local(src);
	if (zstd_is_error(size) || unlikely(!size)) {
		if (zstd_is_error(size))
			pr_err_ratelimited("pool: Zstd compression error: %s\n",
					   zstd_get_error_name(size));
		return -EIO;
	}
	if (size > COMPRESS_SIZE) {
		return -E2BIG;
	}

	/* Convert to units, then round up to a power-of-two buddy block. */
	order = order_base_2(DIV_ROUND_UP(size, POOL_MIN_SIZE));
	ret = my_pool_alloc_slot(pool, order, &id);
	if (ret)
		return ret;

	/* The reserved block has exactly one reference, no published PTE. */
	offset = (id % POOL_UNITS_PER_PAGE) * POOL_MIN_SIZE;
	dst = kmap_local_page(pool->pages[id / POOL_UNITS_PER_PAGE]);
	memcpy((char *)dst + offset, pool->compress_buf, size);
	kunmap_local(dst);

	/* Publish immutable size/order/payload before a reader can get it. */
	spin_lock_irqsave(&pool->lock, flags);
	pool->entries[id].size = size;
	pool->entries[id].state = POOL_ENTRY_READY;
	pool->nr_ready_slots++;
	pool->live_payload_bytes += size;
	spin_unlock_irqrestore(&pool->lock, flags);
	*slot = id;
	*compressed_size = size;
	return 0;
}

/* The source pool may be remote. Its slot reference pins the payload, but
 * the decoder workspace is private to the executing CPU. get_cpu() prevents
 * migration AND task preemption during the non-sleeping single-page decode,
 * so another fault on this CPU cannot reuse the mutable decoder context.
 * This helper is used only from task context, not IRQ/NMI handlers.
 */
int my_pool_decompress_page(struct comp_pool *pool, unsigned long slot,
			    struct page *page)
{
	struct comp_pool *decoder;
	unsigned int offset, size, order;
	void *src, *dst;
	size_t decoded;
	int cpu, ret = 0;

	if (!pool || !page || !my_pool_get_slot(pool, slot))
		return -EINVAL;

	/* READY data and size are immutable while any reference exists. */
	size = pool->entries[slot].size;
	order = pool->entries[slot].order;
	if (unlikely(order > POOL_MAX_ALLOC_ORDER || !size ||
		     size > (POOL_MIN_SIZE << order) || size > COMPRESS_SIZE)) {
		pr_err_ratelimited("pool: invalid compressed size=%u\n", size);
		ret = -EIO;
		goto out_slot;
	}
	offset = (slot % POOL_UNITS_PER_PAGE) * POOL_MIN_SIZE;

	cpu = get_cpu();
	decoder = my_pool_get(cpu);
	if (unlikely(!decoder || !decoder->dctx)) {
		put_cpu();
		ret = -EIO;
		goto out_slot;
	}

	src = kmap_local_page(pool->pages[slot / POOL_UNITS_PER_PAGE]);
	dst = kmap_local_page(page);
	decoded = zstd_decompress_dctx(decoder->dctx, dst, PAGE_SIZE,
				       (char *)src + offset, size);
	kunmap_local(dst);
	kunmap_local(src);
	put_cpu();

	if (unlikely(zstd_is_error(decoded))) {
		pr_err_ratelimited("pool: Zstd decompression error: %s\n",
				   zstd_get_error_name(decoded));
		ret = -EIO;
	} else if (unlikely(decoded != PAGE_SIZE)) {
		pr_err_ratelimited("pool: Zstd decompressed size=%zu, expected=%lu\n",
				   decoded, (unsigned long)PAGE_SIZE);
		ret = -EIO;
	}

out_slot:
	my_pool_put_slot(pool, slot);
	return ret;
}

bool my_pool_is_full(struct comp_pool *pool)
{
	/* Advisory: a larger order can fail even with some free units. */
	return !READ_ONCE(pool->nr_free_units);
}

struct comp_pool *my_pool_get(int cpu)
{
	struct comp_pool *all = smp_load_acquire(&pools);

	if (!all || cpu < 0 || (unsigned int)cpu >= READ_ONCE(nr_pools) ||
	    !all[cpu].owner_pzone)
		return NULL;
	return &all[cpu];
}

/* Keep the backing-page list in a small header before the returned buffer.
 * Only the temporary vmap vector uses the ordinary allocator.
 */
static void *my_pool_kvcalloc(struct p_zone *pzone, size_t count, size_t size)
{
	struct list_head *head;
	struct page **pages;
	size_t bytes, total, nr, i;

	if (check_mul_overflow(count, size, &bytes) || !bytes ||
	    check_add_overflow(bytes, sizeof(*head), &total) ||
	    check_add_overflow(total, (size_t)PAGE_SIZE - 1, &total))
		return NULL;
	nr = total >> PAGE_SHIFT;
	if (nr > UINT_MAX)
		return NULL;

	pages = kvmalloc_array(nr, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return NULL;

	for (i = 0; i < nr; i++) {
		pages[i] = my_pool_alloc_local_page(pzone);
		if (!pages[i])
			goto out_pages;
		if (!(i & 1023))
			cond_resched();
	}

	head = vmap(pages, (unsigned int)nr, VM_MAP, PAGE_KERNEL);
	if (!head)
		goto out_pages;

	INIT_LIST_HEAD(head);
	for (i = 0; i < nr; i++)
		list_add_tail(&pages[i]->lru, head);
	kvfree(pages);

	memset(head + 1, 0, bytes);
	return head + 1;

out_pages:
	while (i) {
		put_page(pages[--i]);
		if (!(i & 1023))
			cond_resched();
	}
	kvfree(pages);
	return NULL;
}

static void my_pool_kvfree(void *addr)
{
	struct list_head *head;
	struct page *page, *next;
	LIST_HEAD(pages);

	if (!addr)
		return;

	head = (struct list_head *)addr - 1;
	/* The page descriptors survive unmapping the buffer and its header. */
	list_splice_init(head, &pages);
	vunmap(head);

	list_for_each_entry_safe(page, next, &pages, lru) {
		list_del_init(&page->lru);
		put_page(page);
		cond_resched();
	}
}

static void my_pool_release_one(struct comp_pool *pool)
{
	unsigned long i;

	/* Stop producers and drain all PTE/operation references BEFORE this
	 * call. A nonzero count is an experimental lifecycle violation.
	 */
	if (pool->nr_used_slots || pool->nr_charged_slots ||
	    pool->nr_ready_slots || pool->live_payload_bytes)
		printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);

	for (i = 0; i < pool->nr_pool_pages; i++) {
		put_page(pool->pages[i]);
		if (!(i & 1023))
			cond_resched();
	}

	my_pool_kvfree(pool->pages);
	my_pool_kvfree(pool->entries);
	my_pool_kvfree(pool->frames);
	my_pool_kvfree(pool->compress_buf);
	my_pool_kvfree(pool->cworkmem);
	my_pool_kvfree(pool->dworkmem);
	memset(pool, 0, sizeof(*pool));
}

static int my_pool_init_one(struct comp_pool *pool, struct p_zone *pzone,
			     int cpu, unsigned long managed)
{
	unsigned long target, i;
	unsigned int order;
	size_t cworksize, dworksize;
	struct page *page;

	pool->owner_pzone = pzone;
	pool->cpu = cpu;
	pool->managed_pages = managed;
	spin_lock_init(&pool->lock);
	atomic_set(&pool->compressing, 0);
	for (order = 0; order < POOL_NR_ORDERS; order++)
		INIT_LIST_HEAD(&pool->free_area[order]);

	target = managed * POOL_LIMIT / 100;
	if (!target || target >= managed ||
	    check_mul_overflow(target, (unsigned long)POOL_UNITS_PER_PAGE,
			       &pool->nr_total_slots) ||
	    pool->nr_total_slots - 1 > U32_MAX)
		return -EINVAL;

	/* Reserve all per-pool metadata and scratch space from its owner. */
	pool->pages = my_pool_kvcalloc(pzone, target, sizeof(*pool->pages));
	pool->entries = my_pool_kvcalloc(pzone, pool->nr_total_slots,
					sizeof(*pool->entries));
	pool->frames = my_pool_kvcalloc(pzone, target, sizeof(*pool->frames));
	if (!pool->pages || !pool->entries || !pool->frames)
		return -ENOMEM;

	/* Use a 4 KiB source-size hint instead of a large-stream workspace.
	 * Both contexts live inside owner-local, preallocated storage.
	 * No workspace allocation is needed on a compression or fault path.
	 */
	pool->zstd_params = zstd_get_params(ZSTD_LEVEL, PAGE_SIZE);
	cworksize = zstd_cctx_workspace_bound(&pool->zstd_params.cParams);
	dworksize = zstd_dctx_workspace_bound();
	if (!cworksize || !dworksize || zstd_is_error(cworksize) ||
	    zstd_is_error(dworksize))
		return -EINVAL;

	pool->cworkmem = my_pool_kvcalloc(pzone, 1, cworksize);
	pool->dworkmem = my_pool_kvcalloc(pzone, 1, dworksize);
	pool->compress_buf_size = zstd_compress_bound(PAGE_SIZE);
	if (!pool->compress_buf_size || zstd_is_error(pool->compress_buf_size))
		return -EINVAL;
	pool->compress_buf = my_pool_kvcalloc(pzone, 1, pool->compress_buf_size);
	if (!pool->cworkmem || !pool->dworkmem || !pool->compress_buf)
		return -ENOMEM;

	pool->cctx = zstd_init_cctx(pool->cworkmem, cworksize);
	pool->dctx = zstd_init_dctx(pool->dworkmem, dworksize);
	if (!pool->cctx || !pool->dctx)
		return -EINVAL;

	/* Fixed size: these are real allocated order-0 pages from the owner,
	 * not raw pointers to pages still present in a free list.
	 */
	for (i = 0; i < target; i++) {
		page = my_pool_alloc_local_page(pzone);
		if (!page)
			return -ENOMEM;
		pool->pages[pool->nr_pool_pages++] = page;
		for (order = 0; order < POOL_NR_ORDERS; order++)
			INIT_LIST_HEAD(&pool->frames[i].free_link[order]);
		pool_buddy_add(pool, &pool->frames[i], POOL_MAX_ORDER, 0);
		pool->nr_free_units += POOL_UNITS_PER_PAGE;
		if (!(i & 1023))
			cond_resched();
	}
	return 0;
}

int my_pool_init(void)
{
	struct p_zone **owners;
	unsigned long *managed;
	struct comp_pool *all;
	unsigned int nr = num_online_cpus();
	int cpu, ret;

	BUILD_BUG_ON(PAGE_SIZE != 4096);
	BUILD_BUG_ON(POOL_MIN_SHIFT < 4 || POOL_MIN_SHIFT > PAGE_SHIFT - 1);
	BUILD_BUG_ON(COMPRESS_SIZE != PAGE_SIZE / 2);
	BUILD_BUG_ON(POOL_LIMIT < 0 || POOL_LIMIT >= 100);
	if (!POOL_LIMIT) {
		pr_info("pool: disabled (POOL_LIMIT=0)\n");
		return 0;
	}

	owners = kvcalloc(nr, sizeof(*owners), GFP_KERNEL);
	managed = kvcalloc(nr, sizeof(*managed), GFP_KERNEL);
	all = kvcalloc(nr, sizeof(*all), GFP_KERNEL);
	if (!owners || !managed || !all) {
		ret = -ENOMEM;
		goto out_free;
	}

	ret = my_pool_get_normal_pzones(owners, managed, nr);
	if (ret)
		goto out_free;

	for_each_online_cpu(cpu) {
		ret = my_pool_init_one(&all[cpu], owners[cpu], cpu, managed[cpu]);
		if (ret)
			goto out_release;
	}

	WRITE_ONCE(nr_pools, nr);
	smp_store_release(&pools, all);
	kvfree(owners);
	kvfree(managed);
	pr_info("pool: init complete (storage only; direct compression armed after hooks)\n");
	return 0;

out_release:
	for (cpu = 0; cpu < nr; cpu++)
		if (all[cpu].owner_pzone)
			my_pool_release_one(&all[cpu]);
out_free:
	kvfree(all);
	kvfree(managed);
	kvfree(owners);
	printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
	return ret;
}

void my_pool_exit(void)
{
	struct comp_pool *all = READ_ONCE(pools);
	unsigned int nr = READ_ONCE(nr_pools);
	unsigned int cpu;

	if (!all)
		return;
	WRITE_ONCE(pools, NULL);
	WRITE_ONCE(nr_pools, 0);
	for (cpu = 0; cpu < nr; cpu++) {
		if (!all[cpu].owner_pzone)
			continue;
		/* After drain, every allocated backing frame must be entirely free. */
		WARN_ON_ONCE(all[cpu].nr_free_units != all[cpu].nr_total_slots);
		my_pool_release_one(&all[cpu]);
	}
	kvfree(all);
	pr_info("pool: exit complete\n");
}



