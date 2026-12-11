// SPDX-License-Identifier: GPL-2.0
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/random.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/workqueue.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0)
#include <linux/minmax.h>
#endif

#define PROC_FILENAME     "tsulab"
#define WQ_NAME           "tsulab_queue"
#define MAX_BATCH_WORKS   16U
#define MAX_TOTAL_WORKS   128U
#define MAX_MANUAL_STAGES 10U

static unsigned int max_active = 3;
module_param(max_active, uint, 0444);
MODULE_PARM_DESC(max_active, "Max concurrent works in workqueue (1..8)");

static unsigned int initial_works = 4;
module_param(initial_works, uint, 0444);
MODULE_PARM_DESC(initial_works, "Initial works queued on load (1..16)");

enum work_state {
	WORK_QUEUED = 0,
	WORK_RUNNING,
	WORK_DONE,
	WORK_CANCELLED,
};

struct lab_work {
	struct work_struct work;
	struct list_head list;
	unsigned int id;
	unsigned int stages;
	unsigned int completed;
	unsigned int stage_ms;
	enum work_state state;
	bool cancel_requested;
};

static struct workqueue_struct *tsulab_wq;
static struct proc_dir_entry *proc_file;

static DEFINE_MUTEX(cmd_lock);
static DEFINE_MUTEX(works_lock);
static LIST_HEAD(works_list);

static unsigned int next_work_id = 1;
static unsigned int total_works;

static const char *state_to_str(enum work_state st)
{
	switch (st) {
	case WORK_QUEUED:
		return "queued";
	case WORK_RUNNING:
		return "running";
	case WORK_DONE:
		return "done";
	case WORK_CANCELLED:
		return "cancelled";
	default:
		return "unknown";
	}
}

static void lab_work_handler(struct work_struct *work)
{
	struct lab_work *item = container_of(work, struct lab_work, work);
	unsigned int id, stages, stage_ms, stage;

	mutex_lock(&works_lock);
	id = item->id;
	stages = item->stages;
	stage_ms = item->stage_ms;

	if (item->cancel_requested) {
		item->state = WORK_CANCELLED;
		mutex_unlock(&works_lock);
		pr_info("tsulab: work %u cancelled before start (0/%u)\n",
			id, stages);
		return;
	}

	item->state = WORK_RUNNING;
	mutex_unlock(&works_lock);

	for (stage = 0; stage < stages; ++stage) {
		mutex_lock(&works_lock);
		if (item->cancel_requested) {
			item->state = WORK_CANCELLED;
			mutex_unlock(&works_lock);
			pr_info("tsulab: work %u cancelled at stage %u/%u\n",
				id, stage, stages);
			return;
		}
		mutex_unlock(&works_lock);

		pr_info("tsulab: work %u: stage %u/%u (%u ms)\n",
			id, stage + 1, stages, stage_ms);

		msleep(stage_ms);

		mutex_lock(&works_lock);
		item->completed = stage + 1;
		mutex_unlock(&works_lock);
	}

	mutex_lock(&works_lock);
	item->state = WORK_DONE;
	mutex_unlock(&works_lock);

	pr_info("tsulab: work %u finished (%u/%u)\n", id, stages, stages);
}

static int enqueue_one_work(unsigned int stages_override)
{
	struct lab_work *item;
	unsigned int stages;
	unsigned int stage_ms;
	unsigned int id;

	item = kmalloc(sizeof(*item), GFP_KERNEL);
	if (!item)
		return -ENOMEM;

	stages = stages_override ? stages_override
				 : (2U + (get_random_u32() % 4U));
	stage_ms = 1000U + (get_random_u32() % 3U) * 500U;

	INIT_WORK(&item->work, lab_work_handler);
	item->stages = stages;
	item->completed = 0;
	item->stage_ms = stage_ms;
	item->state = WORK_QUEUED;
	item->cancel_requested = false;

	mutex_lock(&works_lock);
	if (total_works >= MAX_TOTAL_WORKS) {
		mutex_unlock(&works_lock);
		kfree(item);
		return -ENOSPC;
	}

	item->id = next_work_id++;
	id = item->id;
	total_works++;
	list_add_tail(&item->list, &works_list);
	queue_work(tsulab_wq, &item->work);
	mutex_unlock(&works_lock);

	pr_info("tsulab: queued work %u (stages=%u, stage_ms=%u)\n",
		id, stages, stage_ms);
	return 0;
}

static int cancel_matching_works(bool cancel_all, unsigned int target_id)
{
	struct lab_work *item;
	int matched = 0;

	mutex_lock(&works_lock);
	list_for_each_entry(item, &works_list, list) {
		if (!cancel_all && item->id != target_id)
			continue;

		matched++;
		if (item->state == WORK_QUEUED || item->state == WORK_RUNNING)
			item->cancel_requested = true;
	}
	mutex_unlock(&works_lock);

	if (!matched)
		return 0;

	list_for_each_entry(item, &works_list, list) {
		if (!cancel_all && item->id != target_id)
			continue;

		if (cancel_work_sync(&item->work)) {
			mutex_lock(&works_lock);
			if (item->state == WORK_QUEUED) {
				item->state = WORK_CANCELLED;
				pr_info("tsulab: work %u cancelled while queued (0/%u)\n",
					item->id, item->stages);
			}
			mutex_unlock(&works_lock);
		}
	}

	return matched;
}

static int tsulab_proc_show(struct seq_file *m, void *v)
{
	struct lab_work *item;
	unsigned int cnt_queued = 0, cnt_running = 0;
	unsigned int cnt_done = 0, cnt_cancelled = 0;

	(void)v;

	mutex_lock(&works_lock);

	list_for_each_entry(item, &works_list, list) {
		switch (item->state) {
		case WORK_QUEUED:
			cnt_queued++;
			break;
		case WORK_RUNNING:
			cnt_running++;
			break;
		case WORK_DONE:
			cnt_done++;
			break;
		case WORK_CANCELLED:
			cnt_cancelled++;
			break;
		}
	}

	seq_printf(m, "queue=%s max_active=%u total=%u\n",
		   WQ_NAME, max_active, total_works);
	seq_printf(m, "summary: queued=%u running=%u done=%u cancelled=%u\n",
		   cnt_queued, cnt_running, cnt_done, cnt_cancelled);
	seq_puts(m, "commands: 'start [N [stages]]', 'cancel [id]'\n");
	seq_puts(m, "-----------------------------------------------\n");
	seq_puts(m, "ID   STATE      STAGES  STAGE_MS\n");

	list_for_each_entry(item, &works_list, list) {
		seq_printf(m, "%-4u %-10s %u/%-5u %u\n",
			   item->id,
			   state_to_str(item->state),
			   item->completed,
			   item->stages,
			   item->stage_ms);
	}

	mutex_unlock(&works_lock);
	return 0;
}

static int tsulab_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, tsulab_proc_show, NULL);
}

static ssize_t tsulab_proc_write(struct file *file, const char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	char kbuf[64];
	char *cmd;
	size_t len;
	unsigned int n_works = 0, n_stages = 0, target_id = 0;
	unsigned int i;
	int ret = 0;

	(void)file;
	(void)ppos;

	if (count == 0)
		return 0;

	len = min_t(size_t, count, sizeof(kbuf) - 1);
	if (copy_from_user(kbuf, ubuf, len))
		return -EFAULT;
	kbuf[len] = '\0';

	cmd = strim(kbuf);
	if (*cmd == '\0')
		return -EINVAL;

	if (mutex_lock_interruptible(&cmd_lock))
		return -ERESTARTSYS;

	if (strcmp(cmd, "start") == 0) {
		ret = enqueue_one_work(0);
	} else if (strncmp(cmd, "start ", 6) == 0) {
		int parsed = sscanf(cmd + 6, "%u %u", &n_works, &n_stages);

		if (parsed < 1 || n_works == 0 || n_works > MAX_BATCH_WORKS) {
			ret = -EINVAL;
		} else if (parsed == 2 &&
			   (n_stages == 0 || n_stages > MAX_MANUAL_STAGES)) {
			ret = -EINVAL;
		} else {
			for (i = 0; i < n_works; ++i) {
				ret = enqueue_one_work(parsed == 2 ? n_stages : 0);
				if (ret)
					break;
			}
		}
	} else if (strcmp(cmd, "cancel") == 0) {
		cancel_matching_works(true, 0);
		pr_info("tsulab: cancel-all command processed\n");
	} else if (sscanf(cmd, "cancel %u", &target_id) == 1 && target_id > 0) {
		if (cancel_matching_works(false, target_id) == 0)
			ret = -ENOENT;
	} else {
		pr_warn("tsulab: unknown command '%s'\n", cmd);
		ret = -EINVAL;
	}

	mutex_unlock(&cmd_lock);
	return ret ? ret : (ssize_t)count;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
static const struct proc_ops tsulab_proc_ops = {
	.proc_open    = tsulab_proc_open,
	.proc_read    = seq_read,
	.proc_write   = tsulab_proc_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};
#else
static const struct file_operations tsulab_proc_ops = {
	.owner   = THIS_MODULE,
	.open    = tsulab_proc_open,
	.read    = seq_read,
	.write   = tsulab_proc_write,
	.llseek  = seq_lseek,
	.release = single_release,
};
#endif

static void cleanup_all_works_and_wq(bool log_summary)
{
	struct lab_work *item, *tmp;
	unsigned int cnt_done = 0, cnt_cancelled = 0, cnt_total = 0;

	cancel_matching_works(true, 0);

	if (tsulab_wq) {
		flush_workqueue(tsulab_wq);
		destroy_workqueue(tsulab_wq);
		tsulab_wq = NULL;
	}

	list_for_each_entry_safe(item, tmp, &works_list, list) {
		cnt_total++;
		if (item->state == WORK_DONE)
			cnt_done++;
		else
			cnt_cancelled++;

		list_del(&item->list);
		kfree(item);
	}

	total_works = 0;

	if (log_summary) {
		pr_info("tsulab: all works stopped (total=%u, done=%u, cancelled=%u)\n",
			cnt_total, cnt_done, cnt_cancelled);
	}
}

static int __init tsulab_init(void)
{
	unsigned int i;
	int ret;

	if (max_active == 0)
		max_active = 1;
	if (max_active > 8)
		max_active = 8;

	if (initial_works == 0)
		initial_works = 1;
	if (initial_works > MAX_BATCH_WORKS)
		initial_works = MAX_BATCH_WORKS;

	tsulab_wq = alloc_workqueue(WQ_NAME, WQ_UNBOUND, max_active);
	if (!tsulab_wq) {
		pr_err("tsulab: failed to allocate workqueue\n");
		return -ENOMEM;
	}

	for (i = 0; i < initial_works; ++i) {
		ret = enqueue_one_work(0);
		if (ret) {
			cleanup_all_works_and_wq(false);
			return ret;
		}
	}

	proc_file = proc_create(PROC_FILENAME, 0666, NULL, &tsulab_proc_ops);
	if (!proc_file) {
		pr_err("tsulab: failed to create /proc/%s\n", PROC_FILENAME);
		cleanup_all_works_and_wq(false);
		return -ENOMEM;
	}

	pr_info("Welcome to the Tomsk State University (workqueue max_active=%u, initial_works=%u)\n",
		max_active, initial_works);
	return 0;
}

static void __exit tsulab_exit(void)
{
	proc_remove(proc_file);
	proc_file = NULL;

	cleanup_all_works_and_wq(true);

	pr_info("Tomsk State University forever!\n");
}

module_init(tsulab_init);
module_exit(tsulab_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Alexander");
MODULE_DESCRIPTION("TSU OS Lab 4: workqueue with /proc status and control");
