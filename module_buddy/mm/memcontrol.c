#include <linux/page_counter.h>
#include <linux/memcontrol.h>
#include <linux/cgroup.h>
#include <linux/pagewalk.h>
#include <linux/sched/mm.h>
#include <linux/shmem_fs.h>
#include <linux/hugetlb.h>
#include <linux/pagemap.h>
#include <linux/vm_event_item.h>
#include <linux/smp.h>
#include <linux/page-flags.h>
#include <linux/backing-dev.h>
#include <linux/bit_spinlock.h>
#include <linux/rcupdate.h>
#include <linux/limits.h>
#include <linux/export.h>
#include <linux/mutex.h>
#include <linux/rbtree.h>
#include <linux/slab.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/spinlock.h>
#include <linux/eventfd.h>
#include <linux/poll.h>
#include <linux/sort.h>
#include <linux/fs.h>
#include <linux/seq_file.h>
#include <linux/vmpressure.h>
#include <linux/memremap.h>
#include <linux/mm_inline.h>
#include <linux/swap_cgroup.h>
#include <linux/cpu.h>
#include <linux/oom.h>
#include <linux/lockdep.h>
#include <linux/file.h>
#include <linux/resume_user_mode.h>
#include <linux/psi.h>
#include <linux/seq_buf.h>
#include <linux/sched/isolation.h>
#include "internal.h"
#include <net/sock.h>
#include <net/ip.h>
#include "slab.h"
#include "swap.h"

#include <linux/uaccess.h>

#include <trace/events/vmscan.h>


#include <linux/calclock.h>


bool _m_folio_matches_lruvec(struct folio *folio,
                struct lruvec *lruvec)
{
        bool is_matched = lruvec_pgdat(lruvec) == folio_pgdat(folio) &&
                               lruvec_memcg(lruvec) == folio_memcg(folio);
        if (lruvec->mz->is_p_lruvec_use)
                return is_matched & (lruvec->cpu == my_folio_owner_cpu(folio)); // folio_to_cpu의 값이 lruvec에 넣을 시점과 달라질 가능성이 있음.
        return is_matched;
}


/*
 * CPU를 기준으로 node를 정해야 할 듯
 */
struct Node_info {
	int min;
	int max;
};

extern struct Node_info *node_infos;

int change_cpu_in_node(int cpu, int node)
{
        struct Node_info node_info = node_infos[node];
        int node_size = node_info.max - node_info.min + 1;
        return (cpu % node_size) + node_info.min;
}

struct lruvec *module_mem_cgroup_lruvec(struct mem_cgroup *memcg,
                                               struct pglist_data *pgdat,
                                               int cpu)
{
        struct mem_cgroup_per_node *mz;
        struct lruvec *lruvec;
        int node;
        if (mem_cgroup_disabled()) {
                lruvec = &pgdat->__lruvec;
                goto out;
        }
        if (!memcg)
                memcg = root_mem_cgroup;
        mz = memcg->nodeinfo[pgdat->node_id];
        // (cpu == -1)
        // 만약, 현재 cpu가 node에 속하면 문제는 없으나
        // 그렇지 않을 경우, node에 속하는 다른 cpu 값을 읽어야 함.
        if (cpu == -1) {
                cpu = smp_processor_id();
                node = cpu_to_node(cpu);
                if (pgdat->node_id == node) {
                        lruvec = this_cpu_ptr(mz->p_lruvec);
                } else {
                        int change_cpu = change_cpu_in_node(cpu, pgdat->node_id);
                        lruvec = per_cpu_ptr(mz->p_lruvec, change_cpu);
                }
        } else {
                node = cpu_to_node(cpu);
                if (pgdat->node_id == node) {
                        lruvec = per_cpu_ptr(mz->p_lruvec, cpu);
                } else {
                        int change_cpu = change_cpu_in_node(cpu, pgdat->node_id);
                        lruvec = per_cpu_ptr(mz->p_lruvec, change_cpu);
                }
        }
out:
        /*
         * Since a node can be onlined after the mem_cgroup was created,
         * we have to be prepared to initialize lruvec->pgdat here;
         * and if offlined then reonlined, we need to reinitialize it.
         */
        if (unlikely(lruvec->pgdat != pgdat)) {
                printk("[%s] hwan-need to check\n", __func__);
                lruvec->pgdat = pgdat;
        }
        return lruvec;
}
EXPORT_SYMBOL(module_mem_cgroup_lruvec);



/**
 * folio_lruvec_lock_irqsave - Lock the lruvec for a folio.
 * @folio: Pointer to the folio.
 * @flags: Pointer to irqsave flags.
 *
 * These functions are safe to use under any of the following conditions:
 * - folio locked
 * - folio_test_lru false
 * - folio_memcg_lock()
 * - folio frozen (refcount of 0)
 *
 * Return: The lruvec this folio is on with its lock held and interrupts
 * disabled.
 */
KTDEF(spinlock__lruvec_lru_lock);
struct lruvec *my_folio_lruvec_lock_irqsave(struct folio *folio,
		unsigned long *flags)
{
    ktime_t stopwatch[2];
	struct lruvec *lruvec = folio_lruvec(folio);

    ktget(&stopwatch[0]);
	spin_lock_irqsave(&lruvec->lru_lock, *flags);
    ktget(&stopwatch[1]);
    ktput(stopwatch, spinlock__lruvec_lru_lock);
	lruvec_memcg_debug(lruvec, folio);

	return lruvec;
}

