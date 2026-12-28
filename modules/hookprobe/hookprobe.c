// SPDX-License-Identifier: GPL-2.0
// Stage-2 probe: register GKI vendor hooks and expose hit counters via /proc.
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/sched.h>
#include <linux/atomic.h>
#include <trace/hooks/sched.h>
#include <trace/hooks/binder.h>

static atomic64_t sched_tick_cnt = ATOMIC64_INIT(0);
static atomic64_t binder_restore_cnt = ATOMIC64_INIT(0);
static atomic64_t binder_wait_cnt = ATOMIC64_INIT(0);
static atomic64_t sync_txn_cnt = ATOMIC64_INIT(0);

static int ret_sched_tick = -EINVAL;
static int ret_binder_restore = -EINVAL;
static int ret_binder_wait = -EINVAL;
static int ret_sync_txn = -EINVAL;

static void y700_vh_sched_tick(void *data, struct rq *rq)
{
	atomic64_inc(&sched_tick_cnt);
}

static void y700_vh_binder_restore(void *data, struct binder_transaction *t,
				   struct task_struct *task)
{
	atomic64_inc(&binder_restore_cnt);
}

static void y700_vh_binder_wait(void *data, bool do_proc_work,
				struct binder_thread *tsk,
				struct binder_proc *proc)
{
	atomic64_inc(&binder_wait_cnt);
}

static void y700_vh_sync_txn(void *data, struct task_struct *tsk,
			     struct task_struct *from)
{
	atomic64_inc(&sync_txn_cnt);
}

static int y700_probe_show(struct seq_file *m, void *v)
{
	seq_printf(m, "sched_tick: ret=%d count=%lld\n", ret_sched_tick,
		   (long long)atomic64_read(&sched_tick_cnt));
	seq_printf(m, "binder_restore_priority: ret=%d count=%lld\n",
		   ret_binder_restore,
		   (long long)atomic64_read(&binder_restore_cnt));
	seq_printf(m, "binder_wait_for_work: ret=%d count=%lld\n",
		   ret_binder_wait,
		   (long long)atomic64_read(&binder_wait_cnt));
	seq_printf(m, "sync_txn_recvd: ret=%d count=%lld\n", ret_sync_txn,
		   (long long)atomic64_read(&sync_txn_cnt));
	return 0;
}

static int y700_probe_open(struct inode *inode, struct file *file)
{
	return single_open(file, y700_probe_show, NULL);
}

static const struct proc_ops y700_probe_pops = {
	.proc_open = y700_probe_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init hookprobe_init(void)
{
	struct proc_dir_entry *de;

	ret_sched_tick = register_trace_android_vh_scheduler_tick(
		y700_vh_sched_tick, NULL);
	ret_binder_restore = register_trace_android_vh_binder_restore_priority(
		y700_vh_binder_restore, NULL);
	ret_binder_wait = register_trace_android_vh_binder_wait_for_work(
		y700_vh_binder_wait, NULL);
	ret_sync_txn = register_trace_android_vh_sync_txn_recvd(
		y700_vh_sync_txn, NULL);

	de = proc_create("y700_hookprobe", 0444, NULL, &y700_probe_pops);
	if (!de)
		pr_warn("y700_hookprobe: proc_create failed\n");

	pr_info("y700_hookprobe: loaded (tick=%d restore=%d wait=%d sync=%d)\n",
		ret_sched_tick, ret_binder_restore, ret_binder_wait,
		ret_sync_txn);
	return 0;
}

static void __exit hookprobe_exit(void)
{
	if (ret_sched_tick == 0)
		unregister_trace_android_vh_scheduler_tick(y700_vh_sched_tick,
							    NULL);
	if (ret_binder_restore == 0)
		unregister_trace_android_vh_binder_restore_priority(
			y700_vh_binder_restore, NULL);
	if (ret_binder_wait == 0)
		unregister_trace_android_vh_binder_wait_for_work(
			y700_vh_binder_wait, NULL);
	if (ret_sync_txn == 0)
		unregister_trace_android_vh_sync_txn_recvd(y700_vh_sync_txn,
							    NULL);
	remove_proc_entry("y700_hookprobe", NULL);
	pr_info("y700_hookprobe: unloaded\n");
}

module_init(hookprobe_init);
module_exit(hookprobe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("y700-kernel-ci");
MODULE_DESCRIPTION("Stage-2 GKI vendor hook probe for Y700");
MODULE_VERSION("0.1");
