// SPDX-License-Identifier: GPL-2.0
// Stage-3: Y700 interactive scheduling optimization module (GKI vendor hooks).
//
// Idea: when an application thread issues a synchronous binder transaction,
// temporarily raise the scheduling priority (lower nice) of the receiving
// server thread so it finishes the request (UI frame work, AMS/WMS calls, ...)
// sooner.  The boost is undone when binder restores the thread priority or
// when the thread goes back to waiting for work.  A watchdog reverts boosts
// that outlive ttl_ms.
//
// Runtime knobs and counters are exposed through /proc/y700_sched_opt.
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/string.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/cred.h>
#include <linux/atomic.h>
#include <linux/spinlock.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>
#include <trace/hooks/sched.h>
#include <trace/hooks/binder.h>

#define Y700_SLOTS 64

struct y700_slot {
	struct task_struct *task;	/* refcounted while non-NULL */
	long saved_nice;
	unsigned long stamp;
	bool claimed;			/* someone is restoring this slot */
};

static struct y700_slot y700_slots[Y700_SLOTS];
static DEFINE_SPINLOCK(y700_lock);

/* module parameters (also tunable through /proc/y700_sched_opt) */
static int y700_enable = 1;
module_param_named(enable, y700_enable, int, 0644);
static int y700_nice = -10;
module_param_named(nice, y700_nice, int, 0644);
static int y700_filter = 1;	/* 0=all, 1=app caller, 2=app caller+system recv */
module_param_named(filter, y700_filter, int, 0644);
static unsigned int y700_ttl_ms = 200;
module_param_named(ttl_ms, y700_ttl_ms, uint, 0644);

static atomic64_t stat_txn = ATOMIC64_INIT(0);
static atomic64_t stat_boost = ATOMIC64_INIT(0);
static atomic64_t stat_restore = ATOMIC64_INIT(0);
static atomic64_t stat_expired = ATOMIC64_INIT(0);
static atomic64_t stat_skip = ATOMIC64_INIT(0);
static atomic64_t stat_full = ATOMIC64_INIT(0);
static atomic64_t stat_tick = ATOMIC64_INIT(0);
static atomic_t stat_active = ATOMIC_INIT(0);

static int ret_tick = -EINVAL;
static int ret_restore = -EINVAL;
static int ret_sync = -EINVAL;
static int ret_wait = -EINVAL;

static struct delayed_work y700_wd;

static bool y700_filter_pass(struct task_struct *task, struct task_struct *from)
{
	unsigned int fuid = 0, tuid = 0;

	if (y700_filter == 0)
		return true;
	if (from && from->cred)
		fuid = from->cred->uid.val;
	if (task && task->cred)
		tuid = task->cred->uid.val;

	switch (y700_filter) {
	case 1:
		return fuid >= 10000;	/* caller is an application */
	case 2:
		return fuid >= 10000 && tuid < 10000; /* app -> system service */
	case 3:
		return fuid >= 10000 || fuid == 1000;
	default:
		return true;
	}
}

static void y700_boost(struct task_struct *task, struct task_struct *from)
{
	unsigned long flags;
	struct y700_slot *s = NULL;
	int i, free_idx = -1;

	if (!task || (task->flags & PF_KTHREAD))
		return;
	if (!y700_filter_pass(task, from)) {
		atomic64_inc(&stat_skip);
		return;
	}

	spin_lock_irqsave(&y700_lock, flags);
	for (i = 0; i < Y700_SLOTS; i++) {
		if (y700_slots[i].task == task) {
			/* already boosted: refresh stamp only */
			y700_slots[i].stamp = jiffies;
			spin_unlock_irqrestore(&y700_lock, flags);
			return;
		}
		if (!y700_slots[i].task && free_idx < 0)
			free_idx = i;
	}
	if (free_idx < 0) {
		spin_unlock_irqrestore(&y700_lock, flags);
		atomic64_inc(&stat_full);
		return;
	}
	s = &y700_slots[free_idx];
	get_task_struct(task);
	s->task = task;
	s->saved_nice = task_nice(task);
	s->stamp = jiffies;
	s->claimed = false;
	spin_unlock_irqrestore(&y700_lock, flags);

	set_user_nice(task, y700_nice);
	atomic64_inc(&stat_boost);
	atomic_inc(&stat_active);
	mod_delayed_work(system_wq, &y700_wd, msecs_to_jiffies(y700_ttl_ms ? y700_ttl_ms : 1));
}

/* returns true if a slot was found and restored */
static bool y700_unboost(struct task_struct *task, bool expired)
{
	unsigned long flags;
	long saved = 0;
	bool found = false;
	int i;

	if (!task)
		return false;

	spin_lock_irqsave(&y700_lock, flags);
	for (i = 0; i < Y700_SLOTS; i++) {
		if (y700_slots[i].task == task && !y700_slots[i].claimed) {
			y700_slots[i].claimed = true;
			saved = y700_slots[i].saved_nice;
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&y700_lock, flags);
	if (!found)
		return false;

	set_user_nice(task, saved);
	put_task_struct(task);

	spin_lock_irqsave(&y700_lock, flags);
	y700_slots[i].task = NULL;
	y700_slots[i].claimed = false;
	spin_unlock_irqrestore(&y700_lock, flags);

	if (expired)
		atomic64_inc(&stat_expired);
	else
		atomic64_inc(&stat_restore);
	atomic_dec(&stat_active);
	return true;
}

static void y700_wd_fn(struct work_struct *work)
{
	unsigned long flags;
	unsigned long ttl = msecs_to_jiffies(y700_ttl_ms ? y700_ttl_ms : 1);
	bool more = false;
	int i;

	for (i = 0; i < Y700_SLOTS; i++) {
		struct task_struct *t = NULL;
		long saved = 0;
		bool due = false;

		spin_lock_irqsave(&y700_lock, flags);
		if (y700_slots[i].task && !y700_slots[i].claimed &&
		    time_after(jiffies, y700_slots[i].stamp + ttl)) {
			y700_slots[i].claimed = true;
			t = y700_slots[i].task;
			saved = y700_slots[i].saved_nice;
			due = true;
		}
		spin_unlock_irqrestore(&y700_lock, flags);

		if (due) {
			set_user_nice(t, saved);
			put_task_struct(t);
			spin_lock_irqsave(&y700_lock, flags);
			y700_slots[i].task = NULL;
			y700_slots[i].claimed = false;
			spin_unlock_irqrestore(&y700_lock, flags);
			atomic64_inc(&stat_expired);
			atomic_dec(&stat_active);
		}
	}

	spin_lock_irqsave(&y700_lock, flags);
	for (i = 0; i < Y700_SLOTS; i++) {
		if (y700_slots[i].task && !y700_slots[i].claimed) {
			more = true;
			break;
		}
	}
	spin_unlock_irqrestore(&y700_lock, flags);
	if (more)
		mod_delayed_work(system_wq, &y700_wd, ttl / 2 ? ttl / 2 : 1);
}

/* ---- vendor hooks ---- */

static void y700_vh_sched_tick(void *data, struct rq *rq)
{
	atomic64_inc(&stat_tick);
}

static void y700_vh_sync_txn(void *data, struct task_struct *tsk,
			     struct task_struct *from)
{
	atomic64_inc(&stat_txn);
	if (READ_ONCE(y700_enable) && READ_ONCE(y700_nice) < 0)
		y700_boost(tsk, from);
}

static void y700_vh_binder_restore(void *data, struct binder_transaction *t,
				   struct task_struct *task)
{
	if (task)
		y700_unboost(task, false);
}

static void y700_vh_binder_wait(void *data, bool do_proc_work,
				struct binder_thread *tsk,
				struct binder_proc *proc)
{
	/* counting only; restore happens in the restore-priority hook */
}

/* ---- /proc/y700_sched_opt ---- */

static int y700_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "y700_sched_opt v1.0\n");
	seq_printf(m, "enable=%d nice=%d filter=%d ttl_ms=%u\n",
		   y700_enable, y700_nice, y700_filter, y700_ttl_ms);
	seq_printf(m, "hooks tick=%d restore=%d sync=%d wait=%d\n",
		   ret_tick, ret_restore, ret_sync, ret_wait);
	seq_printf(m, "stats txn=%lld boost=%lld restore=%lld expired=%lld skip=%lld full=%lld\n",
		   (long long)atomic64_read(&stat_txn),
		   (long long)atomic64_read(&stat_boost),
		   (long long)atomic64_read(&stat_restore),
		   (long long)atomic64_read(&stat_expired),
		   (long long)atomic64_read(&stat_skip),
		   (long long)atomic64_read(&stat_full));
	seq_printf(m, "tick=%lld active=%d\n",
		   (long long)atomic64_read(&stat_tick),
		   atomic_read(&stat_active));
	return 0;
}

static int y700_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, y700_proc_show, NULL);
}

static ssize_t y700_proc_write(struct file *file, const char __user *buf,
			       size_t len, loff_t *off)
{
	char kbuf[128];
	int val;
	size_t n = min(len, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, n))
		return -EFAULT;
	kbuf[n] = '\0';
	/* strip trailing newline/space */
	while (n > 0 && (kbuf[n - 1] == '\n' || kbuf[n - 1] == '\r' ||
			 kbuf[n - 1] == ' '))
		kbuf[--n] = '\0';

	if (sscanf(kbuf, "enable=%d", &val) == 1) {
		y700_enable = !!val;
	} else if (sscanf(kbuf, "nice=%d", &val) == 1) {
		if (val < -20)
			val = -20;
		if (val > 19)
			val = 19;
		y700_nice = val;
	} else if (sscanf(kbuf, "filter=%d", &val) == 1) {
		if (val < 0)
			val = 0;
		if (val > 3)
			val = 3;
		y700_filter = val;
	} else if (sscanf(kbuf, "ttl_ms=%d", &val) == 1) {
		if (val < 1)
			val = 1;
		y700_ttl_ms = val;
	} else if (!strcmp(kbuf, "reset_stats")) {
		atomic64_set(&stat_txn, 0);
		atomic64_set(&stat_boost, 0);
		atomic64_set(&stat_restore, 0);
		atomic64_set(&stat_expired, 0);
		atomic64_set(&stat_skip, 0);
		atomic64_set(&stat_full, 0);
		atomic64_set(&stat_tick, 0);
	} else {
		return -EINVAL;
	}
	return len;
}

static const struct proc_ops y700_proc_pops = {
	.proc_open = y700_proc_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
	.proc_write = y700_proc_write,
};

static int __init y700_sched_opt_init(void)
{
	struct proc_dir_entry *de;
	int i;

	for (i = 0; i < Y700_SLOTS; i++) {
		y700_slots[i].task = NULL;
		y700_slots[i].claimed = false;
	}
	INIT_DELAYED_WORK(&y700_wd, y700_wd_fn);

	if (y700_nice < -20)
		y700_nice = -20;
	if (y700_nice > 19)
		y700_nice = 19;

	ret_tick = register_trace_android_vh_scheduler_tick(y700_vh_sched_tick, NULL);
	ret_restore = register_trace_android_vh_binder_restore_priority(y700_vh_binder_restore, NULL);
	ret_sync = register_trace_android_vh_sync_txn_recvd(y700_vh_sync_txn, NULL);
	ret_wait = register_trace_android_vh_binder_wait_for_work(y700_vh_binder_wait, NULL);

	de = proc_create("y700_sched_opt", 0644, NULL, &y700_proc_pops);
	if (!de)
		pr_warn("y700_sched_opt: proc_create failed\n");

	pr_info("y700_sched_opt: loaded (tick=%d restore=%d sync=%d wait=%d) enable=%d nice=%d filter=%d ttl=%u\n",
		ret_tick, ret_restore, ret_sync, ret_wait,
		y700_enable, y700_nice, y700_filter, y700_ttl_ms);
	return 0;
}

static void __exit y700_sched_opt_exit(void)
{
	unsigned long flags;
	int i;

	cancel_delayed_work_sync(&y700_wd);

	/* restore every still-boosted task */
	for (i = 0; i < Y700_SLOTS; i++) {
		struct task_struct *t = NULL;
		long saved = 0;

		spin_lock_irqsave(&y700_lock, flags);
		if (y700_slots[i].task) {
			t = y700_slots[i].task;
			saved = y700_slots[i].saved_nice;
			y700_slots[i].task = NULL;
		}
		spin_unlock_irqrestore(&y700_lock, flags);
		if (t) {
			set_user_nice(t, saved);
			put_task_struct(t);
		}
	}

	if (ret_tick == 0)
		unregister_trace_android_vh_scheduler_tick(y700_vh_sched_tick, NULL);
	if (ret_restore == 0)
		unregister_trace_android_vh_binder_restore_priority(y700_vh_binder_restore, NULL);
	if (ret_sync == 0)
		unregister_trace_android_vh_sync_txn_recvd(y700_vh_sync_txn, NULL);
	if (ret_wait == 0)
		unregister_trace_android_vh_binder_wait_for_work(y700_vh_binder_wait, NULL);
	remove_proc_entry("y700_sched_opt", NULL);
	pr_info("y700_sched_opt: unloaded\n");
}

module_init(y700_sched_opt_init);
module_exit(y700_sched_opt_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("y700-kernel-ci");
MODULE_DESCRIPTION("Stage-3 Y700 interactive binder scheduling boost via GKI vendor hooks");
MODULE_VERSION("0.1");
