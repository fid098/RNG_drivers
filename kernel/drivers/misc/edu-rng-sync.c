// SPDX-License-Identifier: GPL-2.0
/*
 * edu-rng-sync: driver for the COMP26020 "edu" synchronous random number
 * generator (vendor 0x1234, device 0xcafe). Every MMIO read of REG_RANDOM
 * returns the next number of the device's PRNG sequence; REG_SEED resets it.
 *
 * Interfaces
 *   ioctl(EDU_RNG_SYNC_IOCTL_RAND / _SEED)  one 32-bit value / set seed
 *   read()                                   stream of random bytes
 *   /sys/class/edu_rng_sync/edu_rng_sync/stats/requests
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
#include <linux/atomic.h>
#include <linux/slab.h>
#include <linux/sched/signal.h>
#include <linux/sysfs.h>
#include <uapi/misc/edu-rng-sync.h>

#define EDU_RNG_VENDOR_ID 0x1234
#define EDU_RNG_DEVICE_ID 0xcafe
#define REG_RANDOM 0x0
#define REG_SEED 0x4

#define READ_CHUNK_WORDS 256	/* read(): words fetched per copy_to_user */

static void __iomem *devmem;	/* mapped BAR0 */
static dev_t devt;
static struct cdev edu_cdev;
static struct class *edu_class;

static atomic64_t requests;	/* 32-bit values produced */

static long my_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	unsigned int data = 0;

	switch (cmd) {
	case EDU_RNG_SYNC_IOCTL_RAND:
		data = ioread32(devmem + REG_RANDOM);
		atomic64_inc(&requests);
		if (copy_to_user((unsigned int __user *)arg, &data, sizeof(data)))
			return -EFAULT;
		break;

	case EDU_RNG_SYNC_IOCTL_SEED:
		if (copy_from_user(&data, (unsigned int __user *)arg, sizeof(data)))
			return -EFAULT;
		iowrite32(data, devmem + REG_SEED);
		break;

	default:
		return -ENOTTY; /* "inappropriate ioctl for this device" */
	}
	return 0;
}

/* read(): fill the user buffer with random bytes */
static ssize_t my_read(struct file *file, char __user *buf, size_t count,
		       loff_t *ppos)
{
	u32 *words;
	size_t done = 0;

	words = kmalloc_array(READ_CHUNK_WORDS, sizeof(u32), GFP_KERNEL);
	if (!words)
		return -ENOMEM;

	while (done < count) {
		size_t chunk = min_t(size_t, count - done,
				     READ_CHUNK_WORDS * sizeof(u32));
		size_t nwords = DIV_ROUND_UP(chunk, sizeof(u32));
		size_t i;

		for (i = 0; i < nwords; i++)
			words[i] = ioread32(devmem + REG_RANDOM);
		atomic64_add(nwords, &requests);

		if (copy_to_user(buf + done, words, chunk)) {
			if (!done)
				done = -EFAULT;
			break;
		}
		done += chunk;

		if (signal_pending(current))
			break;
		cond_resched();
	}
	kfree(words);
	return done;
}

static const struct file_operations my_fops = {
	.owner		= THIS_MODULE,
	.open		= stream_open,
	.read		= my_read,
	.unlocked_ioctl	= my_ioctl,
	.llseek		= no_llseek,
};

static ssize_t requests_show(struct device *d, struct device_attribute *a,
			     char *buf)
{
	return sysfs_emit(buf, "%lld\n", atomic64_read(&requests));
}
static DEVICE_ATTR_RO(requests);

static struct attribute *rng_stats_attrs[] = {
	&dev_attr_requests.attr,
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

static int edu_rng_sync_probe(struct pci_dev *pdev,
			      const struct pci_device_id *id)
{
	struct device *dev;
	int ret;

	ret = pci_enable_device(pdev);
	if (ret)
		return ret;

	ret = pci_request_regions(pdev, EDU_RNG_SYNC_DEVICE_NAME);
	if (ret)
		goto err_disable;

	devmem = pci_iomap(pdev, 0, 0);
	if (!devmem) {
		ret = -ENOMEM;
		goto err_release;
	}

	ret = alloc_chrdev_region(&devt, 0, 1, EDU_RNG_SYNC_DEVICE_NAME);
	if (ret < 0)
		goto err_unmap;

	cdev_init(&edu_cdev, &my_fops);
	ret = cdev_add(&edu_cdev, devt, 1);
	if (ret < 0)
		goto err_unregion;

	edu_class = class_create(EDU_RNG_SYNC_DEVICE_NAME);
	if (IS_ERR(edu_class)) {
		ret = PTR_ERR(edu_class);
		goto err_cdev;
	}

	dev = device_create_with_groups(edu_class, &pdev->dev, devt, NULL,
					rng_groups, EDU_RNG_SYNC_DEVICE_NAME);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto err_class;
	}

	dev_info(&pdev->dev, "edu_rng_sync driver loaded\n");
	return 0;

err_class:
	class_destroy(edu_class);
err_cdev:
	cdev_del(&edu_cdev);
err_unregion:
	unregister_chrdev_region(devt, 1);
err_unmap:
	pci_iounmap(pdev, devmem);
err_release:
	pci_release_regions(pdev);
err_disable:
	pci_disable_device(pdev);
	return ret;
}

static void edu_rng_sync_remove(struct pci_dev *pdev)
{
	device_destroy(edu_class, devt);
	class_destroy(edu_class);
	cdev_del(&edu_cdev);
	unregister_chrdev_region(devt, 1);
	pci_iounmap(pdev, devmem);
	pci_release_regions(pdev);
	pci_disable_device(pdev);
	dev_info(&pdev->dev, "edu_rng_sync driver unloaded\n");
}

/* Which devices this driver handles. The empty entry marks the end of the list */
static const struct pci_device_id edu_rng_sync_ids[] = {
	{ PCI_DEVICE(EDU_RNG_VENDOR_ID, EDU_RNG_DEVICE_ID) },
	{ 0, }
};
MODULE_DEVICE_TABLE(pci, edu_rng_sync_ids);

static struct pci_driver edu_rng_sync_driver = {
	.name		= EDU_RNG_SYNC_DEVICE_NAME,
	.id_table	= edu_rng_sync_ids,
	.probe		= edu_rng_sync_probe,
	.remove		= edu_rng_sync_remove,
};

module_pci_driver(edu_rng_sync_driver);

MODULE_DESCRIPTION("Driver for the edu synchronous RNG");
MODULE_LICENSE("GPL");
