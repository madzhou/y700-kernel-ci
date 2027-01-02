// SPDX-License-Identifier: GPL-2.0
// y700_sa: Y700 (TB320FC) "SCHED_ASSIST"-like UX task priority boost.
//
// Modeled after OPPO oplus_performance_5.10/sched/sched_assist, which gives
// UI / render threads ("UX tasks") priority inside the CFS scheduler through
// vendor hooks.  OPPO's driver relies on a userspace daemon to mark ux_state
// through /proc/oplus_sched_assist/ux_task; that daemon does not exist on this
// device, so the UX classification is done here in the kernel:
//
//   UX task := SCHED_NORMAL task owned by an app (uid >= uid_min) which is
//              - the process main thread (pid == tgid), or
//              - a render thread ("RenderThread", "hwuiTask*").
//
// Policy knobs (module params, also tunable via /proc/y700_sa):
//   wake_preempt : a waking UX task preempts a non-UX CFS task regardless of
//                  the wakeup granularity; a non-UX task cannot preempt a
//                  running UX task.  (OPPO oplus_check_preempt_wakeup)
//   skip_little  : the load balancer may not pull a UX task onto the little
//                  cluster (cpu < little_nr).  (OPPO should_ux_task_skip_cpu)
//
// Restricted vendor hooks (android_rvh_*) can never be unregistered, so this
// module deliberately has no module_exit and cannot be unloaded.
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
#include <trace/hooks/sched.h>
#include <kernel/sched/sched.h>

static int y700_sa_enable = 1;
module_param_named(enable, y700_sa_enable, int, 0644);
static int y700_sa_wake_preempt = 1;
module_param_named(wake_preempt, y700_sa_wake_preempt, int, 0644);
static int y700_sa_skip_little = 0;
module_param_named(skip_little, y700_sa_skip_little, int, 0644);
static int y700_sa_little_nr = 4;
module_param_named(little_nr, y700_sa_little_nr, int, 0644);
static int y700_sa_uid_min = 10000;
module_param_named(uid_min, y700_sa_uid_min, int, 0644);

static atomic64_t st_ux_wake = ATOMIC64_INIT(0);
static atomic64_t st_ux_preempt = ATOMIC64_INIT(0);
static atomic64_t st_ux_nopreempt = ATOMIC64_INIT(0);
static atomic64_t st_skip_mig = ATOMIC64_INIT(0);
static atomic64_t st_probe = ATOMIC64_INIT(0);

static int ret_cpw = -EINVAL;
static int ret_cmt = -EINVAL;

static bool y700_sa_is_ux(struct task_struct *p)
{
	unsigned int uid;

	if (!p)
		return false;
	if (p->flags & PF_KTHREAD)
		return false;
	if (p->policy != SCHED_NORMAL)
		return false;
	if (!p->cred)
		return false;
	uid = p->cred->uid.val;
	if (uid < READ_ONCE(y700_sa_uid_min))
		return false;
	if (p->pid == p->tgid)
		return true;
	if (!strncmp(p->comm, "RenderThread", TASK_COMM_LEN))
		return true;
	if (!strncmp(p->comm, "hwuiTask", 8))
		return true;
	return false;
}

static void y700_sa_rvh_check_preempt_wakeup(void *data, struct rq *rq,
		struct task_struct *p, bool *preempt, bool *nopreempt,
		int wake_flags, struct sched_entity *se, struct sched_entity *pse,
		int next_buddy_marked, unsigned int granularity)
{
	struct task_struct *curr;

	if (!READ_ONCE(y700_sa_enable) || !READ_ONCE(y700_sa_wake_preempt))
		return;

	if (!p)
		return;

	curr = rq->curr;
	if (!curr || curr == rq->idle)
		return;

	if (!y700_sa_is_ux(p)) {
		if (y700_sa_is_ux(curr)) {
			*nopreempt = true;
			atomic64_inc(&st_ux_nopreempt);
		}
		return;
	}

	atomic64_inc(&st_ux_wake);
	if (!y700_sa_is_ux(curr)) {
		*preempt = true;
		atomic64_inc(&st_ux_preempt);
	}
}

static void y700_sa_rvh_can_migrate_task(void *data, struct task_struct *p,
					 int dst_cpu, int *can_migrate)
{
	if (!READ_ONCE(y700_sa_enable) || !READ_ONCE(y700_sa_skip_little))
		return;
	if (dst_cpu < 0 || dst_cpu >= READ_ONCE(y700_sa_little_nr))
		return;
	if (!y700_sa_is_ux(p))
		return;
	*can_migrate = 0;
	atomic64_inc(&st_skip_mig);
}

/* ---- /proc/y700_sa ---- */

static int y700_sa_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "y700_sa v0.1 (SCHED_ASSIST-like UX priority boost)\n");
	seq_printf(m, "enable=%d wake_preempt=%d skip_little=%d little_nr=%d uid_min=%d\n",
		   y700_sa_enable, y700_sa_wake_preempt, y700_sa_skip_little,
		   y700_sa_little_nr, y700_sa_uid_min);
	seq_printf(m, "hooks cpw=%d cmt=%d\n", ret_cpw, ret_cmt);
	seq_printf(m, "stats ux_wake=%lld ux_preempt=%lld ux_nopreempt=%lld skip_mig=%lld\n",
		   (long long)atomic64_read(&st_ux_wake),
		   (long long)atomic64_read(&st_ux_preempt),
		   (long long)atomic64_read(&st_ux_nopreempt),
		   (long long)atomic64_read(&st_skip_mig));
	return 0;
}

static int y700_sa_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, y700_sa_proc_show, NULL);
}

static ssize_t y700_sa_proc_write(struct file *file, const char __user *buf,
				  size_t len, loff_t *off)
{
	char kbuf[128];
	int val;
	size_t n = min(len, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, n))
		return -EFAULT;
	kbuf[n] = '\0';
	while (n > 0 && (kbuf[n - 1] == '\n' || kbuf[n - 1] == '\r' ||
			 kbuf[n - 1] == ' '))
		kbuf[--n] = '\0';

	if (sscanf(kbuf, "enable=%d", &val) == 1) {
		y700_sa_enable = !!val;
	} else if (sscanf(kbuf, "wake_preempt=%d", &val) == 1) {
		y700_sa_wake_preempt = !!val;
	} else if (sscanf(kbuf, "skip_little=%d", &val) == 1) {
		y700_sa_skip_little = !!val;
	} else if (sscanf(kbuf, "little_nr=%d", &val) == 1) {
		if (val < 0)
			val = 0;
		y700_sa_little_nr = val;
	} else if (sscanf(kbuf, "uid_min=%d", &val) == 1) {
		y700_sa_uid_min = val;
	} else if (!strcmp(kbuf, "reset_stats")) {
		atomic64_set(&st_ux_wake, 0);
		atomic64_set(&st_ux_preempt, 0);
		atomic64_set(&st_ux_nopreempt, 0);
		atomic64_set(&st_skip_mig, 0);
	} else {
		return -EINVAL;
	}
	return len;
}

static const struct proc_ops y700_sa_pops = {
	.proc_open = y700_sa_proc_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
	.proc_write = y700_sa_proc_write,
};

static int __init y700_sa_init(void)
{
	struct proc_dir_entry *de;

	ret_cpw = register_trace_android_rvh_check_preempt_wakeup(
			y700_sa_rvh_check_preempt_wakeup, NULL);
	ret_cmt = register_trace_android_rvh_can_migrate_task(
			y700_sa_rvh_can_migrate_task, NULL);

	de = proc_create("y700_sa", 0644, NULL, &y700_sa_pops);
	if (!de)
		pr_warn("y700_sa: proc_create failed\n");

	pr_info("y700_sa: loaded cpw=%d cmt=%d enable=%d wake_preempt=%d skip_little=%d little_nr=%d uid_min=%d\n",
		ret_cpw, ret_cmt, y700_sa_enable, y700_sa_wake_preempt,
		y700_sa_skip_little, y700_sa_little_nr, y700_sa_uid_min);
	return 0;
}

module_init(y700_sa_init);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("y700-kernel-ci");
MODULE_DESCRIPTION("Y700 SCHED_ASSIST-like UX task priority boost via GKI restricted vendor hooks");
MODULE_VERSION("0.1");
