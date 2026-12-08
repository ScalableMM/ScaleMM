/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MODULE_BUDDY_COMP_PTE_H
#define _MODULE_BUDDY_COMP_PTE_H

#include <linux/mm.h>

/* Logical entry, not a hardware PTE or a physical page address. */
#define COMP_POOL_BITS 16
#define COMP_SLOT_BITS 32
#define COMP_ENTRY_BITS (COMP_POOL_BITS + COMP_SLOT_BITS)
#define COMP_POOL_MASK ((1UL << COMP_POOL_BITS) - 1)
#define COMP_SLOT_MASK ((1UL << COMP_SLOT_BITS) - 1)
#define COMP_ENTRY_MASK ((1UL << COMP_ENTRY_BITS) - 1)

typedef struct {
	unsigned long val;
} comp_entry_t;

int comp_entry(unsigned int pool_id, unsigned long slot_id, comp_entry_t *entry);
unsigned int comp_pool_id(comp_entry_t entry);
unsigned long comp_slot_id(comp_entry_t entry);
int comp_entry_to_pte(comp_entry_t entry, pte_t *pte);
bool pte_to_comp_entry(pte_t pte, comp_entry_t *entry);
/* Identifies the reserved type, even if the payload is malformed. */
bool is_comp_pte(pte_t pte);

/* These helpers do not read or change an actual page table. A future
 * caller acquiring a reference from an installed PTE MUST hold its PTL
 * and revalidate it first. Keep a reference across any unlocked operation
 * so that the slot cannot be reused. Each successful get needs one put.
 * A newly compressed object already owns one reference from pool.c.
 */
bool comp_entry_get(comp_entry_t entry);
void comp_entry_put(comp_entry_t entry);

/* Init-time tests only; no PTE installation or user-page reclaim. */
int my_comp_pte_init(void);

/* One existing-PTE restore attempt. Caller pins mm_users and holds
 * mmap_lock, but holds no PTL or PTE mapping. No new page tables.
 * 1 = installed, 0 = PTE changed/disappeared, <0 = failure.
 */
int my_comp_restore_pte(struct vm_area_struct *vma, pud_t *pud,
			 pmd_t *pmd, unsigned long address, pte_t orig);

struct comp_scan_stats {
	unsigned long mm_snapshot;
	unsigned long mm_scanned;
	unsigned long mm_gone;
	unsigned long vmas;
	unsigned long ptes;
	unsigned long comp_ptes;
	unsigned long malformed;
	unsigned long bad_tables;
	unsigned long restored;
	unsigned long restore_raced;
	unsigned long restore_oom;
	unsigned long restore_errors;
};

/* One best-effort system-wide restore pass, with mmap_lock held per mm.
 * Use after stopping producers, while all consumer hooks and pools are
 * live. A successful return is NOT proof that all mappings are drained.
 * The caller must inspect stats and the occupied-slot counts, retry as
 * necessary, and synchronize hook lifetimes before releasing resources.
 */
int my_comp_restore_pass(struct comp_scan_stats *stats);

/* Exit-time mapping drain. Requires joined producers and live consumers.
 * Does not return until a clean pass and zero occupied/charged slots.
 * Hook lifetime synchronization is the caller's separate responsibility.
 */
void my_comp_drain_all(void);

#endif /* _MODULE_BUDDY_COMP_PTE_H */


