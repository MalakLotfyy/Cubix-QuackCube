#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/input.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/workqueue.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/poll.h>
#include <linux/wait.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/atomic.h>
#include <linux/percpu.h>
#include <linux/jiffies.h>
#include "cube_core.h"

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Shaden - Smart Orientation Box (QuackCube)");
MODULE_DESCRIPTION("Reactive duck mood engine and /proc/cube_duck interface");

/* ---- Moods ---- */
enum duck_mood {
    MOOD_SLEEP = 0,
    MOOD_IDLE,
    MOOD_PECK,
    MOOD_TYPE,
    MOOD_FRENZY,
    MOOD_CLICK,
    MOOD_ALERT,
    MOOD_CHEER,
};

static const char *const mood_names[] = {
    [MOOD_SLEEP]  = "SLEEP",
    [MOOD_IDLE]   = "IDLE",
    [MOOD_PECK]   = "PECK",
    [MOOD_TYPE]   = "TYPING",
    [MOOD_FRENZY] = "FRENZY",
    [MOOD_CLICK]  = "CLICK",
    [MOOD_ALERT]  = "ALERT",
    [MOOD_CHEER]  = "CHEER",
};

/* ---- Counters (Privacy: counts only, never stores key codes) ---- */
static DEFINE_PER_CPU(int, keys_sec_cpu);
static DEFINE_PER_CPU(int, clicks_sec_cpu);

static atomic64_t keys_total = ATOMIC64_INIT(0);
static atomic64_t clicks_total = ATOMIC64_INIT(0);
static atomic_t peak_kps = ATOMIC_INIT(0);
static unsigned long last_key_jiffies = 0;

/* ---- State machine ---- */
static atomic_t current_mood = ATOMIC_INIT(MOOD_IDLE);
static atomic_t mood_seq = ATOMIC_INIT(1);

/* Timers/overrides in jiffies (safe in atomic context) */
static atomic64_t alert_until = ATOMIC64_INIT(0);
static atomic64_t cheer_until = ATOMIC64_INIT(0);
static atomic64_t click_until = ATOMIC64_INIT(0);

static atomic_t idle_seconds = ATOMIC_INIT(0);

/* ---- Sync primitives ---- */
static DECLARE_WAIT_QUEUE_HEAD(duck_wq);
static struct work_struct notify_work;
static struct hrtimer duck_timer;
static struct proc_dir_entry *duck_proc_dir;

/* ---- Workqueue: wakes userspace readers (process context) ---- */
static void duck_notify_work_fn(struct work_struct *work)
{
    atomic_inc(&mood_seq);
    wake_up_interruptible(&duck_wq);
}

static void set_mood_if_changed(int new_mood)
{
    if (atomic_xchg(&current_mood, new_mood) != new_mood) {
        schedule_work(&notify_work);
    }
}

/* ---- Notifier callback from cube_core.ko ---- */
static int duck_qc_cb(struct notifier_block *nb, unsigned long mode, void *data)
{
    unsigned long now = jiffies;

    if (mode == CUBE_MODE_STUDY) {
        atomic64_set(&alert_until, now + 2 * HZ);
        set_mood_if_changed(MOOD_ALERT);
    } else if (mode == CUBE_MODE_EXTRA) {
        atomic64_set(&cheer_until, now + 5 * HZ);
        set_mood_if_changed(MOOD_CHEER);
    }
    return NOTIFY_OK;
}

static struct notifier_block duck_qc_nb = {
    .notifier_call = duck_qc_cb,
};

/* ---- Rate to base mood ---- */
static int rate_to_mood(int kps)
{
    if (kps == 0)
        return MOOD_IDLE;
    if (kps <= 3)
        return MOOD_PECK;
    if (kps <= 8)
        return MOOD_TYPE;
    return MOOD_FRENZY;
}

/* ---- 1-second hrtimer callback (ATOMIC CONTEXT) ---- */
static enum hrtimer_restart duck_timer_cb(struct hrtimer *timer)
{
    int cpu;
    int kps = 0;
    int cps = 0;
    int peak;
    int next_mood;
    int idle_now;
    unsigned long now = jiffies;
    u64 a_until, ch_until, cl_until;

    /* 1. Sum and reset per-CPU counters across all CPUs */
    for_each_possible_cpu(cpu) {
        kps += xchg(per_cpu_ptr(&keys_sec_cpu, cpu), 0);
        cps += xchg(per_cpu_ptr(&clicks_sec_cpu, cpu), 0);
    }

    /* 2. Update totals & peak */
    if (kps > 0) {
        atomic64_add(kps, &keys_total);
        peak = atomic_read(&peak_kps);
        if (kps > peak)
            atomic_set(&peak_kps, kps);
    }
    if (cps > 0) {
        atomic64_add(cps, &clicks_total);
    }

    /* 3. Track idle time for SLEEP */
    if (kps > 0 || cps > 0) {
        idle_now = 0;
        atomic_set(&idle_seconds, 0);
    } else {
        idle_now = atomic_inc_return(&idle_seconds);
    }

    /* 4. Priority: ALERT / CHEER / CLICK override base mood */
    a_until  = atomic64_read(&alert_until);
    ch_until = atomic64_read(&cheer_until);
    cl_until = atomic64_read(&click_until);

    if (time_before(now, (unsigned long)a_until)) {
        next_mood = MOOD_ALERT;
    } else if (time_before(now, (unsigned long)ch_until)) {
        next_mood = MOOD_CHEER;
    } else if (time_before(now, (unsigned long)cl_until)) {
        next_mood = MOOD_CLICK;
    } else if (idle_now >= 60) {
        next_mood = MOOD_SLEEP;
    } else {
        next_mood = rate_to_mood(kps);
    }

    set_mood_if_changed(next_mood);

    hrtimer_forward_now(timer, ktime_set(1, 0));
    return HRTIMER_RESTART;
}

/* ---- Input handler (ATOMIC CONTEXT in event) ---- */
static void duck_input_event(struct input_handle *handle,
                             unsigned int type, unsigned int code, int value)
{
    unsigned long now = jiffies;
    u64 a_until, ch_until, cl_until;
    int cur;

    /* Only count fresh key/button presses (value == 1). Never store code. */
    if (type != EV_KEY || value != 1)
        return;

    atomic_set(&idle_seconds, 0);

    a_until  = atomic64_read(&alert_until);
    ch_until = atomic64_read(&cheer_until);

    if (code >= BTN_MOUSE && code <= BTN_TASK) {
        this_cpu_inc(clicks_sec_cpu);
        atomic64_set(&click_until, now + 1 * HZ);

        /* React immediately on click unless ALERT/CHEER is active */
        if (!time_before(now, (unsigned long)a_until) &&
            !time_before(now, (unsigned long)ch_until)) {
            set_mood_if_changed(MOOD_CLICK);
        }
    } else {
        this_cpu_inc(keys_sec_cpu);
        WRITE_ONCE(last_key_jiffies, now);

        /* React immediately on first keypress unless ALERT/CHEER/CLICK is active */
        cl_until = atomic64_read(&click_until);
        if (!time_before(now, (unsigned long)a_until) &&
            !time_before(now, (unsigned long)ch_until) &&
            !time_before(now, (unsigned long)cl_until)) {
            cur = atomic_read(&current_mood);
            if (cur == MOOD_SLEEP || cur == MOOD_IDLE) {
                set_mood_if_changed(MOOD_PECK);
            }
        }
    }
}

static int duck_input_connect(struct input_handler *handler,
                              struct input_dev *dev,
                              const struct input_device_id *id)
{
    struct input_handle *handle;
    int err;

    handle = kzalloc(sizeof(*handle), GFP_KERNEL);
    if (!handle)
        return -ENOMEM;

    handle->dev = dev;
    handle->handler = handler;
    handle->name = "duck_handle";

    err = input_register_handle(handle);
    if (err)
        goto err_free;

    err = input_open_device(handle);
    if (err)
        goto err_unreg;

    return 0;

err_unreg:
    input_unregister_handle(handle);
err_free:
    kfree(handle);
    return err;
}

static void duck_input_disconnect(struct input_handle *handle)
{
    input_close_device(handle);
    input_unregister_handle(handle);
    kfree(handle);
}

static const struct input_device_id duck_ids[] = {
    {
        .flags = INPUT_DEVICE_ID_MATCH_EVBIT,
        .evbit = { BIT_MASK(EV_KEY) },
    },
    { },
};
MODULE_DEVICE_TABLE(input, duck_ids);

static struct input_handler duck_input_handler = {
    .event      = duck_input_event,
    .connect    = duck_input_connect,
    .disconnect = duck_input_disconnect,
    .name       = "duck_input",
    .id_table   = duck_ids,
};

/* ---- /dev/duck misc device ---- */
struct duck_reader {
    int last_seq;
};

static int duck_open(struct inode *inode, struct file *file)
{
    struct duck_reader *r = kzalloc(sizeof(*r), GFP_KERNEL);
    if (!r)
        return -ENOMEM;
    r->last_seq = 0; /* first read returns immediately */
    file->private_data = r;
    return 0;
}

static int duck_release(struct inode *inode, struct file *file)
{
    kfree(file->private_data);
    return 0;
}

static ssize_t duck_read(struct file *file, char __user *buf,
                         size_t count, loff_t *ppos)
{
    struct duck_reader *r = file->private_data;
    char line[32];
    int len, seq, mood;

    if (atomic_read(&mood_seq) == r->last_seq) {
        if (file->f_flags & O_NONBLOCK)
            return -EAGAIN;
        if (wait_event_interruptible(duck_wq, atomic_read(&mood_seq) != r->last_seq))
            return -ERESTARTSYS;
    }

    seq = atomic_read(&mood_seq);
    mood = atomic_read(&current_mood);
    r->last_seq = seq;

    len = scnprintf(line, sizeof(line), "MOOD %s\n", mood_names[mood]);
    if (count < len)
        return -EINVAL;

    if (copy_to_user(buf, line, len))
        return -EFAULT;

    return len;
}

static __poll_t duck_poll(struct file *file, struct poll_table_struct *wait)
{
    struct duck_reader *r = file->private_data;
    poll_wait(file, &duck_wq, wait);
    if (atomic_read(&mood_seq) != r->last_seq)
        return EPOLLIN | EPOLLRDNORM;
    return 0;
}

static const struct file_operations duck_fops = {
    .owner   = THIS_MODULE,
    .open    = duck_open,
    .release = duck_release,
    .read    = duck_read,
    .poll    = duck_poll,
};

static struct miscdevice duck_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name  = "duck",
    .fops  = &duck_fops,
    .mode  = 0444,
};

/* ---- /proc/cube_duck (Unified spec format) ---- */
static int cube_duck_show(struct seq_file *m, void *v)
{
    unsigned long last = READ_ONCE(last_key_jiffies);
    int is_typing = (last != 0 &&
                     time_before(jiffies, last + msecs_to_jiffies(500))) ? 1 : 0;

    seq_printf(m, "KEY_COUNT=%lld\n", (long long)atomic64_read(&keys_total));
    seq_printf(m, "IS_TYPING=%d\n", is_typing);
    return 0;
}

/* ---- /proc/duck/stats ---- */
static int duck_stats_show(struct seq_file *m, void *v)
{
    int mood = atomic_read(&current_mood);
    seq_printf(m, "keys_total: %lld\n", (long long)atomic64_read(&keys_total));
    seq_printf(m, "clicks_total: %lld\n", (long long)atomic64_read(&clicks_total));
    seq_printf(m, "peak_keys_per_sec: %d\n", atomic_read(&peak_kps));
    seq_printf(m, "mood: %s\n", mood_names[mood]);
    return 0;
}

static int duck_stats_open(struct inode *inode, struct file *file)
{
    return single_open(file, duck_stats_show, NULL);
}

static const struct proc_ops duck_stats_ops = {
    .proc_open    = duck_stats_open,
    .proc_read    = seq_read,
    .proc_lseek   = seq_lseek,
    .proc_release = single_release,
};

/* ---- Init / Exit ---- */
static int __init duck_init(void)
{
    int err;

    INIT_WORK(&notify_work, duck_notify_work_fn);

    duck_proc_dir = proc_mkdir("duck", NULL);
    if (!duck_proc_dir)
        return -ENOMEM;

    if (!proc_create("stats", 0444, duck_proc_dir, &duck_stats_ops)) {
        err = -ENOMEM;
        goto err_proc_dir;
    }

    if (!proc_create_single("cube_duck", 0444, NULL, cube_duck_show)) {
        err = -ENOMEM;
        goto err_proc_stats;
    }

    err = misc_register(&duck_misc);
    if (err)
        goto err_cube_duck;

    err = input_register_handler(&duck_input_handler);
    if (err)
        goto err_misc;

    err = cube_register_notifier(&duck_qc_nb);
    if (err)
        goto err_input;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
    hrtimer_setup(&duck_timer, duck_timer_cb, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
#else
    hrtimer_init(&duck_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    duck_timer.function = duck_timer_cb;
#endif
    hrtimer_start(&duck_timer, ktime_set(1, 0), HRTIMER_MODE_REL);

    pr_info("cube_duck: loaded\n");
    return 0;

err_input:
    input_unregister_handler(&duck_input_handler);
err_misc:
    misc_deregister(&duck_misc);
err_cube_duck:
    remove_proc_entry("cube_duck", NULL);
err_proc_stats:
    remove_proc_entry("stats", duck_proc_dir);
err_proc_dir:
    remove_proc_entry("duck", NULL);
    return err;
}

static void __exit duck_exit(void)
{
    /* Required cleanup order */
    cube_unregister_notifier(&duck_qc_nb);
    input_unregister_handler(&duck_input_handler);
    hrtimer_cancel(&duck_timer);
    cancel_work_sync(&notify_work);
    misc_deregister(&duck_misc);
    remove_proc_entry("cube_duck", NULL);
    remove_proc_entry("stats", duck_proc_dir);
    remove_proc_entry("duck", NULL);
    pr_info("cube_duck: unloaded\n");
}

module_init(duck_init);
module_exit(duck_exit);
