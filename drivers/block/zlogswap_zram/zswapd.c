// SPDX-License-Identifier: GPL-2.0-only
#include <linux/atomic.h>
#include <linux/err.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/swap.h>
#include <linux/sysfs.h>
#include <linux/wait.h>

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
	return si_mem_available() >> (20 - PAGE_SHIFT);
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
	unsigned long remaining;
	size_t nr, i;

	if (!budget_mb || mem_cgroup_disabled() || get_nr_swap_pages() <= 0)
		return;

	remaining = mib_to_pages(budget_mb);
	memcgs = zlogswap_snapshot_memcgs(&nr);
	for (i = 0; i < nr; i++) {
		struct mem_cgroup *memcg = memcgs[i];

		if (remaining && !kthread_should_stop()) {
			unsigned long reclaimed;

			/* TODO: Derive a per-memcg budget from remaining. */
			reclaimed = do_memcg_ram2zram_reclaim(memcg, remaining);
			remaining -= min(reclaimed, remaining);
		}
		css_put(&memcg->css);
	}
	kvfree(memcgs);
}

void do_zram2ufs_reclaim(unsigned long budget)
{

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

int zswapd_start(void)
{
	struct task_struct *task;

	task = kthread_run(zswapd_thread, NULL, "zswapd");
	if (IS_ERR(task))
		return PTR_ERR(task);

	zswapd_task = task;
	return 0;
}

void zswapd_stop(void)
{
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
