// SPDX-License-Identifier: GPL-2.0
/*
 * edu-rng-async: interrupt-driven driver for the COMP26020 "edu" asynchronous
 * random number generator (vendor 0x1234, device 0xf00d).
 *
 * A request writes CMD_GENERATE and sleeps on a completion until the device
 * raises RANDOM_READY on its (shared) INTx line; the hard-IRQ handler latches
 * the value and completes. One generation is in flight at a time, so requests
 * are serialised with rng_lock: without it two concurrent callers would share
 * one completion and one result slot and could steal each other's number.
 *
 * Interfaces
 *   ioctl(EDU_RNG_ASYNC_IOCTL_RAND / _SEED)  one 32-bit value / set seed
 *   read()                                    stream of random bytes
 *   /sys/class/edu_rng_async/edu_rng_async/stats/   counters + latency
 */
#include <linux/ioctl.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/io.h>
#include <linux/pci.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/completion.h>
#include <linux/mutex.h>
#include <linux/ktime.h>
#include <linux/sched/signal.h>
#include <linux/sysfs.h>
#include <uapi/misc/edu-rng-async.h>

#define EDU_RNG_VENDOR_ID 0x1234
#define EDU_RNG_DEVICE_ID 0xf00d

/* Register offsets */
#define REG_RANDOM	0x0
#define REG_SEED	0x4
#define REG_COMMAND	0x8
#define REG_STATUS	0xc
#define REG_IRQ_STATUS	0x10

/* Command and status register bits */
#define CMD_GENERATE		(1U << 0)
#define STATUS_BUSY		(1U << 0)
#define STATUS_READY		(1U << 1)
#define IRQ_RANDOM_READY	(1U << 0)

#define RAND_TIMEOUT_MS	100	/* datasheet: generation < 10 ms */
#define READ_CHUNK_WORDS 64	/* read(): words generated per copy_to_user */

static void __iomem *devmem;	/* mapped BAR0 */
static dev_t devt;
static struct cdev edu_cdev;
static struct class *edu_class;

static DEFINE_MUTEX(rng_lock);		/* one generation in flight */
static DECLARE_COMPLETION(rand_done);	/* signalled by the IRQ handler */
static u32 last_random;			/* written by the IRQ handler */

/* Statistics; the u64 fields are protected by rng_lock */
static struct {
	atomic64_t irqs;
	atomic64_t irqs_unhandled;
	u64 requests;
	u64 timeouts;
	u64 lat_total_ns;
	u64 lat_min_ns;
	u64 lat_max_ns;
} st;

/* Interrupt handler: runs in interrupt context, so it must be fast and never sleep */
static irqreturn_t edu_rng_async_irq(int irq, void *dev_id)
{
	u32 irq_status = ioread32(devmem + REG_IRQ_STATUS);

	if (!(irq_status & IRQ_RANDOM_READY)) {
		atomic64_inc(&st.irqs_unhandled);
		return IRQ_NONE;	/* not ours: the IRQ line is shared */
	}

	last_random = ioread32(devmem + REG_RANDOM);
	iowrite32(IRQ_RANDOM_READY, devmem + REG_IRQ_STATUS); /* ack (W1C) */
	atomic64_inc(&st.irqs);
	complete(&rand_done);	/* wake the requester */
	return IRQ_HANDLED;
}

/* Generate one number. Sleeps; serialised against other callers. */
static int rng_generate(u32 *out)
{
	ktime_t t0;
	u64 ns;
	int ret = 0;

	if (mutex_lock_interruptible(&rng_lock))
		return -ERESTARTSYS;

	reinit_completion(&rand_done);	/* reset BEFORE starting, to avoid a race */
	t0 = ktime_get();
	iowrite32(CMD_GENERATE, devmem + REG_COMMAND);

	if (!wait_for_completion_timeout(&rand_done,
					 msecs_to_jiffies(RAND_TIMEOUT_MS))) {
		st.timeouts++;
		ret = -ETIMEDOUT;
		goto out;
	}

	ns = ktime_to_ns(ktime_sub(ktime_get(), t0));
	st.requests++;
	st.lat_total_ns += ns;
	if (!st.lat_min_ns || ns < st.lat_min_ns)
		st.lat_min_ns = ns;
	if (ns > st.lat_max_ns)
		st.lat_max_ns = ns;
	*out = last_random;
out:
	mutex_unlock(&rng_lock);
	return ret;
}

static long my_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	unsigned int data = 0;
	int ret;

	switch (cmd) {
	case EDU_RNG_ASYNC_IOCTL_RAND:
		ret = rng_generate(&data);
		if (ret)
			return ret;
		if (copy_to_user((unsigned int __user *)arg, &data, sizeof(data)))
			return -EFAULT;
		break;

	case EDU_RNG_ASYNC_IOCTL_SEED:
		if (copy_from_user(&data, (unsigned int __user *)arg, sizeof(data)))
			return -EFAULT;
		/* don't reseed under an in-flight generation */
		if (mutex_lock_interruptible(&rng_lock))
			return -ERESTARTSYS;
		iowrite32(data, devmem + REG_SEED);
		mutex_unlock(&rng_lock);
		break;

	default:
		return -ENOTTY; /* "inappropriate ioctl for this device" */
	}
	return 0;
}

/* read(): fill the user buffer with random bytes, one device word at a time */
static ssize_t my_read(struct file *file, char __user *buf, size_t count,
		       loff_t *ppos)
{
	u32 words[READ_CHUNK_WORDS];
	size_t done = 0;
	int ret;

	while (done < count) {
		size_t chunk = min_t(size_t, count - done, sizeof(words));
		size_t nwords = DIV_ROUND_UP(chunk, sizeof(u32));
		size_t i;

		for (i = 0; i < nwords; i++) {
			ret = rng_generate(&words[i]);
			if (ret)
				return done ? done : ret;
		}
		if (copy_to_user(buf + done, words, chunk))
			return done ? done : -EFAULT;
		done += chunk;

		if (signal_pending(current))
			break;		/* report what we have so far */
		cond_resched();
	}
	return done;
}

static const struct file_operations my_fops = {
	.owner		= THIS_MODULE,
	.open		= stream_open,
	.read		= my_read,
	.unlocked_ioctl	= my_ioctl,
	.llseek		= no_llseek,
};

/* --- sysfs: /sys/class/edu_rng_async/edu_rng_async/stats/ ----------------- */

static ssize_t irqs_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%lld\n", atomic64_read(&st.irqs));
}
static DEVICE_ATTR_RO(irqs);

static ssize_t irqs_unhandled_show(struct device *d,
				   struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%lld\n", atomic64_read(&st.irqs_unhandled));
}
static DEVICE_ATTR_RO(irqs_unhandled);

#define EDU_LOCKED_ATTR(name, expr)					\
static ssize_t name##_show(struct device *d,				\
			   struct device_attribute *a, char *buf)	\
{									\
	u64 v;								\
	mutex_lock(&rng_lock);						\
	v = (expr);							\
	mutex_unlock(&rng_lock);					\
	return sysfs_emit(buf, "%llu\n", v);				\
}									\
static DEVICE_ATTR_RO(name)

EDU_LOCKED_ATTR(requests, st.requests);
EDU_LOCKED_ATTR(timeouts, st.timeouts);
EDU_LOCKED_ATTR(latency_min_ns, st.lat_min_ns);
EDU_LOCKED_ATTR(latency_max_ns, st.lat_max_ns);
EDU_LOCKED_ATTR(latency_avg_ns,
		st.requests ? div64_u64(st.lat_total_ns, st.requests) : 0);

static ssize_t reset_store(struct device *d, struct device_attribute *a,
			   const char *buf, size_t count)
{
	mutex_lock(&rng_lock);
	st.requests = 0;
	st.timeouts = 0;
	st.lat_total_ns = 0;
	st.lat_min_ns = 0;
	st.lat_max_ns = 0;
	mutex_unlock(&rng_lock);
	atomic64_set(&st.irqs, 0);
	atomic64_set(&st.irqs_unhandled, 0);
	return count;
}
static DEVICE_ATTR_WO(reset);

static struct attribute *rng_stats_attrs[] = {
	&dev_attr_irqs.attr,
	&dev_attr_irqs_unhandled.attr,
	&dev_attr_requests.attr,
	&dev_attr_timeouts.attr,
	&dev_attr_latency_min_ns.attr,
	&dev_attr_latency_max_ns.attr,
	&dev_attr_latency_avg_ns.attr,
	&dev_attr_reset.attr,
	NULL,
};

static const struct attribute_group rng_stats_group = {
	.name	= "stats",
	.attrs	= rng_stats_attrs,
};

static const struct attribute_group *rng_groups[] = {
	&rng_stats_group,
	NULL,
};

/* --- PCI probe / remove ----------------------------------------------------- */

static int edu_rng_async_probe(struct pci_dev *pdev,
			       const struct pci_device_id *id)
{
	struct device *dev;
	int ret;

	ret = pci_enable_device(pdev);
	if (ret)
		return ret;

	ret = pci_request_regions(pdev, EDU_RNG_ASYNC_DEVICE_NAME);
	if (ret)
		goto err_disable;

	devmem = pci_iomap(pdev, 0, 0);
	if (!devmem) {
		ret = -ENOMEM;
		goto err_release;
	}

	iowrite32(IRQ_RANDOM_READY, devmem + REG_IRQ_STATUS); /* clear stale cause */
	pci_intx(pdev, 1); /* device interrupt ON */

	/*
	 * After the mapping (the handler reads registers), before the cdev
	 * (no ioctl until the IRQ is wired up).
	 */
	ret = request_irq(pdev->irq, edu_rng_async_irq, IRQF_SHARED,
			  EDU_RNG_ASYNC_DEVICE_NAME, pdev);
	if (ret)
		goto err_unmap;

	ret = alloc_chrdev_region(&devt, 0, 1, EDU_RNG_ASYNC_DEVICE_NAME);
	if (ret < 0)
		goto err_free_irq;

	cdev_init(&edu_cdev, &my_fops);
	ret = cdev_add(&edu_cdev, devt, 1);
	if (ret < 0)
		goto err_unregion;

	edu_class = class_create(EDU_RNG_ASYNC_DEVICE_NAME);
	if (IS_ERR(edu_class)) {
		ret = PTR_ERR(edu_class);
		goto err_cdev;
	}

	dev = device_create_with_groups(edu_class, &pdev->dev, devt, NULL,
					rng_groups, EDU_RNG_ASYNC_DEVICE_NAME);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto err_class;
	}

	dev_info(&pdev->dev, "edu_rng_async driver loaded (irq %d)\n", pdev->irq);
	return 0;

err_class:
	class_destroy(edu_class);
err_cdev:
	cdev_del(&edu_cdev);
err_unregion:
	unregister_chrdev_region(devt, 1);
err_free_irq:
	complete_all(&rand_done); /* release any waiter before the handler disappears */
	free_irq(pdev->irq, pdev);
err_unmap:
	pci_iounmap(pdev, devmem);
err_release:
	pci_release_regions(pdev);
err_disable:
	pci_disable_device(pdev);
	return ret;
}

static void edu_rng_async_remove(struct pci_dev *pdev)
{
	device_destroy(edu_class, devt);
	class_destroy(edu_class);
	cdev_del(&edu_cdev);
	unregister_chrdev_region(devt, 1);
	complete_all(&rand_done); /* wake any process still waiting for a number */
	free_irq(pdev->irq, pdev);
	pci_iounmap(pdev, devmem);
	pci_release_regions(pdev);
	pci_disable_device(pdev);
	dev_info(&pdev->dev, "edu_rng_async driver unloaded\n");
}

/* Which devices this driver handles. The empty entry marks the end of the list */
static const struct pci_device_id edu_rng_async_ids[] = {
	{ PCI_DEVICE(EDU_RNG_VENDOR_ID, EDU_RNG_DEVICE_ID) },
	{ 0, }
};
MODULE_DEVICE_TABLE(pci, edu_rng_async_ids);

static struct pci_driver edu_rng_async_driver = {
	.name		= EDU_RNG_ASYNC_DEVICE_NAME,
	.id_table	= edu_rng_async_ids,
	.probe		= edu_rng_async_probe,
	.remove		= edu_rng_async_remove,
};

module_pci_driver(edu_rng_async_driver);

MODULE_DESCRIPTION("Interrupt-driven driver for the edu asynchronous RNG");
MODULE_LICENSE("GPL");
