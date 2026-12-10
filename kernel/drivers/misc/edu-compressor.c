// SPDX-License-Identifier: GPL-2.0
/*
 * edu-compressor: driver for the COMP26020 "edu" PCI DEFLATE accelerator
 * (vendor 0x1234, device 0xbeef).
 *
 * Exposes /dev/edu-compressor as a byte stream: write() plain data, read()
 * compressed bytes back, poll() for readiness, ioctl() to (re)start a stream
 * at a given level, finish it, or fetch device counters.
 *
 * Concurrency model
 *   - edu_lock (mutex) serialises every operation that drives the device
 *     state machine or touches the bounce buffer / output cursor. It is
 *     never held while sleeping on edu_wq, so a blocked writer cannot stop
 *     a reader from draining the output that would unblock it.
 *   - irq_lock (spinlock) protects the interrupt-enable mask, shared between
 *     process context and the hard-IRQ handler.
 *   - The device has a single stream, so the char device is exclusive-open:
 *     a second open() gets -EBUSY instead of silently resetting the stream
 *     of the first opener.
 *
 * Observability: per-driver counters under
 *   /sys/class/edu_compressor/edu-compressor/stats/
 */
#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/pci.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/slab.h>
#include <linux/bits.h>
#include <linux/sysfs.h>
#include <uapi/misc/edu-compressor.h>

/* Device constants */
#define EDU_COMP_VENDOR_ID	0x1234
#define EDU_COMP_DEVICE_ID	0xbeef
#define EDU_COMP_IDENT		0x4544434dU	/* "EDCM" */
#define EDU_COMP_BUFFER_SIZE	(32 * 1024)
#define EDU_COMP_INPUT_BASE	0x01000
#define EDU_COMP_OUTPUT_BASE	0x09000

#define EDU_COMP_MAX_LEVEL	9
#define EDU_COMP_DEV_FILE	"edu-compressor"	/* -> /dev/edu-compressor */

/* Register offsets (datasheet appendix B) */
#define REG_ID			0x000
#define REG_VERSION		0x004
#define REG_COMMAND		0x008
#define REG_STATUS		0x00c
#define REG_INPUT_LENGTH	0x010
#define REG_OUTPUT_LENGTH	0x014
#define REG_LEVEL		0x018
#define REG_IRQ_STATUS		0x01c
#define REG_IRQ_ENABLE		0x020
#define REG_IRQ_ACK		0x024
#define REG_TOTAL_INPUT		0x028
#define REG_TOTAL_OUTPUT	0x02c
#define REG_BUFFER_SIZE		0x030
#define REG_ERROR		0x034

/* COMMAND bits */
#define CMD_RESET		BIT(0)
#define CMD_START		BIT(1)
#define CMD_SUBMIT		BIT(2)
#define CMD_OUTPUT_CONSUMED	BIT(3)
#define CMD_FINISH		BIT(4)

/* STATUS bits */
#define STATUS_READY		BIT(0)
#define STATUS_ACTIVE		BIT(1)
#define STATUS_INPUT_BUSY	BIT(2)
#define STATUS_OUTPUT_READY	BIT(3)
#define STATUS_FINISHING	BIT(4)
#define STATUS_DONE		BIT(5)
#define STATUS_ERROR		BIT(6)

/* Interrupt causes, same bits in IRQ_STATUS/ENABLE/ACK */
#define IRQ_INPUT_CONSUMED	BIT(0)
#define IRQ_OUTPUT_READY	BIT(1)
#define IRQ_DONE		BIT(2)
#define IRQ_ERROR		BIT(3)
#define IRQ_ALL (IRQ_INPUT_CONSUMED | IRQ_OUTPUT_READY | IRQ_DONE | IRQ_ERROR)

/* Causes that stay asserted while their condition holds */
#define IRQ_LEVEL_CAUSES	(IRQ_OUTPUT_READY | IRQ_DONE | IRQ_ERROR)

static unsigned int default_level = 6;
module_param(default_level, uint, 0644);
MODULE_PARM_DESC(default_level, "Compression level used on open() (0-9, default 6)");

static void __iomem *devmem;		/* mapped BAR0 */
static dev_t devt;
static struct cdev edu_cdev;
static struct class *edu_class;

static DEFINE_MUTEX(edu_lock);		/* serialises device commands + bounce */
static u8 *bounce;			/* kernel buffer between user memory and the device */
static u32 out_off;			/* bytes of the current output buffer already read */
static atomic_t edu_busy = ATOMIC_INIT(0);	/* exclusive-open flag */

static DECLARE_WAIT_QUEUE_HEAD(edu_wq);	/* processes waiting for a device event */
static DEFINE_SPINLOCK(irq_lock);	/* protects irq_enabled + REG_IRQ_ENABLE */
static u32 irq_enabled;			/* software copy of REG_IRQ_ENABLE */

/* --- Statistics ------------------------------------------------------------ */

static struct {
	atomic64_t streams;		/* successful START commands */
	atomic64_t bytes_in;		/* bytes accepted by write() */
	atomic64_t bytes_out;		/* bytes returned by read() */
	atomic64_t submits;		/* SUBMIT commands (input chunks) */
	atomic64_t output_buffers;	/* OUTPUT_CONSUMED commands */
	atomic64_t irqs;		/* interrupts handled */
	atomic64_t irqs_unhandled;	/* shared-line interrupts that were not ours */
	atomic64_t write_waits;		/* times write() had to sleep */
	atomic64_t read_waits;		/* times read() had to sleep */
	atomic64_t eagain;		/* O_NONBLOCK calls that returned -EAGAIN */
	atomic64_t io_errors;		/* calls that saw STATUS_ERROR */
	atomic64_t busy_opens;		/* open() rejected with -EBUSY */
} st;

#define STAT_INC(f)	atomic64_inc(&st.f)
#define STAT_ADD(f, n)	atomic64_add((n), &st.f)

/* read and write helpers */
static inline u32 reg_read(u32 reg)
{
	return ioread32(devmem + reg);
}

static inline void reg_write(u32 val, u32 reg)
{
	iowrite32(val, devmem + reg);
}

/* Replace the whole interrupt enable mask (process context) */
static void irq_set_enabled(u32 mask)
{
	unsigned long flags;

	spin_lock_irqsave(&irq_lock, flags);
	irq_enabled = mask;
	reg_write(irq_enabled, REG_IRQ_ENABLE);
	spin_unlock_irqrestore(&irq_lock, flags);
}

/* Re-enable some interrupt causes (process context) */
static void irq_unmask(u32 bits)
{
	unsigned long flags;

	spin_lock_irqsave(&irq_lock, flags);
	irq_enabled |= bits;
	reg_write(irq_enabled, REG_IRQ_ENABLE);
	spin_unlock_irqrestore(&irq_lock, flags);
}

/* --- Conditions on the STATUS register ------------------------------------ */

/* A new input chunk may be submitted */
static bool can_submit(u32 s)
{
	return (s & STATUS_ACTIVE) &&
	       !(s & (STATUS_INPUT_BUSY | STATUS_OUTPUT_READY |
		      STATUS_FINISHING | STATUS_ERROR));
}

/* write() should stop waiting: it can submit, or it never will */
static bool write_wakeup(u32 s)
{
	return can_submit(s) || (s & (STATUS_ERROR | STATUS_FINISHING)) ||
	       !(s & STATUS_ACTIVE);
}

/* read() has something to report: data, EOF or an error */
static bool can_read(u32 s)
{
	return (s & (STATUS_OUTPUT_READY | STATUS_DONE | STATUS_ERROR)) ||
	       !(s & STATUS_ACTIVE);
}

/* FINISH may be issued now, or never will be */
static bool finish_wakeup(u32 s)
{
	return !(s & (STATUS_INPUT_BUSY | STATUS_OUTPUT_READY)) ||
	       (s & STATUS_ERROR);
}

/* --- Device control (caller holds edu_lock) -------------------------------- */

/* Reset the device to its initial state; it leaves interrupts disabled */
static void edu_comp_reset(void)
{
	lockdep_assert_held(&edu_lock);
	reg_write(CMD_RESET, REG_COMMAND);
	irq_set_enabled(0);
	out_off = 0;
	wake_up_interruptible(&edu_wq);	/* blocked readers/writers re-check state */
}

/* (Re)start a compression stream: RESET, LEVEL, IRQ_ENABLE, START */
static int edu_comp_start(u32 level)
{
	lockdep_assert_held(&edu_lock);
	if (level > EDU_COMP_MAX_LEVEL)
		return -EINVAL;

	edu_comp_reset();		/* also ends any active stream */
	reg_write(level, REG_LEVEL);	/* only allowed while not ACTIVE */
	irq_set_enabled(IRQ_ALL);
	reg_write(CMD_START, REG_COMMAND);

	if (reg_read(REG_STATUS) & STATUS_ERROR) {
		STAT_INC(io_errors);
		return -EIO;
	}
	STAT_INC(streams);
	return 0;
}

/* --- Interrupt handler ----------------------------------------------------- */

static irqreturn_t edu_comp_irq(int irq, void *dev_id)
{
	u32 pending;

	spin_lock(&irq_lock);
	pending = reg_read(REG_IRQ_STATUS) & irq_enabled;
	if (!pending) {
		spin_unlock(&irq_lock);
		STAT_INC(irqs_unhandled);
		return IRQ_NONE;	/* not ours: IRQ line is shared */
	}

	/*
	 * OUTPUT_READY/DONE/ERROR stay asserted until user space reads the
	 * output (or restarts the device). Mask them, or this handler would
	 * run again immediately, forever. read() unmasks OUTPUT_READY after
	 * issuing OUTPUT_CONSUMED; START re-enables everything.
	 */
	irq_enabled &= ~(pending & IRQ_LEVEL_CAUSES);
	reg_write(irq_enabled, REG_IRQ_ENABLE);
	reg_write(pending, REG_IRQ_ACK);	/* write-one-to-clear */
	spin_unlock(&irq_lock);

	STAT_INC(irqs);
	wake_up_interruptible(&edu_wq);		/* waiters and poll() re-check STATUS */
	return IRQ_HANDLED;
}

/* --- File operations ------------------------------------------------------- */

static int edu_comp_open(struct inode *inode, struct file *file)
{
	int ret;

	if (atomic_cmpxchg(&edu_busy, 0, 1)) {
		STAT_INC(busy_opens);
		return -EBUSY;		/* one stream, one owner */
	}

	stream_open(inode, file);	/* a stream: no seeking, no file position */

	mutex_lock(&edu_lock);
	ret = edu_comp_start(READ_ONCE(default_level));
	mutex_unlock(&edu_lock);

	if (ret)
		atomic_set(&edu_busy, 0);
	return ret;
}

static int edu_comp_release(struct inode *inode, struct file *file)
{
	mutex_lock(&edu_lock);
	edu_comp_reset();		/* don't leave a half-finished stream behind */
	mutex_unlock(&edu_lock);
	atomic_set(&edu_busy, 0);
	return 0;
}

static ssize_t edu_comp_write(struct file *file, const char __user *buf,
			      size_t count, loff_t *ppos)
{
	u32 status;
	size_t n;
	ssize_t ret;

	if (count == 0)
		return 0;

	for (;;) {
		if (mutex_lock_interruptible(&edu_lock))
			return -ERESTARTSYS;

		status = reg_read(REG_STATUS);
		if (status & STATUS_ERROR) {
			STAT_INC(io_errors);
			ret = -EIO;
			goto out_unlock;
		}
		if (!(status & STATUS_ACTIVE) || (status & STATUS_FINISHING)) {
			ret = -EINVAL;		/* no stream, or already finishing */
			goto out_unlock;
		}
		if (can_submit(status))
			break;			/* keep the lock for the submit */

		mutex_unlock(&edu_lock);
		if (file->f_flags & O_NONBLOCK) {
			STAT_INC(eagain);
			return -EAGAIN;		/* input busy or output pending */
		}
		STAT_INC(write_waits);
		ret = wait_event_interruptible(edu_wq,
					       write_wakeup(reg_read(REG_STATUS)));
		if (ret)
			return ret;		/* interrupted by a signal */
	}

	n = min_t(size_t, count, EDU_COMP_BUFFER_SIZE);
	if (copy_from_user(bounce, buf, n)) {
		ret = -EFAULT;
		goto out_unlock;
	}
	memcpy_toio(devmem + EDU_COMP_INPUT_BASE, bounce, n);
	reg_write(n, REG_INPUT_LENGTH);
	reg_write(CMD_SUBMIT, REG_COMMAND);

	if (reg_read(REG_STATUS) & STATUS_ERROR) {
		STAT_INC(io_errors);
		ret = -EIO;
		goto out_unlock;
	}
	STAT_INC(submits);
	STAT_ADD(bytes_in, n);
	ret = n;

out_unlock:
	mutex_unlock(&edu_lock);
	return ret;
}

static ssize_t edu_comp_read(struct file *file, char __user *buf,
			     size_t count, loff_t *ppos)
{
	u32 status, out_len, n;
	ssize_t ret;

	if (count == 0)
		return 0;

	for (;;) {
		if (mutex_lock_interruptible(&edu_lock))
			return -ERESTARTSYS;

		status = reg_read(REG_STATUS);
		if (status & STATUS_ERROR) {
			STAT_INC(io_errors);
			ret = -EIO;
			goto out_unlock;
		}
		if (status & STATUS_OUTPUT_READY)
			break;			/* keep the lock for the copy */
		if ((status & STATUS_DONE) || !(status & STATUS_ACTIVE)) {
			ret = 0;		/* EOF: stream complete and drained */
			goto out_unlock;
		}

		mutex_unlock(&edu_lock);
		if (file->f_flags & O_NONBLOCK) {
			STAT_INC(eagain);
			return -EAGAIN;		/* no output yet */
		}
		STAT_INC(read_waits);
		ret = wait_event_interruptible(edu_wq,
					       can_read(reg_read(REG_STATUS)));
		if (ret)
			return ret;
	}

	out_len = reg_read(REG_OUTPUT_LENGTH);
	if (out_len > EDU_COMP_BUFFER_SIZE || out_off > out_len) {
		STAT_INC(io_errors);	/* never trust the device with a length */
		ret = -EIO;
		goto out_unlock;
	}
	n = min_t(u32, count, out_len - out_off);	/* user buffer may be smaller */
	memcpy_fromio(bounce, devmem + EDU_COMP_OUTPUT_BASE + out_off, n);
	if (copy_to_user(buf, bounce, n)) {
		ret = -EFAULT;
		goto out_unlock;
	}
	out_off += n;
	STAT_ADD(bytes_out, n);

	if (out_off == out_len) {			/* whole buffer handed out */
		out_off = 0;
		reg_write(CMD_OUTPUT_CONSUMED, REG_COMMAND);
		irq_unmask(IRQ_OUTPUT_READY);
		STAT_INC(output_buffers);
		wake_up_interruptible(&edu_wq);	/* writers may now submit */
	}
	ret = n;

out_unlock:
	mutex_unlock(&edu_lock);
	return ret;
}

static __poll_t edu_comp_poll(struct file *file, poll_table *wait)
{
	__poll_t mask = 0;
	u32 status;

	poll_wait(file, &edu_wq, wait);	/* register; does not sleep */

	status = reg_read(REG_STATUS);
	if (status & STATUS_ERROR)
		return EPOLLERR;
	if (can_read(status))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (can_submit(status))
		mask |= EPOLLOUT | EPOLLWRNORM;
	return mask;
}

static long edu_comp_finish(struct file *file)
{
	u32 status;
	long ret;

	for (;;) {
		if (mutex_lock_interruptible(&edu_lock))
			return -ERESTARTSYS;

		status = reg_read(REG_STATUS);
		if (status & STATUS_ERROR) {
			STAT_INC(io_errors);
			ret = -EIO;
			goto out_unlock;
		}
		if (!(status & STATUS_ACTIVE) || (status & STATUS_FINISHING)) {
			ret = -EINVAL;
			goto out_unlock;
		}
		if (!(status & (STATUS_INPUT_BUSY | STATUS_OUTPUT_READY)))
			break;

		mutex_unlock(&edu_lock);
		if (file->f_flags & O_NONBLOCK) {
			STAT_INC(eagain);
			return -EAGAIN;		/* drain output first */
		}
		ret = wait_event_interruptible(edu_wq,
					       finish_wakeup(reg_read(REG_STATUS)));
		if (ret)
			return ret;
	}
	reg_write(CMD_FINISH, REG_COMMAND);
	ret = 0;

out_unlock:
	mutex_unlock(&edu_lock);
	return ret;
}

static long edu_comp_ioctl(struct file *file, unsigned int cmd,
			   unsigned long arg)
{
	struct edu_comp_stats stats;
	unsigned int level;
	long ret;

	switch (cmd) {
	case EDU_COMP_IOC_RESET:
		if (mutex_lock_interruptible(&edu_lock))
			return -ERESTARTSYS;
		edu_comp_reset();
		mutex_unlock(&edu_lock);
		return 0;

	case EDU_COMP_IOC_START:
		if (copy_from_user(&level, (unsigned int __user *)arg,
				   sizeof(level)))
			return -EFAULT;
		if (mutex_lock_interruptible(&edu_lock))
			return -ERESTARTSYS;
		ret = edu_comp_start(level);
		mutex_unlock(&edu_lock);
		return ret;

	case EDU_COMP_IOC_FINISH:
		return edu_comp_finish(file);

	case EDU_COMP_IOC_GET_STATS:
		memset(&stats, 0, sizeof(stats));
		stats.status = reg_read(REG_STATUS);
		stats.error = reg_read(REG_ERROR);
		stats.total_input = reg_read(REG_TOTAL_INPUT);
		stats.total_output = reg_read(REG_TOTAL_OUTPUT);
		if (copy_to_user((struct edu_comp_stats __user *)arg, &stats,
				 sizeof(stats)))
			return -EFAULT;
		return 0;

	default:
		return -ENOTTY;
	}
}

static const struct file_operations edu_comp_fops = {
	.owner		= THIS_MODULE,
	.open		= edu_comp_open,
	.release	= edu_comp_release,
	.read		= edu_comp_read,
	.write		= edu_comp_write,
	.poll		= edu_comp_poll,
	.unlocked_ioctl	= edu_comp_ioctl,
	.llseek		= no_llseek,
};

/* --- sysfs: /sys/class/edu_compressor/edu-compressor/stats/ ---------------- */

#define EDU_STAT_ATTR(name)						\
static ssize_t name##_show(struct device *dev,				\
			   struct device_attribute *attr, char *buf)	\
{									\
	return sysfs_emit(buf, "%lld\n", atomic64_read(&st.name));	\
}									\
static DEVICE_ATTR_RO(name)

EDU_STAT_ATTR(streams);
EDU_STAT_ATTR(bytes_in);
EDU_STAT_ATTR(bytes_out);
EDU_STAT_ATTR(submits);
EDU_STAT_ATTR(output_buffers);
EDU_STAT_ATTR(irqs);
EDU_STAT_ATTR(irqs_unhandled);
EDU_STAT_ATTR(write_waits);
EDU_STAT_ATTR(read_waits);
EDU_STAT_ATTR(eagain);
EDU_STAT_ATTR(io_errors);
EDU_STAT_ATTR(busy_opens);

/* Compression ratio of everything seen so far, in thousandths (x1000) */
static ssize_t ratio_permille_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	s64 in = atomic64_read(&st.bytes_in);
	s64 out = atomic64_read(&st.bytes_out);

	return sysfs_emit(buf, "%lld\n", in ? div64_s64(out * 1000, in) : 0);
}
static DEVICE_ATTR_RO(ratio_permille);

/* Live hardware state, straight from the registers */
static ssize_t hw_status_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "status=0x%08x error=%u total_input=%u total_output=%u\n",
			  reg_read(REG_STATUS), reg_read(REG_ERROR),
			  reg_read(REG_TOTAL_INPUT), reg_read(REG_TOTAL_OUTPUT));
}
static DEVICE_ATTR_RO(hw_status);

/* Writing anything zeroes the software counters */
static ssize_t reset_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	atomic64_set(&st.streams, 0);
	atomic64_set(&st.bytes_in, 0);
	atomic64_set(&st.bytes_out, 0);
	atomic64_set(&st.submits, 0);
	atomic64_set(&st.output_buffers, 0);
	atomic64_set(&st.irqs, 0);
	atomic64_set(&st.irqs_unhandled, 0);
	atomic64_set(&st.write_waits, 0);
	atomic64_set(&st.read_waits, 0);
	atomic64_set(&st.eagain, 0);
	atomic64_set(&st.io_errors, 0);
	atomic64_set(&st.busy_opens, 0);
	return count;
}
static DEVICE_ATTR_WO(reset);

static struct attribute *edu_stats_attrs[] = {
	&dev_attr_streams.attr,
	&dev_attr_bytes_in.attr,
	&dev_attr_bytes_out.attr,
	&dev_attr_submits.attr,
	&dev_attr_output_buffers.attr,
	&dev_attr_irqs.attr,
	&dev_attr_irqs_unhandled.attr,
	&dev_attr_write_waits.attr,
	&dev_attr_read_waits.attr,
	&dev_attr_eagain.attr,
	&dev_attr_io_errors.attr,
	&dev_attr_busy_opens.attr,
	&dev_attr_ratio_permille.attr,
	&dev_attr_hw_status.attr,
	&dev_attr_reset.attr,
	NULL,
};

static const struct attribute_group edu_stats_group = {
	.name	= "stats",
	.attrs	= edu_stats_attrs,
};

static const struct attribute_group *edu_groups[] = {
	&edu_stats_group,
	NULL,
};

/* --- PCI probe / remove ----------------------------------------------------- */

static int edu_comp_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device *dev;
	u32 ident;
	int ret;

	ret = pci_enable_device(pdev);
	if (ret)
		return ret;

	ret = pci_request_regions(pdev, EDU_COMPRESSOR_DRV_NAME);
	if (ret)
		goto err_disable;

	devmem = pci_iomap(pdev, 0, 0);		/* all 128 KiB of BAR0 */
	if (!devmem) {
		ret = -ENOMEM;
		goto err_release;
	}

	ident = reg_read(REG_ID);		/* sanity check: is this really it? */
	if (ident != EDU_COMP_IDENT) {
		dev_err(&pdev->dev, "unexpected ID 0x%08x\n", ident);
		ret = -ENODEV;
		goto err_unmap;
	}

	bounce = kmalloc(EDU_COMP_BUFFER_SIZE, GFP_KERNEL);
	if (!bounce) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	reg_write(CMD_RESET, REG_COMMAND);	/* known state, device IRQs off */
	irq_enabled = 0;
	pci_intx(pdev, 1);

	ret = request_irq(pdev->irq, edu_comp_irq, IRQF_SHARED,
			  EDU_COMPRESSOR_DRV_NAME, pdev);
	if (ret)
		goto err_free_bounce;

	ret = alloc_chrdev_region(&devt, 0, 1, EDU_COMPRESSOR_DRV_NAME);
	if (ret < 0)
		goto err_free_irq;

	cdev_init(&edu_cdev, &edu_comp_fops);
	ret = cdev_add(&edu_cdev, devt, 1);
	if (ret < 0)
		goto err_unregion;

	edu_class = class_create(EDU_COMPRESSOR_DRV_NAME);
	if (IS_ERR(edu_class)) {
		ret = PTR_ERR(edu_class);
		goto err_cdev;
	}

	dev = device_create_with_groups(edu_class, &pdev->dev, devt, NULL,
					edu_groups, EDU_COMP_DEV_FILE);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto err_class;
	}

	dev_info(&pdev->dev, "edu_compressor loaded: ID 0x%08x version 0x%08x buffer %u irq %d\n",
		 ident, reg_read(REG_VERSION), reg_read(REG_BUFFER_SIZE),
		 pdev->irq);
	return 0;

err_class:
	class_destroy(edu_class);
err_cdev:
	cdev_del(&edu_cdev);
err_unregion:
	unregister_chrdev_region(devt, 1);
err_free_irq:
	free_irq(pdev->irq, pdev);
err_free_bounce:
	kfree(bounce);
err_unmap:
	pci_iounmap(pdev, devmem);
err_release:
	pci_release_regions(pdev);
err_disable:
	pci_disable_device(pdev);
	return ret;
}

static void edu_comp_remove(struct pci_dev *pdev)
{
	device_destroy(edu_class, devt);
	class_destroy(edu_class);
	cdev_del(&edu_cdev);
	unregister_chrdev_region(devt, 1);
	mutex_lock(&edu_lock);
	edu_comp_reset();			/* silence the device, wake any waiter */
	mutex_unlock(&edu_lock);
	free_irq(pdev->irq, pdev);
	kfree(bounce);
	pci_iounmap(pdev, devmem);
	pci_release_regions(pdev);
	pci_disable_device(pdev);
	dev_info(&pdev->dev, "edu_compressor unloaded\n");
}

static const struct pci_device_id edu_comp_ids[] = {
	{ PCI_DEVICE(EDU_COMP_VENDOR_ID, EDU_COMP_DEVICE_ID) },
	{ 0, }
};
MODULE_DEVICE_TABLE(pci, edu_comp_ids);

static struct pci_driver edu_comp_driver = {
	.name		= EDU_COMPRESSOR_DRV_NAME,
	.id_table	= edu_comp_ids,
	.probe		= edu_comp_probe,
	.remove		= edu_comp_remove,
};

module_pci_driver(edu_comp_driver);

MODULE_DESCRIPTION("Driver for the edu PCI DEFLATE compressor");
MODULE_LICENSE("GPL");
