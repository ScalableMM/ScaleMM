/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MODULE_BUDDY_POOL_H
#define _MODULE_BUDDY_POOL_H

#include <linux/mm.h>
#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/list.h>
#include <linux/refcount.h>
#include <linux/spinlock.h>
#include <linux/zstd.h>

/* Percentages are relative to the original owner capacity of ZONE_NORMAL. */
#define POOL_LIMIT         0
#define COMPRESS_SIZE     2048 /* Maximum accepted compressed payload. */
#define ZSTD_LEVEL          1
//#define POOL_MIN_SHIFT      5 /* 32 bytes; configurable from 4 to 11. */
#define POOL_MIN_SHIFT      9 /* 32 bytes; configurable from 4 to 11. */
#define POOL_MIN_SIZE      (1U << POOL_MIN_SHIFT)
#define POOL_UNITS_PER_PAGE (PAGE_SIZE / POOL_MIN_SIZE)
#define POOL_MAX_ORDER    (PAGE_SHIFT - POOL_MIN_SHIFT)
#define POOL_NR_ORDERS    (POOL_MAX_ORDER + 1)
#define POOL_MAX_ALLOC_ORDER (POOL_MAX_ORDER - 1)
#define POOL_TREE_BITS    (2 * POOL_UNITS_PER_PAGE - 1)

/* Maximum number of folio entries visited per inactive/active pass. */
#define DIRECT_COMP_SCAN_BUDGET 1

/* Per-owner background compression watermarks and scan budget. */
#define BG_COMP_LOW_PCT       5
#define BG_COMP_HIGH_PCT      5
#define BG_COMP_SCAN_BUDGET   16
/* Soft reserve: percentage of the original fixed owner PFN capacity.
 * The PCP cache and in-flight dirty initialization are not included in
 * the free-page snapshot. Ordinary allocation may use this reserve if
 * compression cannot make progress; it is not an allocation watermark.
 */
#define DIRECT_COMP_RESERVE_PCT 1

struct p_zone;
struct obj_cgroup;

enum pool_entry_state {
	POOL_ENTRY_FREE = 0,
	POOL_ENTRY_RESERVED,
	POOL_ENTRY_READY,
};

struct pool_entry {
	refcount_t refs;
	u16 size;
	u8 state;
	u8 order;
	/* One payload charge per occupied slot, not per PTE reference. */
	struct obj_cgroup *objcg;
};

/* Free-block metadata is separate from the live-object descriptors.
 * Each tree bit represents a free buddy block (not merely free bytes).
 * An order list contains each frame with at least one free block of that
 * order exactly once. Blocks never span two backing page frames.
 */
struct pool_frame {
	DECLARE_BITMAP(free_map, POOL_TREE_BITS);
	struct list_head free_link[POOL_NR_ORDERS];
};

/* Separate from struct p_zone; the backing pages are pinned by allocation
 * references until my_pool_exit(). Empty slots are NOT buddy free pages.
 */
struct comp_pool {
	struct p_zone *owner_pzone;
	int cpu;
	unsigned long managed_pages;

	struct page **pages;
	struct pool_entry *entries; /* Indexed by the 32-byte (or configured) unit ID. */
	struct pool_frame *frames;
	struct list_head free_area[POOL_NR_ORDERS];
	unsigned long nr_pool_pages;
	unsigned long nr_total_slots; /* Number of addressable minimum units. */
	unsigned long nr_free_units; /* Number of unallocated minimum units. */
	unsigned long nr_used_slots; /* Number of live objects, NOT occupied units. */
	unsigned long nr_charged_slots;
	/* READY objects with a stored payload, protected by pool->lock. */
	unsigned long nr_ready_slots;
	/* Sum of payload sizes currently stored in live READY slots. */
	u64 live_payload_bytes;
	/* Cumulative stats for successfully installed compressed PTEs.
	 * Protected by lock; counters persist until module unload.
	 */
	u64 compressed_pages_total;
	u64 compressed_payload_bytes_total;
	spinlock_t lock;

	/* Compression uses only the local pool, protected by its existing
	 * producer token. Decompression has a separate workspace per CPU.
	 */
	atomic_t compressing;
	zstd_parameters zstd_params;
	void *cworkmem;
	zstd_cctx *cctx;
	void *compress_buf;
	size_t compress_buf_size;
	void *dworkmem;
	zstd_dctx *dctx;
};

int my_pool_init(void);
void my_pool_exit(void);
void my_direct_compression_start(void);
void my_direct_compression_stop(void);
bool my_direct_compression_enabled(void);
int my_bg_comp_workers_init(void);
void my_bg_comp_workers_exit(void);
void my_bg_compression_maybe_wake(struct zone *zone, struct p_zone *pzone);
/* Called before the local pass at low free space, or after a local miss.
 * Caller holds no PCP/buddy lock. A batch may replenish the dirty free list
 * and returns at most one unprepared (refcount-zero) frame to the caller.
 */
struct page *my_direct_compress_alloc(struct zone *preferred_zone,
		struct zone *zone, unsigned int order, gfp_t gfp,
		int migratetype, int local_cpu);
/* Called while the allocation CPU is pinned. Advisory, lockless free count. */
bool my_direct_compression_should_refill(struct zone *zone, unsigned int order,
		gfp_t gfp, int migratetype, int cpu);
bool my_direct_reuse_candidate(struct page *page, int migratetype);
struct page *my_prepare_direct_reuse(struct page *page);

/* Module-only local allocation helpers implemented in mm/page_alloc.c. */
int my_pool_get_normal_pzones(struct p_zone **owners,
			      unsigned long *managed, unsigned int nr);
struct page *my_pool_alloc_local_page(struct p_zone *pzone);
bool my_pool_page_is_local(struct p_zone *pzone, struct page *page);

/* A successful compress call returns one object reference. Its ID is the
 * first minimum unit of its buddy block. The producer owns the local codec
 * context and temporary output buffer; PTE publication transfers this ref.
 */
struct comp_pool *my_pool_get(int cpu);
int my_pool_compress_page(struct comp_pool *pool, struct page *page,
			  unsigned long *slot, size_t *compressed_size);
int my_pool_decompress_page(struct comp_pool *pool, unsigned long slot,
			    struct page *page);
/* Producer only: charge a private READY slot before publishing its PTE.
 * The original folio must remain locked and isolated. The last slot put
 * releases the charge and the retained objcg reference.
 */
int my_pool_charge_slot(struct comp_pool *pool, unsigned long slot,
			struct folio *folio);
bool my_pool_get_slot(struct comp_pool *pool, unsigned long slot);
void my_pool_put_slot(struct comp_pool *pool, unsigned long slot);
bool my_pool_is_full(struct comp_pool *pool);

#endif /* _MODULE_BUDDY_POOL_H */



