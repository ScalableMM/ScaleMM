#ifndef _PZONE_H
#define _PZONE_H

#include <linux/mm.h>
#include <linux/memcontrol.h>
#include "../../mm/page_reporting.h"

//#define MY_NODES              1
//#define MY_CPUS_PER_NODE      10
//#define MY_TOTAL_CPUS         10
#define MY_NODES              2
#define MY_CPUS_PER_NODE      128
#define MY_TOTAL_CPUS         256

#define MY_OWNER_SHIFT         NR_PAGEFLAGS
#define MY_OWNER_BITS          (LRU_REFS_PGOFF - NR_PAGEFLAGS)
#define MY_OWNER_VALUE_MASK    ((1UL << MY_OWNER_BITS) - 1)
#define MY_OWNER_MASK          (MY_OWNER_VALUE_MASK << MY_OWNER_SHIFT)

#define MY_OWNER_VALID_BIT    (1UL << (MY_OWNER_BITS - 1))
#define MY_OWNER_CPU_MASK     (MY_OWNER_VALID_BIT - 1)
#define MY_OWNER_NONE         -1

static inline int my_pzone_node_first_cpu(int nid)
{
    return nid * MY_CPUS_PER_NODE;
}

static inline bool my_pzone_valid_nid(int nid)
{
    return nid >= 0 && nid < MY_NODES;
}

static inline bool my_zone_pzone_active(const struct zone *zone)
{
    return smp_load_acquire(&zone->pzone_active);
}

static inline void my_zone_pzone_set_active(struct zone *zone)
{
    smp_store_release(&zone->pzone_active, true);
}

static inline void my_zone_pzone_set_inactive(struct zone *zone)
{
    smp_store_release(&zone->pzone_active, false);
}

static inline bool my_pzone_cpu_belongs_to_node(int cpu, int nid)
{
    int first = my_pzone_node_first_cpu(nid);

    return cpu >= first && cpu < first + MY_CPUS_PER_NODE;
}

struct p_zone {
    spinlock_t p_free_lock;
    struct free_area p_free_area[MAX_ORDER + 1];
    unsigned long p_nr_free_pages;
    int cpu;

    /* Dirty blocks of any order are NOT PageBuddy and are not on PCP. */
    spinlock_t p_dirty_lock;
    struct free_area p_dirty_area[MAX_ORDER + 1];
    unsigned long p_nr_dirty_pages; /* base pages, not blocks */
    unsigned long p_dirty_orders;   /* protected by p_dirty_lock */
    atomic_long_t p_nr_zeroing_pages; /* detached, not allocatable yet */
    struct zone *p_original_zone;

    /* Low-frequency diagnostics, collected per owner pzone. */
//    atomic64_t p_background_zeroed;
//    atomic64_t p_foreground_zeroed;
//    atomic64_t p_worker_runs;
};


static struct p_zone __percpu *my_zone_pzones(struct zone *zone)
{
    if (!my_zone_pzone_active(zone))
        return NULL;

    return READ_ONCE(zone->pzones);
}



static inline unsigned int my_page_owner_cpu(struct page *page)
{
    unsigned long owner;

    owner = (READ_ONCE(page->flags) >> MY_OWNER_SHIFT) &
            MY_OWNER_VALUE_MASK;

    if (!(owner & MY_OWNER_VALID_BIT))
        return MY_OWNER_NONE;

    return owner & MY_OWNER_CPU_MASK;
}

static inline unsigned int my_folio_owner_cpu(struct folio *folio)
{
    struct page *page = folio_page(folio, 0);
    return my_page_owner_cpu(page);
}

static inline void my_set_page_owner_cpu(struct page *page, unsigned int cpu)
{
    unsigned long flags;
    unsigned long owner;

    VM_BUG_ON(cpu >= MY_TOTAL_CPUS);

    owner = MY_OWNER_VALID_BIT | cpu;

    flags = READ_ONCE(page->flags);
    flags &= ~MY_OWNER_MASK;
    flags |= owner << MY_OWNER_SHIFT;
    WRITE_ONCE(page->flags, flags);
}

static inline void my_clear_page_owner_cpu(struct page *page)
{
    unsigned long flags;

    flags = READ_ONCE(page->flags);
    flags &= ~MY_OWNER_MASK;
    WRITE_ONCE(page->flags, flags);
}

static void my_set_order_owner_cpu(struct page *page,
                                             unsigned int order,
                                             unsigned int cpu)
{
    unsigned long i;

    for (i = 0; i < (1UL << order); i++)
        my_set_page_owner_cpu(page + i, cpu);
}

/*
 * Fixed home CPU for every page, including pages already allocated.
 * One CPU slot is stored for each MAX_ORDER-aligned PFN range so that
 * a buddy block never spans two owners. All other bounds come from zone.
 */
extern u8 *my_zone_owner_slots[MY_NODES][MAX_NR_ZONES];

static unsigned int my_owner_cpu_for_pfn(struct zone *zone,
                                        unsigned long pfn)
{
    const int nid = zone_to_nid(zone);
    u8 *owner_slots;
    unsigned long index;

    VM_BUG_ON(!my_pzone_valid_nid(nid));
    VM_BUG_ON(pfn < zone->zone_start_pfn);
    VM_BUG_ON(pfn - zone->zone_start_pfn >= zone->spanned_pages);

    owner_slots = READ_ONCE(my_zone_owner_slots[nid][zone_idx(zone)]);
    VM_BUG_ON(!owner_slots);

    index = (pfn >> MAX_ORDER) -
            (zone->zone_start_pfn >> MAX_ORDER);

    return my_pzone_node_first_cpu(nid) + READ_ONCE(owner_slots[index]);
}

static unsigned int __maybe_unused my_free_owner_cpu(struct zone *zone,
                                      struct page *page,
                                      unsigned long pfn,
                                      unsigned int order)
{
    /*
     * The PFN mapping is authoritative; do not choose an owner from the
     * CPU performing the free or from a stale owner tag in page->flags.
     */
    unsigned int owner_cpu = my_owner_cpu_for_pfn(zone, pfn);

    /*
     * An order-0 page needs its tag set only if it differs.
     * For a higher-order block, also stamp every tail page so later buddy
     * splits and the owner checks in the merge path remain consistent.
     */
    if (order || my_page_owner_cpu(page) != owner_cpu)
        my_set_order_owner_cpu(page, order, owner_cpu);

    return owner_cpu;
}





static __maybe_unused void my_pzone_init_one(struct p_zone *pzone, int cpu)
{
    int order;
    int mt;

    memset(pzone, 0, sizeof(*pzone));
    spin_lock_init(&pzone->p_free_lock);
    spin_lock_init(&pzone->p_dirty_lock);
    pzone->cpu = cpu;

    for (order = 0; order <= MAX_ORDER; order++) {
        pzone->p_free_area[order].nr_free = 0;
        for (mt = 0; mt < MIGRATE_TYPES; mt++)
            INIT_LIST_HEAD(&pzone->p_free_area[order].free_list[mt]);
    }

    for (order = 0; order <= MAX_ORDER; order++) {
        pzone->p_dirty_area[order].nr_free = 0;
        for (mt = 0; mt < MIGRATE_TYPES; mt++)
            INIT_LIST_HEAD(&pzone->p_dirty_area[order].free_list[mt]);
    }
    atomic_long_set(&pzone->p_nr_zeroing_pages, 0);

//    atomic64_set(&pzone->p_background_zeroed, 0);
//    atomic64_set(&pzone->p_foreground_zeroed, 0);
//    atomic64_set(&pzone->p_worker_runs, 0);
}

/* A lockless counter check is only a hint; allocation requires p_free_lock. */
static inline bool my_pzone_check_free_pages(const struct p_zone *pzone,
                                            unsigned int order)
{
    return READ_ONCE(pzone->p_nr_free_pages) >= (1UL << order);
}

static void my_pzone_add_locked(struct p_zone *pzone, struct page *page,
                                unsigned int order, int migratetype,
                                bool tail)
{
    struct free_area *area = &pzone->p_free_area[order];

    if (tail)
        list_add_tail(&page->buddy_list, &area->free_list[migratetype]);
    else
        list_add(&page->buddy_list, &area->free_list[migratetype]);

    area->nr_free++;
    WRITE_ONCE(pzone->p_nr_free_pages,
               pzone->p_nr_free_pages + (1UL << order));
}

//#ifdef CONFIG_PAGE_REPORTING
//DECLARE_STATIC_KEY_FALSE(page_reporting_enabled);
//extern unsigned int page_reporting_order;
//void __page_reporting_notify(void);
//
//static inline bool page_reported(struct page *page)
//{
//      return static_branch_unlikely(&page_reporting_enabled) &&
//             PageReported(page);
//}
//
///**
// * page_reporting_notify_free - Free page notification to start page processing
// *
// * This function is meant to act as a screener for __page_reporting_notify
// * which will determine if a give zone has crossed over the high-water mark
// * that will justify us beginning page treatment. If we have crossed that
// * threshold then it will start the process of pulling some pages and
// * placing them in the batch list for treatment.
// */
//static inline void page_reporting_notify_free(unsigned int order)
//{
//      /* Called from hot path in __free_one_page() */
//      if (!static_branch_unlikely(&page_reporting_enabled))
//              return;
//
//      /* Determine if we have crossed reporting threshold */
//      if (order < page_reporting_order)
//              return;
//
//      /* This will add a few cycles, but should be called infrequently */
//      __page_reporting_notify();
//}
//#else /* CONFIG_PAGE_REPORTING */
//#define page_reported(_page)  false
//
//static inline void page_reporting_notify_free(unsigned int order)
//{
//}
//#endif /* CONFIG_PAGE_REPORTING */

static void my_pzone_del_locked(struct p_zone *pzone, struct page *page,
                                unsigned int order)
{
    if (page_reported(page))
        __ClearPageReported(page);

    list_del(&page->buddy_list);
    __ClearPageBuddy(page);
    set_page_private(page, 0);
    pzone->p_free_area[order].nr_free--;
    WRITE_ONCE(pzone->p_nr_free_pages,
               pzone->p_nr_free_pages - (1UL << order));
}


extern int __maybe_unused bad_range(struct zone *zone, struct page *page);
inline void set_buddy_order(struct page *page, unsigned int order);

static void my_pzone_expand_locked(struct zone *zone,
                                   struct p_zone *pzone,
                                   struct page *page, int low, int high,
                                   int migratetype)
{
    unsigned long size = 1UL << high;

    while (high > low) {
        high--;
        size >>= 1;

        VM_BUG_ON_PAGE(bad_range(zone, &page[size]),
                       &page[size]);

        if (set_page_guard(zone, &page[size], high, migratetype))
            continue;

        my_pzone_add_locked(pzone, &page[size],
                            high, migratetype, false);

        set_buddy_order(&page[size], high);
    }
}


inline void set_pcppage_migratetype(struct page *page, int migratetype);

static struct page *
my_pzone_rmqueue_smallest_locked(struct zone *zone,
                                 struct p_zone *pzone,
                                 unsigned int order,
                                 int migratetype)
{
    unsigned int current_order;

    for (current_order = order;
         current_order <= MAX_ORDER;
         current_order++) {
        struct free_area *area =
            &pzone->p_free_area[current_order];
        struct page *page;

        page = list_first_entry_or_null(
                    &area->free_list[migratetype],
                    struct page, buddy_list);

        if (!page)
            continue;

        my_pzone_del_locked(pzone, page, current_order);

        my_pzone_expand_locked(zone, pzone,
                               page, order,
                               current_order,
                               migratetype);

        set_pcppage_migratetype(page, migratetype);

//        trace_mm_page_alloc_zone_locked(
//                page, order, migratetype,
//                pcp_allowed_order(order) &&
//                migratetype < MIGRATE_PCPTYPES);

        return page;
    }

    return NULL;
}

#ifdef CONFIG_MMU
#define ALLOC_OOM               0x08
#else
#define ALLOC_OOM               ALLOC_NO_WATERMARKS
#endif

#define ALLOC_NON_BLOCK          0x10 /* Caller cannot block. Allow access
                                       * to 25% of the min watermark or
                                       * 62.5% if __GFP_HIGH is set.
                                       */
#define ALLOC_MIN_RESERVE        0x20 /* __GFP_HIGH set. Allow access to 50%
                                       * of the min watermark.
                                       */
#define ALLOC_CPUSET             0x40 /* check for correct cpuset */
#define ALLOC_CMA                0x80 /* allow allocations from CMA areas */
#ifdef CONFIG_ZONE_DMA32
#define ALLOC_NOFRAGMENT        0x100 /* avoid mixing pageblock types */
#else
#define ALLOC_NOFRAGMENT          0x0
#endif
#define ALLOC_HIGHATOMIC        0x200 /* Allows access to MIGRATE_HIGHATOMIC */
#define ALLOC_KSWAPD            0x800 /* allow waking of kswapd, __GFP_KSWAPD_RECLAIM set */

int find_suitable_fallback(struct free_area *area, unsigned int order,
                        int migratetype, bool only_stealable, bool *can_steal);

static struct page *
my_pzone_rmqueue_fallback_locked(struct zone *zone,
                                 struct p_zone *pzone,
                                 unsigned int order,
                                 int start_migratetype,
                                 unsigned int alloc_flags)
{
    unsigned int current_order;

    if (start_migratetype >= MIGRATE_PCPTYPES)
        return NULL;

    /* Reuse smaller fallback blocks before splitting larger blocks. */
    for (current_order = order;
         current_order <= MAX_ORDER;
         current_order++) {
        struct free_area *area =
            &pzone->p_free_area[current_order];
        struct page *page;
        int fallback_mt;
        bool can_steal;

        fallback_mt =
            find_suitable_fallback(area,
                                   current_order,
                                   start_migratetype,
                                   false,
                                   &can_steal);

        if (fallback_mt < 0)
            continue;

        page = list_first_entry_or_null(
                    &area->free_list[fallback_mt],
                    struct page, buddy_list);

        if (!page)
            continue;

        my_pzone_del_locked(pzone, page, current_order);

        my_pzone_expand_locked(zone, pzone,
                               page, order,
                               current_order,
                               fallback_mt);

        set_pcppage_migratetype(page, fallback_mt);

//        trace_mm_page_alloc_extfrag(
//                page, order, current_order,
//                start_migratetype, fallback_mt);
//
//        trace_mm_page_alloc_zone_locked(
//                page, order, fallback_mt,
//                pcp_allowed_order(order) &&
//                fallback_mt < MIGRATE_PCPTYPES);

        return page;
    }

    return NULL;
}

static __maybe_unused struct page *my_pzone_rmqueue_locked(struct zone *zone,
                                             struct p_zone *pzone,
                                             unsigned int order,
                                             int migratetype,
                                             unsigned int alloc_flags)
{
    struct page *page;

#ifdef CONFIG_CMA
    if ((alloc_flags & ALLOC_CMA) &&
        zone_page_state(zone, NR_FREE_CMA_PAGES) >
        zone_page_state(zone, NR_FREE_PAGES) / 2) {
        page = my_pzone_rmqueue_smallest_locked(zone, pzone, order,
                                                MIGRATE_CMA);
        if (page)
            return page;
    }
#endif

    page = my_pzone_rmqueue_smallest_locked(zone, pzone, order,
                                            migratetype);
    if (page)
        return page;

#ifdef CONFIG_CMA
    if (alloc_flags & ALLOC_CMA) {
        page = my_pzone_rmqueue_smallest_locked(zone, pzone, order,
                                                MIGRATE_CMA);
        if (page)
            return page;
    }
#endif

    return my_pzone_rmqueue_fallback_locked(zone, pzone, order,
                                             migratetype, alloc_flags);
}

static int my_pzone_start_cpu(int nid, int request_cpu)
{
    return my_pzone_node_first_cpu(nid) +
           (request_cpu % MY_CPUS_PER_NODE);
}

/* Advisory availability only. Actual rmqueue revalidates under p_free_lock.
 * Do not traverse list nodes or acquire remote locks in a watermark check.
 */
static inline bool my_pzone_clean_has_order(const struct p_zone *pzone,
                                            unsigned int order,
                                            unsigned int alloc_flags)
{
    unsigned int o;
    int mt;

    for (o = order; o <= MAX_ORDER; o++) {
        const struct free_area *area = &pzone->p_free_area[o];

        if (!READ_ONCE(area->nr_free))
            continue;
        for (mt = 0; mt < MIGRATE_PCPTYPES; mt++)
            if (!list_empty(&area->free_list[mt]))
                return true;
#ifdef CONFIG_CMA
        if ((alloc_flags & ALLOC_CMA) &&
            !list_empty(&area->free_list[MIGRATE_CMA]))
            return true;
#endif
        if ((alloc_flags & (ALLOC_HIGHATOMIC | ALLOC_OOM)) &&
            !list_empty(&area->free_list[MIGRATE_HIGHATOMIC]))
            return true;
    }
    return false;
}

static __maybe_unused bool my_pzone_has_suitable_page(struct zone *zone,
                                                       unsigned int order,
                                                       unsigned int alloc_flags)
{
    struct p_zone __percpu *pzones = my_zone_pzones(zone);
    int nid = zone_to_nid(zone);
    int start_cpu, step;

    if (!pzones)
        return false;
    start_cpu = my_pzone_start_cpu(nid, raw_smp_processor_id());
    for (step = 0; step < MY_CPUS_PER_NODE; step++) {
        int cpu = my_pzone_node_first_cpu(nid) +
                  ((start_cpu - my_pzone_node_first_cpu(nid) + step) %
                   MY_CPUS_PER_NODE);
        struct p_zone *pzone = per_cpu_ptr(pzones, cpu);

        if (my_pzone_clean_has_order(pzone, order, alloc_flags))
            return true;
    }
    return false;
}

#endif

