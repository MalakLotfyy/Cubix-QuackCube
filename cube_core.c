// cube_core.c - Malak Lotfy: Smart Orientation Box Core Kernel Hub
// Creates /dev/cube_ctrl (read/write) and /proc/cube_status (read-only),
// tracks mode switches, and notifies subscribed modules via a notifier chain.
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/mutex.h>
#include "cube_core.h"

static int current_mode = CUBE_MODE_NORMAL;
static unsigned long switch_count = 0;
static BLOCKING_NOTIFIER_HEAD(cube_notifier_list);
static DEFINE_MUTEX(mode_lock);

static const char *mode_to_name(int mode)
{
	switch (mode) {
	case CUBE_MODE_NORMAL: return "NORMAL";
	case CUBE_MODE_STUDY:  return "STUDY";
	case CUBE_MODE_EXTRA:  return "CHILL";
	default:               return "UNKNOWN";
	}
}

/* ---------- Exported API (used by Zeina's cube_study.ko) ---------- */
int cube_register_notifier(struct notifier_block *nb)
{
	return blocking_notifier_chain_register(&cube_notifier_list, nb);
}
EXPORT_SYMBOL(cube_register_notifier);

int cube_unregister_notifier(struct notifier_block *nb)
{
	return blocking_notifier_chain_unregister(&cube_notifier_list, nb);
}
EXPORT_SYMBOL(cube_unregister_notifier);

int cube_get_mode(void)
{
	return READ_ONCE(current_mode);
}
EXPORT_SYMBOL(cube_get_mode);

/* ---------- /dev/cube_ctrl (read & write) ---------- */
static ssize_t cube_ctrl_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	char tmp[8];
	int len;

	len = scnprintf(tmp, sizeof(tmp), "%d\n", cube_get_mode());
	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t cube_ctrl_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	int val, ret, old_mode = 0;
	unsigned long total = 0;
	bool changed = false;

	ret = kstrtoint_from_user(buf, count, 10, &val);
	if (ret)
		return ret;

	if (val < CUBE_MODE_NORMAL || val > CUBE_MODE_EXTRA)
		return -EINVAL;

	mutex_lock(&mode_lock);
	if (val != current_mode) {
		old_mode = current_mode;
		WRITE_ONCE(current_mode, val);
		switch_count++;
		total = switch_count;
		changed = true;
	}
	mutex_unlock(&mode_lock);

	/* Log and broadcast outside mode_lock so subscribers cannot deadlock */
	if (changed) {
		pr_info("cube_core: mode %d (%s) -> %d (%s) [switch #%lu]\n",
			old_mode, mode_to_name(old_mode),
			val, mode_to_name(val), total);
		blocking_notifier_call_chain(&cube_notifier_list, val, NULL);
	}

	return count;
}

static const struct file_operations cube_ctrl_fops = {
	.owner = THIS_MODULE,
	.read  = cube_ctrl_read,
	.write = cube_ctrl_write,
};

static struct miscdevice cube_ctrl_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name  = "cube_ctrl",
	.fops  = &cube_ctrl_fops,
	.mode  = 0666,
};

/* ---------- /proc/cube_status (read-only contract) ---------- */
static int cube_status_show(struct seq_file *m, void *v)
{
	seq_printf(m, "MODE=%d\n", cube_get_mode());
	return 0;
}

/* ---------- Module init & exit ---------- */
static int __init cube_core_init(void)
{
	int ret = misc_register(&cube_ctrl_dev);

	if (ret) {
		pr_err("cube_core: failed to register /dev/cube_ctrl (%d)\n", ret);
		return ret;
	}

	if (!proc_create_single("cube_status", 0444, NULL, cube_status_show)) {
		pr_err("cube_core: failed to create /proc/cube_status\n");
		misc_deregister(&cube_ctrl_dev);
		return -ENOMEM;
	}

	pr_info("cube_core: loaded (default mode=%d %s)\n",
		current_mode, mode_to_name(current_mode));
	return 0;
}

static void __exit cube_core_exit(void)
{
	remove_proc_entry("cube_status", NULL);
	misc_deregister(&cube_ctrl_dev);
	pr_info("cube_core: unloaded (total switches=%lu)\n", switch_count);
}

module_init(cube_core_init);
module_exit(cube_core_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Malak Lotfy");
MODULE_DESCRIPTION("Smart Orientation Box - Core Mode Hub & Notifier");