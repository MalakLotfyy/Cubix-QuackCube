#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/spinlock.h>
#include <linux/version.h>
#include "study_internal.h"

/* del_timer_sync() was renamed timer_delete_sync() in kernel 6.15 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 15, 0)
#define pomo_timer_delete_sync(t) del_timer_sync(t)
#else
#define pomo_timer_delete_sync(t) timer_delete_sync(t)
#endif

enum pomo_state { POMO_IDLE, POMO_WORK, POMO_REST };

static enum pomo_state state = POMO_IDLE;
static int remaining_sec;
static int work_seconds = 1200;
static int rest_seconds = 300;
static struct timer_list pomo_timer;
static DEFINE_SPINLOCK(pomo_lock);

/* Runs every second in softirq context: cannot sleep here. */
static void pomo_tick(struct timer_list *t)
{
	unsigned long flags;

	spin_lock_irqsave(&pomo_lock, flags);

	if (state == POMO_IDLE) {
		spin_unlock_irqrestore(&pomo_lock, flags);
		return; /* stopped meanwhile: do not re-arm */
	}

	remaining_sec--;

	if (remaining_sec <= 0) {
		if (state == POMO_WORK) {
			state = POMO_REST;
			remaining_sec = rest_seconds;
			study_netfilter_set_active(0);
			pr_info("cube_study: WORK finished -> REST (%d s)\n",
				rest_seconds);
		} else {
			state = POMO_WORK;
			remaining_sec = work_seconds;
			study_netfilter_set_active(1);
			pr_info("cube_study: REST finished -> WORK (%d s)\n",
				work_seconds);
		}
	}

	mod_timer(&pomo_timer, jiffies + HZ);
	spin_unlock_irqrestore(&pomo_lock, flags);
}

int study_pomodoro_init(int work, int rest)
{
	work_seconds = work > 0 ? work : 1200;
	rest_seconds = rest > 0 ? rest : 300;
	state = POMO_IDLE;
	remaining_sec = 0;
	timer_setup(&pomo_timer, pomo_tick, 0);
	return 0;
}

void study_pomodoro_exit(void)
{
	/* Must wait for a running callback, so it never fires after unload. */
	study_pomodoro_stop();
	pomo_timer_delete_sync(&pomo_timer);
}

void study_pomodoro_start(void)
{
	unsigned long flags;

	spin_lock_irqsave(&pomo_lock, flags);
	if (state != POMO_IDLE) {          /* already running: do nothing */
		spin_unlock_irqrestore(&pomo_lock, flags);
		return;
	}
	state = POMO_WORK;
	remaining_sec = work_seconds;
	study_netfilter_reset_count();
	study_netfilter_set_active(1);
	mod_timer(&pomo_timer, jiffies + HZ);
	spin_unlock_irqrestore(&pomo_lock, flags);

	pr_info("cube_study: Pomodoro started (work=%d rest=%d)\n",
		work_seconds, rest_seconds);
}

void study_pomodoro_stop(void)
{
	unsigned long flags;

	spin_lock_irqsave(&pomo_lock, flags);
	state = POMO_IDLE;
	remaining_sec = 0;
	study_netfilter_set_active(0);
	spin_unlock_irqrestore(&pomo_lock, flags);

	/* Not under the lock: _sync may wait for pomo_tick, which takes it. */
	pomo_timer_delete_sync(&pomo_timer);
	pr_info("cube_study: Pomodoro stopped\n");
}

const char *study_pomodoro_get_state_str(void)
{
	unsigned long flags;
	enum pomo_state s;

	spin_lock_irqsave(&pomo_lock, flags);
	s = state;
	spin_unlock_irqrestore(&pomo_lock, flags);

	switch (s) {
	case POMO_WORK: return "WORK";
	case POMO_REST: return "REST";
	default:        return "IDLE";
	}
}

int study_pomodoro_get_remaining_sec(void)
{
	unsigned long flags;
	int r;

	spin_lock_irqsave(&pomo_lock, flags);
	r = remaining_sec;
	spin_unlock_irqrestore(&pomo_lock, flags);
	return r;
}
