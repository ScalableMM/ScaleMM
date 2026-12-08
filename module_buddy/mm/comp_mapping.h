/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MODULE_BUDDY_COMP_MAPPING_H
#define _MODULE_BUDDY_COMP_MAPPING_H

#include <linux/mm_types.h>

struct comp_pool;
struct mem_cgroup;

/* Caller holds the folio lock, an isolation reference and a memcg ref.
 * The original folio stays locked until the in-progress migration PTE
 * has been committed, restored, or removed by a concurrent zap.
 * True means the compressed PTE was committed, not that the frame can
 * already be reused; the isolation reference must still be released.
 */
bool my_comp_mapping_compress(struct comp_pool *pool,
                              struct folio *folio,
                              struct mem_cgroup *memcg);


#endif /* _MODULE_BUDDY_COMP_MAPPING_H */



