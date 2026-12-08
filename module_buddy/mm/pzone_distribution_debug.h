#ifndef _PZONE_DISTRIBUTION_DEBUG_H
#define _PZONE_DISTRIBUTION_DEBUG_H

/*
 * One-shot diagnostic for module_buddy's existing per-CPU buddy zones.
 *
 * Include this file from module_buddy/mm/page_alloc.c AFTER <linux/pzone.h>.
 * Call my_debug_dump_pzone_distribution(zone) immediately after
 * my_move_zone_to_pzones(zone) in my_pzone_init().
 *
 * The function does not change allocation/free behavior. It briefly takes
 * each pzone's existing locks to read a consistent per-pzone snapshot, and
 * never performs printk while holding a pzone lock.
 */

#include <linux/mm.h>
#include <linux/percpu.h>
#include <linux/printk.h>
#include <linux/spinlock.h>
#include <linux/pzone.h>

static void my_debug_dump_pzone_distribution(struct zone *zone)
{
    struct p_zone __percpu *pzones = READ_ONCE(zone->pzones);
    unsigned long total_clean = 0;
    unsigned long total_dirty = 0;
    unsigned int empty_pzones = 0;
    unsigned int mismatches = 0;
    int nid = zone_to_nid(zone);
    int step;

    if (!pzones) {
        pr_err("pzone-dist: nid=%d zone=%s pzones=NULL\n", nid, zone->name);
        return;
    }

    pr_info("pzone-dist: BEGIN nid=%d zone=%s start_pfn=%lu spanned=%lu managed=%lu active=%d\n",
            nid, zone->name, zone->zone_start_pfn, zone->spanned_pages,
            zone_managed_pages(zone), my_zone_pzone_active(zone));

    for (step = 0; step < MY_CPUS_PER_NODE; step++) {
        int cpu = my_pzone_node_first_cpu(nid) + step;
        struct p_zone *pzone = per_cpu_ptr(pzones, cpu);
        unsigned long flags;
        unsigned long recorded_clean;
        unsigned long calculated_clean = 0;
        unsigned long order0_blocks;
        unsigned long dirty, calculated_dirty = 0;
        unsigned long all_orders = 0;
        unsigned long type_orders[MIGRATE_TYPES] = { 0 };
        unsigned long special_orders = 0;
        bool inconsistent = false;
        int order, mt;

        spin_lock_irqsave(&pzone->p_free_lock, flags);
        recorded_clean = pzone->p_nr_free_pages;
        order0_blocks = pzone->p_free_area[0].nr_free;

        for (order = 0; order <= MAX_ORDER; order++) {
            struct free_area *area = &pzone->p_free_area[order];
            bool any_type = false;

            calculated_clean += area->nr_free << order;

            if (area->nr_free && order < BITS_PER_LONG)
                all_orders |= 1UL << order;

            for (mt = 0; mt < MIGRATE_TYPES; mt++) {
                if (list_empty(&area->free_list[mt]))
                    continue;

                any_type = true;
                if (order < BITS_PER_LONG)
                    type_orders[mt] |= 1UL << order;
            }

            /* Check whether the block counter and list emptiness disagree. */
            if (!!area->nr_free != any_type)
                inconsistent = true;
        }
        spin_unlock_irqrestore(&pzone->p_free_lock, flags);

        spin_lock_irqsave(&pzone->p_dirty_lock, flags);
        dirty = pzone->p_nr_dirty_pages;
        for (order = 0; order <= MAX_ORDER; order++) {
            struct free_area *area = &pzone->p_dirty_area[order];
            bool any_type = false;

            calculated_dirty += area->nr_free << order;
            for (mt = 0; mt < MIGRATE_TYPES; mt++) {
                if (!list_empty(&area->free_list[mt])) {
                    any_type = true;
                    if (mt >= MIGRATE_PCPTYPES)
                        inconsistent = true;
                }
            }
            if (!!area->nr_free != any_type ||
                !!area->nr_free != !!(pzone->p_dirty_orders & BIT(order)))
                inconsistent = true;
        }
        if (calculated_dirty != dirty)
            inconsistent = true;
        spin_unlock_irqrestore(&pzone->p_dirty_lock, flags);

        for (mt = MIGRATE_PCPTYPES; mt < MIGRATE_TYPES; mt++)
            special_orders |= type_orders[mt];

        if (recorded_clean != calculated_clean || inconsistent ||
            pzone->cpu != cpu)
            mismatches++;
        if (!recorded_clean)
            empty_pzones++;

        total_clean += recorded_clean;
        total_dirty += dirty;

        pr_info("pzone-dist: nid=%d zone=%s cpu=%d owner_field=%d clean=%lu calculated=%lu dirty=%lu order0_blocks=%lu all=0x%lx movable=0x%lx reclaim=0x%lx unmovable=0x%lx special=0x%lx mismatch=%d\n",
                nid, zone->name, cpu, pzone->cpu,
                recorded_clean, calculated_clean, dirty, order0_blocks,
                all_orders,
                type_orders[MIGRATE_MOVABLE],
                type_orders[MIGRATE_RECLAIMABLE],
                type_orders[MIGRATE_UNMOVABLE],
                special_orders,
                recorded_clean != calculated_clean || inconsistent ||
                    pzone->cpu != cpu);
    }

    pr_info("pzone-dist: END nid=%d zone=%s total_clean=%lu total_dirty=%lu empty_pzones=%u mismatches=%u\n",
            nid, zone->name, total_clean, total_dirty,
            empty_pzones, mismatches);
}

#endif /* _PZONE_DISTRIBUTION_DEBUG_H */


