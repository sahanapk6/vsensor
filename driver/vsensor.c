// SPDX-License-Identifier: GPL-2.0
/*
 * vsensor.c - a virtual temperature sensor exposed as /dev/vsensor.
 *
 * A kernel timer plays the role of a hardware sensor's "data ready"
 * interrupt: every period_ms it produces a timestamped sample and pushes it
 * into a FIFO. User space consumes samples with read(2), waits for them with
 * poll(2)/select(2)/epoll, and controls the device with ioctl(2).
 *
 * Concepts shown:
 *   - misc character device registration and file_operations
 *   - producer (softirq timer) / consumer (process context) with kfifo
 *   - spinlock_bh locking between softirq and process context
 *   - blocking and O_NONBLOCK reads with a wait queue
 *   - poll support
 *   - ioctl ABI with a shared uapi header
 *   - start sampling on first open, stop on last close
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/kfifo.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/random.h>
#include <linux/timekeeping.h>
#include <linux/version.h>

#include "vsensor_ioctl.h"

/* timer_delete_sync() replaced del_timer_sync() in 6.2. */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 2, 0)
#define timer_delete_sync del_timer_sync
#endif

#define VSENSOR_FIFO_SIZE 64  /* samples; must be a power of two   */
#define VSENSOR_READ_BATCH 16 /* max samples copied per read() pass */

static unsigned int period_ms = 100;
module_param(period_ms, uint, 0444);
MODULE_PARM_DESC(period_ms, "Initial sampling period in ms (10-10000)");

struct vsensor_dev {
	/* Shared between the timer (producer) and readers (consumers). */
	spinlock_t lock;
	DECLARE_KFIFO(fifo, struct vsensor_sample, VSENSOR_FIFO_SIZE);
	u32 seq;
	u64 produced;
	u64 consumed;
	u64 overruns;

	wait_queue_head_t readq;
	struct timer_list timer;
	unsigned int period_ms; /* read with READ_ONCE from the timer   */
	bool active;            /* timer may re-arm itself while true  */

	/* Serializes open/release so start/stop of the timer can't race. */
	struct mutex open_lock;
	unsigned int open_count;
};

static struct vsensor_dev vdev;

/*
 * Fake physics: a slow triangle wave between 20 and 30 degrees C plus a
 * little noise. Integer math only - no floating point in the kernel.
 */
static s32 vsensor_make_value(u32 seq)
{
	u32 phase = seq % 64;                    /* 0..63 */
	s32 tri = phase < 32 ? phase : 64 - phase; /* 0..32..0 */
	s32 noise = (s32)(get_random_u32() % 501) - 250;

	return 20000 + tri * 10000 / 32 + noise; /* milli-degrees C */
}

/* Runs in softirq context, once per period: our "data ready interrupt". */
static void vsensor_timer_fn(struct timer_list *t)
{
	struct vsensor_dev *d = &vdev;
	struct vsensor_sample s;

	spin_lock(&d->lock);
	s.timestamp_ns = ktime_get_ns();
	s.seq = d->seq++;
	s.value_mc = vsensor_make_value(s.seq);

	/* Like a real sensor FIFO: when full, drop the oldest sample. */
	if (kfifo_is_full(&d->fifo)) {
		kfifo_skip(&d->fifo);
		d->overruns++;
	}
	kfifo_put(&d->fifo, s);
	d->produced++;
	spin_unlock(&d->lock);

	wake_up_interruptible(&d->readq);

	if (READ_ONCE(d->active))
		mod_timer(&d->timer,
			  jiffies + msecs_to_jiffies(READ_ONCE(d->period_ms)));
}

static int vsensor_open(struct inode *inode, struct file *file)
{
	struct vsensor_dev *d = &vdev;

	mutex_lock(&d->open_lock);
	if (d->open_count++ == 0) {
		WRITE_ONCE(d->active, true);
		mod_timer(&d->timer,
			  jiffies + msecs_to_jiffies(READ_ONCE(d->period_ms)));
		pr_info("first open: sampling started\n");
	}
	mutex_unlock(&d->open_lock);

	return nonseekable_open(inode, file);
}

static int vsensor_release(struct inode *inode, struct file *file)
{
	struct vsensor_dev *d = &vdev;

	mutex_lock(&d->open_lock);
	if (--d->open_count == 0) {
		/* Stop re-arming first, then wait out any running callback. */
		WRITE_ONCE(d->active, false);
		timer_delete_sync(&d->timer);
		pr_info("last close: sampling stopped\n");
	}
	mutex_unlock(&d->open_lock);

	return 0;
}

static ssize_t vsensor_read(struct file *file, char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct vsensor_dev *d = &vdev;
	struct vsensor_sample batch[VSENSOR_READ_BATCH];
	size_t want = count / sizeof(struct vsensor_sample);
	unsigned int n;
	int ret;

	if (want == 0)
		return -EINVAL; /* buffer can't hold even one sample */
	if (want > VSENSOR_READ_BATCH)
		want = VSENSOR_READ_BATCH;

	for (;;) {
		spin_lock_bh(&d->lock);
		n = kfifo_out(&d->fifo, batch, want);
		d->consumed += n;
		spin_unlock_bh(&d->lock);

		if (n)
			break;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(d->readq,
					       !kfifo_is_empty(&d->fifo));
		if (ret)
			return -ERESTARTSYS; /* interrupted by a signal */
	}

	if (copy_to_user(buf, batch, n * sizeof(batch[0])))
		return -EFAULT;

	return n * sizeof(batch[0]);
}

static __poll_t vsensor_poll(struct file *file, poll_table *wait)
{
	struct vsensor_dev *d = &vdev;

	poll_wait(file, &d->readq, wait);
	if (!kfifo_is_empty(&d->fifo))
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static long vsensor_ioctl(struct file *file, unsigned int cmd,
			  unsigned long arg)
{
	struct vsensor_dev *d = &vdev;
	void __user *uarg = (void __user *)arg;
	struct vsensor_stats st;
	u32 val;

	switch (cmd) {
	case VSENSOR_IOC_SET_PERIOD:
		if (get_user(val, (u32 __user *)uarg))
			return -EFAULT;
		if (val < VSENSOR_MIN_PERIOD_MS || val > VSENSOR_MAX_PERIOD_MS)
			return -EINVAL;
		WRITE_ONCE(d->period_ms, val);
		/* The caller holds the device open, so the timer is active. */
		mod_timer(&d->timer, jiffies + msecs_to_jiffies(val));
		return 0;

	case VSENSOR_IOC_GET_PERIOD:
		return put_user(READ_ONCE(d->period_ms), (u32 __user *)uarg);

	case VSENSOR_IOC_GET_STATS:
		memset(&st, 0, sizeof(st));
		spin_lock_bh(&d->lock);
		st.produced = d->produced;
		st.consumed = d->consumed;
		st.overruns = d->overruns;
		st.fifo_level = kfifo_len(&d->fifo);
		spin_unlock_bh(&d->lock);
		st.period_ms = READ_ONCE(d->period_ms);
		return copy_to_user(uarg, &st, sizeof(st)) ? -EFAULT : 0;

	case VSENSOR_IOC_FLUSH:
		spin_lock_bh(&d->lock);
		kfifo_reset(&d->fifo);
		spin_unlock_bh(&d->lock);
		return 0;

	default:
		return -ENOTTY; /* the standard "unknown ioctl" error */
	}
}

static const struct file_operations vsensor_fops = {
	.owner          = THIS_MODULE,
	.open           = vsensor_open,
	.release        = vsensor_release,
	.read           = vsensor_read,
	.poll           = vsensor_poll,
	.unlocked_ioctl = vsensor_ioctl,
	.compat_ioctl   = compat_ptr_ioctl,
	/* Not seekable: nonseekable_open() in vsensor_open() handles it. */
};

static struct miscdevice vsensor_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name  = VSENSOR_DEV_NAME,
	.fops  = &vsensor_fops,
	.mode  = 0666, /* demo convenience: no sudo needed to read it */
};

static int __init vsensor_init(void)
{
	int ret;

	if (period_ms < VSENSOR_MIN_PERIOD_MS ||
	    period_ms > VSENSOR_MAX_PERIOD_MS) {
		pr_err("period_ms=%u out of range\n", period_ms);
		return -EINVAL;
	}

	spin_lock_init(&vdev.lock);
	INIT_KFIFO(vdev.fifo);
	init_waitqueue_head(&vdev.readq);
	mutex_init(&vdev.open_lock);
	timer_setup(&vdev.timer, vsensor_timer_fn, 0);
	vdev.period_ms = period_ms;

	ret = misc_register(&vsensor_misc);
	if (ret) {
		pr_err("misc_register failed: %d\n", ret);
		return ret;
	}

	pr_info("loaded: /dev/%s, period %u ms\n", VSENSOR_DEV_NAME, period_ms);
	return 0;
}

static void __exit vsensor_exit(void)
{
	/* Removing the device first means no new opens can start the timer. */
	misc_deregister(&vsensor_misc);
	WRITE_ONCE(vdev.active, false);
	timer_delete_sync(&vdev.timer);
	pr_info("unloaded (produced=%llu consumed=%llu overruns=%llu)\n",
		vdev.produced, vdev.consumed, vdev.overruns);
}

module_init(vsensor_init);
module_exit(vsensor_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Sahana Patte Keshava");
MODULE_DESCRIPTION("Virtual temperature sensor character device");
