// SPDX-License-Identifier: GPL-2.0

#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/calclock.h>
#include "perlru/init.h"
#include "mm/pool.h"
#include "mm/comp_pte.h"
#include <linux/memcontrol.h>

#include "mm/comp_mapping.h"
extern struct page *(*conn_rmqueue)(struct zone *preferred_zone,
                                    struct zone *zone,
                                    unsigned int order,
                                    gfp_t gfp_flags,
                                    unsigned int alloc_flags,
                                    int migratetype);

extern struct page *my_rmqueue(struct zone *preferred_zone,
                               struct zone *zone,
                               unsigned int order,
                               gfp_t gfp_flags,
                               unsigned int alloc_flags,
                               int migratetype);

extern void (*conn_free_pcppages_bulk)(struct zone *zone,
                                       int count,
                                       struct per_cpu_pages *pcp,
                                       int pindex);

extern void my_free_pcppages_bulk(struct zone *zone,
                                  int count,
                                  struct per_cpu_pages *pcp,
                                  int pindex);

typedef int __bitwise fpi_t;

/* Prepared-page free hook; uses existing kernel free-path entry points. */
extern bool (*conn_defer_free_page)(struct page *page, unsigned int order,
                                    int migratetype, fpi_t fpi_flags);
extern bool my_defer_free_page_kernel(struct page *page, unsigned int order,
                                      int migratetype, fpi_t fpi_flags);
extern void my_pzone_stop_dirty(void);

extern void (*__conn_free_one_page)(struct page *page,
                                    unsigned long pfn,
                                    struct zone *zone,
                                    unsigned int order,
                                    int migratetype,
                                    fpi_t fpi_flags);

extern void __my_free_one_page(struct page *page,
                               unsigned long pfn,
                               struct zone *zone,
                               unsigned int order,
                               int migratetype,
                               fpi_t fpi_flags);

extern int my_pzone_init(void);
extern void my_pzone_exit(void);

extern bool (*__conn_zone_watermark_ok)(struct zone *zone,
                                        unsigned int order,
                                        unsigned long mark,
                                        int highest_zoneidx,
                                        unsigned int alloc_flags,
                                        long free_pages);

extern bool __my_zone_watermark_ok(struct zone *zone,
                                   unsigned int order,
                                   unsigned long mark,
                                   int highest_zoneidx,
                                   unsigned int alloc_flags,
                                   long free_pages);

extern struct folio *(*__conn_folio_alloc)(gfp_t gfp, unsigned int order, int preferred_nid,
		nodemask_t *nodemask);
extern struct folio *__my_folio_alloc(gfp_t gfp, unsigned int order, int preferred_nid,
		nodemask_t *nodemask);

extern vm_fault_t (*conn_handle_pte_fault)(struct vm_fault *vmf);
extern vm_fault_t my_handle_pte_fault(struct vm_fault *vmf);

/* Existing kernel hook; no new kernel changes in this module-only patch. */
extern vm_fault_t (*conn_do_huge_pmd_anonymous_page)(struct vm_fault *vmf);
extern vm_fault_t my_do_huge_pmd_anonymous_page(struct vm_fault *vmf);
extern void my_thp_print_zero_stats(void);

extern void (*conn_free_unref_page_list)(struct list_head *list);
extern void my_free_unref_page_list(struct list_head *list);

extern void (*conn_free_unref_page)(struct page *page, unsigned int order);
extern void my_free_unref_page(struct page *page, unsigned int order);

void move_to_folios_to_percpu_lruvec(void) ;


extern int conn_alloc_mem_cgroup_per_node_info;

extern bool (*folio_matches_lruvec_module)(struct folio *folio,
                        struct lruvec *lruvec);
extern bool _m_folio_matches_lruvec(struct folio *folio,
                struct lruvec *lruvec);
struct lruvec *module_mem_cgroup_lruvec(struct mem_cgroup *memcg,
                                               struct pglist_data *pgdat,
                                               int cpu);

extern bool conn_zone_lock;

extern int (*conn_rmqueue_bulk)(struct zone *zone, unsigned int order,
			unsigned long count, struct list_head *list,
			int migratetype, unsigned int alloc_flags);

extern int my_rmqueue_bulk(struct zone *zone, unsigned int order,
			unsigned long count, struct list_head *list,
			int migratetype, unsigned int alloc_flags);

extern unsigned long (*conn_zap_pte_range)(struct mmu_gather *tlb,
				struct vm_area_struct *vma, pmd_t *pmd,
				unsigned long addr, unsigned long end,
				struct zap_details *details);
extern unsigned long my_zap_pte_range(struct mmu_gather *tlb,
				struct vm_area_struct *vma, pmd_t *pmd,
				unsigned long addr, unsigned long end,
				struct zap_details *details);

extern unsigned long
(*conn_copy_nonpresent_pte)(struct mm_struct *dst_mm, struct mm_struct *src_mm,
		pte_t *dst_pte, pte_t *src_pte, struct vm_area_struct *dst_vma,
		struct vm_area_struct *src_vma, unsigned long addr, int *rss);
extern unsigned long
my_copy_nonpresent_pte(struct mm_struct *dst_mm, struct mm_struct *src_mm,
		pte_t *dst_pte, pte_t *src_pte, struct vm_area_struct *dst_vma,
		struct vm_area_struct *src_vma, unsigned long addr, int *rss);




extern void my_debug_thp_supply(const char *stage);
void move_to_folios_to_original_lruvec(void);
KTDEC(clear_page);
static int __init buddy_module_init(void)
{
    int ret;

    pr_info("buddy_module start!!!!!!!!!!!\n");

    /* Connect zone-specific hooks before activating individual zones. */
    conn_rmqueue = my_rmqueue;
    conn_free_pcppages_bulk = my_free_pcppages_bulk;
    __conn_free_one_page = __my_free_one_page;
    __conn_zone_watermark_ok = __my_zone_watermark_ok;
    conn_rmqueue_bulk = my_rmqueue_bulk;

    /* Must be installed before any pzone is made active. */
    /* The built-in prepare path ignores the defer hook's result for
     * PCP high orders and special migratetypes. Use a conservative wrapper
     * there; module free entry points call my_defer_free_page directly.
     */
    WRITE_ONCE(conn_defer_free_page, my_defer_free_page_kernel);



    ret = my_pzone_init();
    if (ret)
        goto fail_hooks;

    /* All pzones are now active. Reserve every per-core pool before
     * enabling direct compression. On failure, my_pool_init() returns
     * its partial reservations while the normal free hooks are still active.
     */
my_debug_thp_supply("BEFORE_POOL");

    ret = my_pool_init();
    if (ret) {
        my_pzone_stop_dirty();
        my_pzone_exit();
        goto fail_hooks;
    }
my_debug_thp_supply("AFTER_POOL");

    /* Stage 3a: validate logical entries and the reserved PTE type.
     * No user page table is changed; all temporary slot refs are released.
     */
//    ret = my_comp_pte_init();
//    if (ret) {
//        my_pool_exit();
//        my_pzone_stop_dirty();
//        my_pzone_exit();
//        goto fail_hooks;
//    }

    init_node_infos();
    move_to_folios_to_percpu_lruvec();
    conn_alloc_mem_cgroup_per_node_info = 1;
    folio_matches_lruvec_module = _m_folio_matches_lruvec;
    mem_cgroup_lruvec_module = module_mem_cgroup_lruvec;

    /* Per-CPU compression workers start idle and are woken by low free pages. */
    ret = my_bg_comp_workers_init();
    if (ret) {
        my_direct_compression_stop();
        conn_alloc_mem_cgroup_per_node_info = 0;
        folio_matches_lruvec_module = NULL;
        mem_cgroup_lruvec_module = NULL;
        move_to_folios_to_original_lruvec();
        my_pool_exit();
        my_pzone_stop_dirty();
        my_pzone_exit();
        goto fail_hooks;
    }

    ktprint(0, clear_page);
    ktreset(clear_page);
    pr_info("buddy_module: hooks connected\n");

    /* All zones are ready before connecting top-level entry hooks. */
    conn_zone_lock = 1;
    WRITE_ONCE(__conn_folio_alloc, __my_folio_alloc);
    WRITE_ONCE(conn_handle_pte_fault, my_handle_pte_fault);
    WRITE_ONCE(conn_free_unref_page_list, my_free_unref_page_list);
    WRITE_ONCE(conn_free_unref_page, my_free_unref_page);

    conn_zap_pte_range = my_zap_pte_range;
    conn_copy_nonpresent_pte = my_copy_nonpresent_pte;

    /* Publish the THP hook only after all allocator and LRU hooks are ready.
     * The existing raw kernel hook does not protect concurrent module unload.
     */
    WRITE_ONCE(conn_do_huge_pmd_anonymous_page, my_do_huge_pmd_anonymous_page);

    /* Compression remains disabled until explicitly enabled at runtime. */
    return 0;

fail_hooks:
    conn_defer_free_page = NULL;
    conn_free_unref_page_list = NULL;
    conn_free_unref_page = NULL;
    conn_handle_pte_fault = NULL;
    __conn_folio_alloc = NULL;
    __conn_zone_watermark_ok = NULL;
    __conn_free_one_page = NULL;
    conn_free_pcppages_bulk = NULL;
    conn_rmqueue_bulk = NULL;
    conn_rmqueue = NULL;

    printk(KERN_ERR "[%s] error!!!!!!!\n", __func__);
    return ret;
}

KTDEC(__my_alloc_pages);
KTDEC(my_get_page_from_freelist__1);
KTDEC(__alloc_pages_slowpath);
KTDEC(rmqueue);
KTDEC(rmqueue_pcplist);
KTDEC(rmqueue_buddy);

KTDEC(prep_new_page);
KTDEC(my_post_alloc_hook);
KTDEC(prep_compound_page);
KTDEC(set_page_pfmemalloc);
KTDEC(clear_page_pfmemalloc);
KTDEC(my_post_alloc_hook__0);
KTDEC(my_post_alloc_hook__1);
KTDEC(my_post_alloc_hook__2);
KTDEC(my_post_alloc_hook__3);
KTDEC(my_post_alloc_hook__4);
KTDEC(my_post_alloc_hook__5);
KTDEC(kmap_local_page);
KTDEC(my_post_alloc_hook__6);
KTDEC(my_post_alloc_hook__7);

KTDEC(my_handle_pte_fault);

KTDEC(my_do_anonymous_page);
KTDEC(vma_alloc_zeroed_movable_folio);
KTDEC(folio_add_lru_vma);
KTDEC(folio_lruvec_relock_irqsave);
KTDEC(spinlock__lruvec_lru_lock);

KTDEC(my_do_anonymous_page__1);
KTDEC(my_do_anonymous_page__2);
KTDEC(my_do_anonymous_page__3);
KTDEC(spinlock__ptl);
KTDEC(my_do_anonymous_page__4);
KTDEC(my_do_anonymous_page__5);
KTDEC(my_do_anonymous_page__6);
KTDEC(my_do_anonymous_page__7);
KTDEC(my_do_anonymous_page__8);
KTDEC(spinlock__pzone_lock_free);
KTDEC(my_defer_free_page);
KTDEC(my_zero_page_block);
KTDEC(__my_alloc_pages__0);
KTDEC(__my_alloc_pages__1);
KTDEC(__my_alloc_pages__2);
KTDEC(__my_alloc_pages__3);
KTDEC(prepare_alloc_pages__1);
KTDEC(prepare_alloc_pages__2);
KTDEC(prepare_alloc_pages__3);
KTDEC(prepare_alloc_pages__4);



extern atomic_t cpu_cnt[256];
KTDEC(spinlock__remote_zone);
KTDEC(spinlock__remote_zone2);
KTDEC(compress_time);
static void __exit buddy_module_exit(void)
{
    /* Stop new THP hook entries before allocator teardown. The existing
     * kernel ABI does not wait for in-flight callbacks; as with the other
     * raw hooks, concurrent unload is not supported by this patch.
     */
    WRITE_ONCE(conn_do_huge_pmd_anonymous_page, NULL);
    my_thp_print_zero_stats();
    my_debug_thp_supply("AFTER_STRESS");
    my_direct_compression_stop();
    my_bg_comp_workers_exit();

    /* All compression producers have stopped. Keep the pools, fault,
     * copy, zap, allocator and LRU hooks live while restoring every
     * remaining compressed mapping. The drain retries until a clean
     * scan and zero occupied/charged slots; it must not return early.
     */
    my_comp_drain_all();

    /* Preserve the existing allocator/LRU teardown sequence. Mapping
     * drain alone does not synchronize the lifetime of raw hook pointers.
     */
    my_pool_exit();

    /* Stop new top-level hook entries before restoring any zone. */
	conn_zap_pte_range = NULL;
	conn_copy_nonpresent_pte = NULL;
    WRITE_ONCE(conn_free_unref_page, NULL);
    WRITE_ONCE(conn_free_unref_page_list, NULL);
    WRITE_ONCE(conn_handle_pte_fault, NULL);
    WRITE_ONCE(__conn_folio_alloc, NULL);
    conn_zone_lock = 0;
//    int i;
//    for (i = 0; i < 256; i++) {
//        pr_cont("%d ", atomic_read(&cpu_cnt[i]));
//        if (i && i % 8 == 0)
//            pr_cont("\n");
//    }
    is_module_lruvec = false;
    conn_alloc_mem_cgroup_per_node_info = 0;
    folio_matches_lruvec_module = NULL;
    mem_cgroup_lruvec_module = NULL;
    move_to_folios_to_original_lruvec();

    /*
     * Keep the hooks connected while zones are restored one at a time.
     * my_pzone_exit() marks each zone inactive before restoring its
     * per-CPU buddy lists to zone->free_area.
     */
    my_pzone_stop_dirty();
    my_pzone_exit();
    conn_defer_free_page = NULL;

    conn_rmqueue_bulk = NULL;
    __conn_zone_watermark_ok = NULL;
    __conn_free_one_page = NULL;
    conn_free_pcppages_bulk = NULL;
    conn_rmqueue = NULL;

    ktprint(0, my_handle_pte_fault);

    ktprint(0, my_do_anonymous_page);
    ktprint(1, my_do_anonymous_page__1);
    ktprint(1, my_do_anonymous_page__2);
    ktprint(1, my_do_anonymous_page__3);
    ktprint(2, spinlock__ptl);
    ktprint(1, my_do_anonymous_page__4);
    ktprint(1, my_do_anonymous_page__5);
    ktprint(1, my_do_anonymous_page__6);
    ktprint(1, my_do_anonymous_page__7);
    ktprint(1, my_do_anonymous_page__8);
    ktprint(1, vma_alloc_zeroed_movable_folio);
    ktprint(2, __my_alloc_pages);
    ktprint(3, __my_alloc_pages__0);
    ktprint(3, __my_alloc_pages__1);
    ktprint(4, prepare_alloc_pages__1);
    ktprint(4, prepare_alloc_pages__2);
    ktprint(4, prepare_alloc_pages__3);
    ktprint(4, prepare_alloc_pages__4);
    ktprint(3, __my_alloc_pages__2);
    ktprint(3, __my_alloc_pages__3);
    ktprint(3, my_get_page_from_freelist__1);
    ktprint(4, rmqueue);
    ktprint(5, rmqueue_pcplist);
    ktprint(5, rmqueue_buddy);
    ktprint(4, prep_new_page);
    ktprint(5, my_post_alloc_hook);
    ktprint(6, my_post_alloc_hook__0);
    ktprint(6, my_post_alloc_hook__1);
    ktprint(6, my_post_alloc_hook__2);
    ktprint(6, my_post_alloc_hook__3);
    ktprint(6, my_post_alloc_hook__4);
    ktprint(6, my_post_alloc_hook__5);
    ktprint(7, kmap_local_page);
    ktprint(7, clear_page);
    ktprint(6, my_post_alloc_hook__6);
    ktprint(6, my_post_alloc_hook__7);
    ktprint(5, prep_compound_page);
    ktprint(5, set_page_pfmemalloc);
    ktprint(5, clear_page_pfmemalloc);
    ktprint(3, __alloc_pages_slowpath);

    ktprint(1, folio_add_lru_vma);
    ktprint(2, folio_lruvec_relock_irqsave);
    ktprint(3, spinlock__lruvec_lru_lock);

    ktprint(0, my_defer_free_page);
    ktprint(1, spinlock__pzone_lock_free);
    ktprint(1, my_zero_page_block);
    ktprint(2, clear_page);

    ktprint(0, spinlock__remote_zone);
    ktprint(0, spinlock__remote_zone2);
    ktprint(0, compress_time);

    pr_info("buddy_module exit!!!!!!!!!!!\n");
}

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Per-core buddy allocator using zone->pzones");
module_init(buddy_module_init);
module_exit(buddy_module_exit);














