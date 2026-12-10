// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/time.h>
#include <linux/uaccess.h>
#include <linux/version.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0)
#include <linux/minmax.h>
#endif

#define PROC_FILENAME "tsulab"
#define TOMSK_UTC_OFFSET (7 * 3600)

static struct proc_dir_entry *proc_file;

static ssize_t procfile_read(struct file *file, char __user *buffer,
			     size_t buffer_length, loff_t *offset)
{
	char message[160] = { 0 };
	struct tm tm;
	time64_t now;
	time64_t new_year;
	u32 remaining;
	u32 days, hours, mins, secs;
	long next_year;
	int written;
	size_t len;
	size_t to_copy;

	if (*offset < 0)
		return -EINVAL;

	now = ktime_get_real_seconds();
	time64_to_tm(now, TOMSK_UTC_OFFSET, &tm);

	next_year = tm.tm_year + 1901;
	new_year = mktime64((unsigned int)next_year, 1, 1, 0, 0, 0) -
		   TOMSK_UTC_OFFSET;

	remaining = (u32)(new_year - now);
	days = remaining / 86400;
	hours = (remaining % 86400) / 3600;
	mins = (remaining % 3600) / 60;
	secs = remaining % 60;

	written = scnprintf(
		message, sizeof(message),
		"Seconds until New Year %ld (UTC+7): %u\n"
		"Time left: %u d %02u:%02u:%02u\n",
		next_year, remaining, days, hours, mins, secs);

	len = (size_t)written;

	if (*offset >= len)
		return 0;

	to_copy = min_t(size_t, len - (size_t)*offset, buffer_length);

	if (copy_to_user(buffer, message + *offset, to_copy))
		return -EFAULT;

	*offset += to_copy;
	return (ssize_t)to_copy;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
static const struct proc_ops proc_file_ops = {
	.proc_read = procfile_read,
};
#else
static const struct file_operations proc_file_ops = {
	.read = procfile_read,
};
#endif

static int __init tsulab_init(void)
{
	proc_file = proc_create(PROC_FILENAME, 0444, NULL, &proc_file_ops);
	if (!proc_file) {
		pr_err("tsulab: failed to create /proc/%s\n", PROC_FILENAME);
		return -ENOMEM;
	}

	pr_info("Welcome to the Tomsk State University\n");
	return 0;
}

static void __exit tsulab_exit(void)
{
	proc_remove(proc_file);
	pr_info("Tomsk State University forever!\n");
}

module_init(tsulab_init);
module_exit(tsulab_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Alexander");
MODULE_DESCRIPTION("TSU OS Lab 3: Linux kernel module");