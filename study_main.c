// study_main.c - Zeina: hub of cube_study.ko
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/notifier.h>
#include "cube_core.h"
#include "study_internal.h"

static int work_sec = 1200;
static int rest_sec = 300;
module_param(work_sec, int, 0644);
MODULE_PARM_DESC(work_sec, "Work period in seconds (default 1200)");
module_param(rest_sec, int, 0644);
MODULE_PARM_DESC(rest_sec, "Rest period in seconds (default 300)");

/* Called by cube_core.ko whenever the box mode changes */
static int study_mode_event(struct notifier_block *nb,
			    unsigned long action, void *data)
{
	switch (action) {
	case CUBE_MODE_STUDY:
		study_pomodoro_start();
		break;
	case CUBE_MODE_NORMAL:
	case CUBE_MODE_EXTRA:
		study_pomodoro_stop();
		break;
	default:
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block study_nb = {
	.notifier_call = study_mode_event,
};

/* /proc/cube_study : exact 3-line format used by Malak and Shahd */
static int cube_study_show(struct seq_file *m, void *v)
{
	seq_printf(m, "STATE=%s\n", study_pomodoro_get_state_str());
	seq_printf(m, "REMAINING_SEC=%d\n", study_pomodoro_get_remaining_sec());
	seq_printf(m, "BLOCKED_COUNT=%d\n", study_netfilter_get_blocked_count());
	return 0;
}

static int __init cube_study_init(void)
{
	int ret;

	ret = study_netfilter_init();
	if (ret)
		return ret;

	ret = study_pomodoro_init(work_sec, rest_sec);
	if (ret)
		goto err_nf;

	if (!proc_create_single("cube_study", 0444, NULL, cube_study_show)) {
		ret = -ENOMEM;
		goto err_pomo;
	}

	ret = cube_register_notifier(&study_nb);
	if (ret)
		goto err_proc;

	/* Box may already be tilted when we load */
	if (cube_get_mode() == CUBE_MODE_STUDY)
		study_pomodoro_start();

	pr_info("cube_study: loaded (work=%d rest=%d)\n", work_sec, rest_sec);
	return 0;

err_proc:
	remove_proc_entry("cube_study", NULL);
err_pomo:
	study_pomodoro_exit();
err_nf:
	study_netfilter_exit();
	return ret;
}

static void __exit cube_study_exit(void)
{
	cube_unregister_notifier(&study_nb);
	remove_proc_entry("cube_study", NULL);
	study_pomodoro_exit();
	study_netfilter_exit();
	pr_info("cube_study: unloaded\n");
}

module_init(cube_study_init);
module_exit(cube_study_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Zeina, Kenzy");
MODULE_DESCRIPTION("Smart Orientation Box - study mode (Pomodoro + Netfilter)");
