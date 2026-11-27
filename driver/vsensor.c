// SPDX-License-Identifier: GPL-2.0
/*
 * vsensor.c - I2C driver for the TI TMP102 temperature sensor, exposed to
 * user space as a streaming character device (/dev/vsensorN).
 *
 * Bus side:
 *   - binds by device tree ("sahanapk,vtmp102") or I2C id ("vtmp102")
 *   - SMBus word transfers; TMP102 registers are big-endian
 *   - puts the chip in shutdown mode (SD bit) when nobody has it open
 *   - optional ALERT pin as a threaded IRQ: take a sample immediately
 *
 * User side (same ABI as the earlier virtual version):
 *   - read(2) returns struct vsensor_sample, blocking or O_NONBLOCK
 *   - poll(2) / select(2) / epoll
 *   - ioctl(2): polling period, stats, flush
 *
 * Lifetime: the driver can be unbound (or the chip removed) while files are
 * still open. The per-chip state is reference counted with a kref so open
 * files keep it alive; after removal they get -ENODEV instead of a crash.
 *
 * Needs Linux 6.3+ (single-argument i2c probe).
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/kfifo.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/kref.h>
#include <linux/idr.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/bitops.h>
#include <linux/timekeeping.h>
#include <linux/mod_devicetable.h>

#include "vsensor_ioctl.h"

/* TMP102 registers and config bits (16-bit, MSB first on the wire). */
#define TMP102_REG_TEMP   0x00
#define TMP102_REG_CONFIG 0x01
#define TMP102_CONF_SD    BIT(8)  /* shutdown mode */

#define VSENSOR_FIFO_SIZE  64     /* samples; power of two */
#define VSENSOR_READ_BATCH 16

static unsigned int period_ms = 250;
module_param(period_ms, uint, 0444);
MODULE_PARM_DESC(period_ms, "Initial polling period in ms (10-10000)");

static DEFINE_IDA(vsensor_ida);

struct vsensor {
	struct i2c_client *client;  /* valid only while !gone */
	struct miscdevice misc;
	char name[24];
	int id;
	struct kref ref;            /* probe + one per open file */

	/* Process-context state: open count, chip config, lifetime flag. */
	struct mutex lock;
	unsigned int open_count;
	bool gone;
	unsigned int period_ms;
	struct delayed_work work;

	/* Sample FIFO: shared by the worker (producer) and readers. */
	spinlock_t fifo_lock;
	DECLARE_KFIFO(fifo, struct vsensor_sample, VSENSOR_FIFO_SIZE);
	u32 seq;
	u64 produced;
	u64 consumed;
	u64 overruns;
	u64 i2c_errors;
	wait_queue_head_t readq;
};

static void vsensor_free(struct kref *ref)
{
	kfree(container_of(ref, struct vsensor, ref));
}

/* ---- chip access (caller holds vs->lock, !vs->gone) ------------------ */

static int tmp102_set_shutdown(struct vsensor *vs, bool off)
{
	int conf = i2c_smbus_read_word_swapped(vs->client, TMP102_REG_CONFIG);

	if (conf < 0)
		return conf;
	if (off)
		conf |= TMP102_CONF_SD;
	else
		conf &= ~TMP102_CONF_SD;
	return i2c_smbus_write_word_swapped(vs->client, TMP102_REG_CONFIG, conf);
}

/* Temperature register: 12-bit two's complement, left aligned, 1/16 C. */
static int tmp102_read_mc(struct vsensor *vs, s32 *mc)
{
	int raw = i2c_smbus_read_word_swapped(vs->client, TMP102_REG_TEMP);

	if (raw < 0)
		return raw;
	*mc = sign_extend32((u16)raw >> 4, 11) * 125 / 2; /* x 1000 / 16 */
	return 0;
}

/* ---- sampling -------------------------------------------------------- */

/*
 * Runs in a kworker (process context). I2C transfers sleep, so unlike the
 * old timer-based version this work can't happen in softirq context.
 */
static void vsensor_work_fn(struct work_struct *work)
{
	struct vsensor *vs = container_of(to_delayed_work(work),
					  struct vsensor, work);
	struct vsensor_sample s;
	s32 mc;
	int ret;

	mutex_lock(&vs->lock);
	if (vs->gone || !vs->open_count) {
		mutex_unlock(&vs->lock); /* last close: stop re-arming */
		return;
	}
	ret = tmp102_read_mc(vs, &mc);
	schedule_delayed_work(&vs->work, msecs_to_jiffies(vs->period_ms));
	mutex_unlock(&vs->lock);

	spin_lock(&vs->fifo_lock);
	if (ret) {
		vs->i2c_errors++;
		spin_unlock(&vs->fifo_lock);
		return;
	}
	s.timestamp_ns = ktime_get_ns();
	s.seq = vs->seq++;
	s.value_mc = mc;
	if (kfifo_is_full(&vs->fifo)) { /* stream mode: drop the oldest */
		kfifo_skip(&vs->fifo);
		vs->overruns++;
	}
	kfifo_put(&vs->fifo, s);
	vs->produced++;
	spin_unlock(&vs->fifo_lock);

	wake_up_interruptible(&vs->readq);
}

/* ALERT pin fired (temperature crossed a limit): sample right now. */
static irqreturn_t vsensor_alert_irq(int irq, void *data)
{
	struct vsensor *vs = data;

	mod_delayed_work(system_wq, &vs->work, 0);
	return IRQ_HANDLED;
}

/* ---- file operations ------------------------------------------------- */

static int vsensor_open(struct inode *inode, struct file *file)
{
	/* misc_open() left our miscdevice in private_data. */
	struct vsensor *vs = container_of(file->private_data,
					  struct vsensor, misc);
	int ret = 0;

	mutex_lock(&vs->lock);
	if (vs->gone) {
		ret = -ENODEV;
		goto out;
	}
	if (vs->open_count == 0) {
		ret = tmp102_set_shutdown(vs, false); /* wake the chip */
		if (ret)
			goto out;
		mod_delayed_work(system_wq, &vs->work, 0);
	}
	vs->open_count++;
	kref_get(&vs->ref);
	file->private_data = vs;
out:
	mutex_unlock(&vs->lock);
	return ret ? ret : stream_open(inode, file);
}

static int vsensor_release(struct inode *inode, struct file *file)
{
	struct vsensor *vs = file->private_data;

	mutex_lock(&vs->lock);
	/* The worker sees open_count == 0 and stops by itself. */
	if (--vs->open_count == 0 && !vs->gone)
		tmp102_set_shutdown(vs, true); /* best effort: save power */
	mutex_unlock(&vs->lock);

	kref_put(&vs->ref, vsensor_free);
	return 0;
}

static ssize_t vsensor_read(struct file *file, char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct vsensor *vs = file->private_data;
	struct vsensor_sample batch[VSENSOR_READ_BATCH];
	size_t want = count / sizeof(batch[0]);
	unsigned int n;

	if (want == 0)
		return -EINVAL;
	if (want > VSENSOR_READ_BATCH)
		want = VSENSOR_READ_BATCH;

	for (;;) {
		spin_lock(&vs->fifo_lock);
		n = kfifo_out(&vs->fifo, batch, want);
		vs->consumed += n;
		spin_unlock(&vs->fifo_lock);

		if (n)
			break;
		if (READ_ONCE(vs->gone))
			return -ENODEV;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(vs->readq,
					     !kfifo_is_empty(&vs->fifo) ||
					     READ_ONCE(vs->gone)))
			return -ERESTARTSYS;
	}

	/* copy_to_user may sleep, so it happens after dropping the lock. */
	if (copy_to_user(buf, batch, n * sizeof(batch[0])))
		return -EFAULT;
	return n * sizeof(batch[0]);
}

static __poll_t vsensor_poll(struct file *file, poll_table *wait)
{
	struct vsensor *vs = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &vs->readq, wait);
	if (!kfifo_is_empty(&vs->fifo))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (READ_ONCE(vs->gone))
		mask |= EPOLLHUP | EPOLLERR;
	return mask;
}

static long vsensor_ioctl(struct file *file, unsigned int cmd,
			  unsigned long arg)
{
	struct vsensor *vs = file->private_data;
	void __user *uarg = (void __user *)arg;
	struct vsensor_stats st;
	u32 val;

	switch (cmd) {
	case VSENSOR_IOC_SET_PERIOD:
		if (get_user(val, (u32 __user *)uarg))
			return -EFAULT;
		if (val < VSENSOR_MIN_PERIOD_MS || val > VSENSOR_MAX_PERIOD_MS)
			return -EINVAL;
		mutex_lock(&vs->lock);
		if (vs->gone) {
			mutex_unlock(&vs->lock);
			return -ENODEV;
		}
		vs->period_ms = val;
		mod_delayed_work(system_wq, &vs->work, msecs_to_jiffies(val));
		mutex_unlock(&vs->lock);
		return 0;

	case VSENSOR_IOC_GET_PERIOD:
		return put_user(READ_ONCE(vs->period_ms), (u32 __user *)uarg);

	case VSENSOR_IOC_GET_STATS:
		memset(&st, 0, sizeof(st));
		spin_lock(&vs->fifo_lock);
		st.produced = vs->produced;
		st.consumed = vs->consumed;
		st.overruns = vs->overruns;
		st.i2c_errors = vs->i2c_errors;
		st.fifo_level = kfifo_len(&vs->fifo);
		spin_unlock(&vs->fifo_lock);
		st.period_ms = READ_ONCE(vs->period_ms);
		return copy_to_user(uarg, &st, sizeof(st)) ? -EFAULT : 0;

	case VSENSOR_IOC_FLUSH:
		spin_lock(&vs->fifo_lock);
		kfifo_reset(&vs->fifo);
		spin_unlock(&vs->fifo_lock);
		return 0;

	default:
		return -ENOTTY;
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
};

/* ---- I2C driver ------------------------------------------------------ */

static int vsensor_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct vsensor *vs;
	int ret;

	if (!i2c_check_functionality(client->adapter,
				     I2C_FUNC_SMBUS_WORD_DATA))
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "adapter lacks SMBus word transfers\n");

	vs = kzalloc(sizeof(*vs), GFP_KERNEL);
	if (!vs)
		return -ENOMEM;

	vs->client = client;
	vs->period_ms = clamp(period_ms, (unsigned int)VSENSOR_MIN_PERIOD_MS,
			      (unsigned int)VSENSOR_MAX_PERIOD_MS);
	kref_init(&vs->ref);
	mutex_init(&vs->lock);
	spin_lock_init(&vs->fifo_lock);
	INIT_KFIFO(vs->fifo);
	init_waitqueue_head(&vs->readq);
	INIT_DELAYED_WORK(&vs->work, vsensor_work_fn);

	/* Talk to the chip once: proves it's there, and parks it asleep. */
	mutex_lock(&vs->lock);
	ret = tmp102_set_shutdown(vs, true);
	mutex_unlock(&vs->lock);
	if (ret) {
		dev_err_probe(dev, ret, "no TMP102 responding at 0x%02x\n",
			      client->addr);
		goto err_free;
	}

	vs->id = ida_alloc(&vsensor_ida, GFP_KERNEL);
	if (vs->id < 0) {
		ret = vs->id;
		goto err_free;
	}
	snprintf(vs->name, sizeof(vs->name), VSENSOR_DEV_PREFIX "%d", vs->id);

	/* Not devm: the IRQ must be gone before the state can be freed. */
	if (client->irq > 0) {
		ret = request_threaded_irq(client->irq, NULL, vsensor_alert_irq,
					   IRQF_ONESHOT, vs->name, vs);
		if (ret) {
			dev_err_probe(dev, ret, "failed to get ALERT irq\n");
			goto err_ida;
		}
	}

	vs->misc.minor = MISC_DYNAMIC_MINOR;
	vs->misc.name = vs->name;
	vs->misc.fops = &vsensor_fops;
	vs->misc.parent = dev;
	vs->misc.mode = 0666; /* demo convenience: no sudo to read */
	ret = misc_register(&vs->misc);
	if (ret)
		goto err_irq;

	i2c_set_clientdata(client, vs);
	dev_info(dev, "TMP102 at 0x%02x -> /dev/%s%s\n", client->addr,
		 vs->name, client->irq > 0 ? " (ALERT irq)" : "");
	return 0;

err_irq:
	if (client->irq > 0)
		free_irq(client->irq, vs);
err_ida:
	ida_free(&vsensor_ida, vs->id);
err_free:
	kfree(vs);
	return ret;
}

static void vsensor_remove(struct i2c_client *client)
{
	struct vsensor *vs = i2c_get_clientdata(client);
	unsigned int still_open;

	/* 1. No new opens. */
	misc_deregister(&vs->misc);

	/* 2. Mark gone: open files, the worker and ioctls stop touching i2c. */
	mutex_lock(&vs->lock);
	if (vs->open_count)
		tmp102_set_shutdown(vs, true);
	vs->gone = true;
	vs->client = NULL;
	still_open = vs->open_count;
	mutex_unlock(&vs->lock);

	/* 3. Stop async users, then wake blocked readers to see -ENODEV. */
	if (client->irq > 0)
		free_irq(client->irq, vs);
	cancel_delayed_work_sync(&vs->work);
	wake_up_interruptible(&vs->readq);

	dev_info(&client->dev, "removed /dev/%s (open files: %u)\n",
		 vs->name, still_open);
	ida_free(&vsensor_ida, vs->id);

	/* 4. Drop the probe reference; the last close frees the memory. */
	kref_put(&vs->ref, vsensor_free);
}

static const struct of_device_id vsensor_of_match[] = {
	{ .compatible = "sahanapk,vtmp102" },
	{ }
};
MODULE_DEVICE_TABLE(of, vsensor_of_match);

static const struct i2c_device_id vsensor_id[] = {
	{ "vtmp102" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, vsensor_id);

static struct i2c_driver vsensor_driver = {
	.driver = {
		.name = "vsensor",
		.of_match_table = vsensor_of_match,
	},
	.probe = vsensor_probe,
	.remove = vsensor_remove,
	.id_table = vsensor_id,
};
module_i2c_driver(vsensor_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Sahana Patte Keshava");
MODULE_DESCRIPTION("TMP102 I2C temperature sensor as a streaming char device");
