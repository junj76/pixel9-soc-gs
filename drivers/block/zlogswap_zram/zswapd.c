// SPDX-License-Identifier: GPL-2.0-only
#include <linux/atomic.h>
#include <linux/err.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/swap.h>
#include <linux/sysfs.h>
#include <linux/vmstat.h>
#include <linux/wait.h>

#include <trace/hooks/mm.h>

#include "zlogswap.h"

enum zswapd_state {
	ZSWAPD_WAITING,
	ZSWAPD_ACTIVE,
};

static DECLARE_WAIT_QUEUE_HEAD(zswapd_wait);
static atomic_t zswapd_state = ATOMIC_INIT(ZSWAPD_ACTIVE);
static struct task_struct *zswapd_task;
static DEFINE_SPINLOCK(zswapd_watermark_lock);

static unsigned long get_watermark_cur(void)
{
	u64 inactive_file = global_node_page_state(NR_INACTIVE_FILE);
	u64 active_file = global_node_page_state(NR_ACTIVE_FILE);
	u64 pages = global_zone_page_state(NR_FREE_PAGES);

	pages += div_u64(90 * inactive_file + 70 * active_file, 100);
	return pages >> (20 - PAGE_SHIFT);
}

static int kswapd_emit_watermarks(char *buf, int at)
{
	struct zone *main_zone = NULL;
	unsigned long main_pages = 0, boost, low, high, cur;
	int nid, main_nid = 0;
	const unsigned int shift = 20 - PAGE_SHIFT;

	for_each_online_node(nid) {
		pg_data_t *pgdat = NODE_DATA(nid);
		int zid;

		for (zid = 0; zid < MAX_NR_ZONES; zid++) {
			struct zone *zone = &pgdat->node_zones[zid];
			unsigned long pages = zone_managed_pages(zone);

			if (pages > main_pages) {
				main_zone = zone;
				main_pages = pages;
				main_nid = nid;
			}
		}
	}
	if (!main_zone)
		return 0;

	boost = READ_ONCE(main_zone->watermark_boost);
	low = READ_ONCE(main_zone->_watermark[WMARK_LOW]) + boost;
	high = READ_ONCE(main_zone->_watermark[WMARK_HIGH]) + boost;
	cur = zone_page_state(main_zone, NR_FREE_PAGES);

	return sysfs_emit_at(buf, at,
		"kswapd_zone=Node%d/%s\nkswapd_low_mib=%lu\n"
		"kswapd_high_mib=%lu\nkswapd_cur_mib=%lu\n",
		main_nid, main_zone->name, low >> shift, high >> shift,
		cur >> shift);
}

int zswapd_emit_status(char *buf, int at)
{
	unsigned long flags, low, high, cur;
	int start = at;

	spin_lock_irqsave(&zswapd_watermark_lock, flags);
	low = zswapd_low_mb;
	high = zswapd_high_mb;
	spin_unlock_irqrestore(&zswapd_watermark_lock, flags);
	cur = get_watermark_cur();

	at += sysfs_emit_at(buf, at,
		"zswapd_state=%s\nzswapd_low_mib=%lu\nzswapd_high_mib=%lu\n"
		"zswapd_cur_mib=%lu\nzswapd_below_low=%d\n"
		"memcg_enabled=%d\nsystem_swap_free_pages=%ld\n",
		atomic_read(&zswapd_state) == ZSWAPD_WAITING ? "waiting" : "active",
		low, high, cur, cur < low, !mem_cgroup_disabled(), get_nr_swap_pages());
	at += kswapd_emit_watermarks(buf, at);
	return at - start;
}

static unsigned long mib_to_pages(unsigned long mib)
{
	const unsigned int shift = 20 - PAGE_SHIFT;

	/* Clamp before shifting so the page count cannot wrap. */
	mib = min(mib, ULONG_MAX >> shift);
	return mib << shift;
}

static unsigned long do_memcg_ram2zram_reclaim(struct mem_cgroup *memcg,
					       unsigned long budget_pages)
{
	if (!budget_pages || get_nr_swap_pages() <= 0)
		return 0;

	return try_to_free_mem_cgroup_pages(memcg, budget_pages, GFP_KERNEL,
			MEMCG_RECLAIM_MAY_SWAP | MEMCG_RECLAIM_PROACTIVE |
			MEMCG_RECLAIM_ANON_ONLY);
}

static void do_ram2zram_reclaim(unsigned long budget_mb)
{
	struct mem_cgroup **memcgs;
	const unsigned long pages_per_mib = mib_to_pages(1);
	unsigned long budget_pages, share, extra;
	unsigned long reclaimed_pages = 0;
	size_t nr, i;

	if (!budget_mb || mem_cgroup_disabled() || get_nr_swap_pages() <= 0)
		return;

	memcgs = zlogswap_snapshot_memcgs(&nr);
	if (!nr)
		goto out;

	budget_pages = mib_to_pages(budget_mb);
	share = budget_pages / nr;
	extra = budget_pages % nr;
	for (i = 0; i < nr; i++) {
		struct mem_cgroup *memcg = memcgs[i];
		unsigned long group_budget = share + (i < extra);

		if (group_budget && !kthread_should_stop())
			reclaimed_pages += do_memcg_ram2zram_reclaim(memcg, group_budget);
		css_put(&memcg->css);
	}
out:
	kvfree(memcgs);
	log_info("zswapd: ram2zram swapouted %lu.%02lu MiB of anonymous pages across %zu memcgs, budget: %lu MiB\n",
		reclaimed_pages / pages_per_mib,
		(reclaimed_pages % pages_per_mib) * 100 / pages_per_mib, nr, budget_mb);
}

static void do_zram2ufs_reclaim(unsigned long budget_mb)
{
	struct mem_cgroup **memcgs;
	unsigned long budget_bytes, share, extra;
	unsigned long written_bytes = 0;
	size_t nr, i, failed = 0;

	if (!budget_mb || mem_cgroup_disabled())
		return;

	memcgs = zlogswap_snapshot_memcgs(&nr);
	if (!nr)
		goto out;

	budget_bytes = min(budget_mb, ULONG_MAX / SZ_1M) * SZ_1M;
	share = budget_bytes / nr;
	extra = budget_bytes % nr;
	for (i = 0; i < nr; i++) {
		struct mem_cgroup *memcg = memcgs[i];
		unsigned long group_budget = share + (i < extra);

		if (group_budget && !kthread_should_stop()) {
			unsigned long written;

			if (zlogswap_flush_memcg(memcg, group_budget, &written))
				failed++;
			written_bytes += written;
		}
		css_put(&memcg->css);
	}
out:
	kvfree(memcgs);
	log_info("zswapd: zram2ufs flushed %lu.%02lu MiB across %zu memcgs (%zu failed), budget: %lu MiB\n",
		written_bytes / SZ_1M, (written_bytes % SZ_1M) * 100 / SZ_1M,
		nr, failed, budget_mb);
}

static int zswapd_thread(void *unused)
{
	while (!kthread_should_stop()) {
		unsigned long cur_mb, low_mb, high_mb;

		atomic_set(&zswapd_state, ZSWAPD_WAITING);
		wait_event_idle(zswapd_wait, kthread_should_stop() ||
				atomic_read(&zswapd_state) == ZSWAPD_ACTIVE);
		if (kthread_should_stop())
			break;

		cur_mb = get_watermark_cur();
		low_mb = READ_ONCE(zswapd_low_mb);
		high_mb = READ_ONCE(zswapd_high_mb);

		log_info("zswapd: zswapd is waked, cur_watermark: %luMiB\n", cur_mb);

		if (high_mb <= low_mb)
			continue;
		if (cur_mb >= low_mb)
			continue;

		do_ram2zram_reclaim(high_mb - cur_mb);

        // if cur watermark is still lower than high, then do zram2ufs reclaim
		cur_mb = get_watermark_cur();
		if (!kthread_should_stop() && cur_mb < high_mb)
			do_zram2ufs_reclaim(high_mb - cur_mb);
	}

	atomic_set(&zswapd_state, ZSWAPD_ACTIVE);
	return 0;
}

void zswapd_try_wake(void)
{
	if (atomic_read(&zswapd_state) != ZSWAPD_WAITING)
		return;

	if (get_watermark_cur() >= READ_ONCE(zswapd_low_mb))
		return;

	if (atomic_cmpxchg(&zswapd_state, ZSWAPD_WAITING, ZSWAPD_ACTIVE) ==
	    ZSWAPD_WAITING)
		wake_up(&zswapd_wait);
}

static void zswapd_alloc_pages_reclaim_bypass(void *data, gfp_t gfp_mask,
		int order, int alloc_flags, int migratetype, struct page **page)
{
	zswapd_try_wake();
}

static void zswapd_unregister_alloc_hook(void)
{
	unregister_trace_android_vh_alloc_pages_reclaim_bypass(
			zswapd_alloc_pages_reclaim_bypass, NULL);
	tracepoint_synchronize_unregister();
}

int zswapd_start(void)
{
	struct task_struct *task;
	int ret;

	ret = register_trace_android_vh_alloc_pages_reclaim_bypass(
			zswapd_alloc_pages_reclaim_bypass, NULL);
	if (ret)
		return ret;

	task = kthread_run(zswapd_thread, NULL, "zswapd");
	if (IS_ERR(task)) {
		zswapd_unregister_alloc_hook();
		return PTR_ERR(task);
	}

	zswapd_task = task;
	return 0;
}

void zswapd_stop(void)
{
	zswapd_unregister_alloc_hook();
	kthread_stop(zswapd_task);
}

static int zswapd_set_watermark(const char *val, unsigned long *watermark)
{
	unsigned long value, flags;
	int ret = kstrtoul(val, 0, &value);

	if (ret)
		return ret;
	if (!value || value > ULONG_MAX / SZ_1K)
		return -EINVAL;

	spin_lock_irqsave(&zswapd_watermark_lock, flags);
	if ((watermark == &zswapd_low_mb && value >= zswapd_high_mb) ||
	    (watermark == &zswapd_high_mb && value <= zswapd_low_mb)) {
		spin_unlock_irqrestore(&zswapd_watermark_lock, flags);
		return -EINVAL;
	}
	WRITE_ONCE(*watermark, value);
	spin_unlock_irqrestore(&zswapd_watermark_lock, flags);
	zswapd_try_wake();
	return 0;
}

ssize_t zswapd_low_mb_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%lu\n", READ_ONCE(zswapd_low_mb));
}

ssize_t zswapd_low_mb_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	int ret = zswapd_set_watermark(buf, &zswapd_low_mb);

	return ret ? ret : count;
}

ssize_t zswapd_high_mb_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%lu\n", READ_ONCE(zswapd_high_mb));
}

ssize_t zswapd_high_mb_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	int ret = zswapd_set_watermark(buf, &zswapd_high_mb);

	return ret ? ret : count;
}
