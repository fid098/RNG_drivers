#include <linux/ioctl.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/io.h>
#include <uapi/misc/edu-rng-async.h>
#include <linux/pci.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/completion.h>

#define EDU_RNG_VENDOR_ID 0x1234
#define EDU_RNG_DEVICE_ID 0xf00d

// Register offsets
#define REG_RANDOM 0x0
#define REG_SEED 0x4
#define REG_COMMAND 0x8
#define REG_STATUS 0xc
#define REG_IRQ_STATUS 0x10

// Command and status register bits
#define CMD_GENERATE (1U << 0)
#define STATUS_BUSY (1U << 0)
#define STATUS_READY (1U << 1)
#define IRQ_RANDOM_READY (1U << 0)

#define RAND_TIMEOUT_MS 100 // datasheet: generation < 10 ms

static void __iomem *devmem = NULL; // Pointer to the mapped device memory

static dev_t devt; // Device number for the character device
static struct cdev edu_cdev; // Character device structure
static struct class *edu_class; // Device class for the character device

static DECLARE_COMPLETION(rand_done); // defines and initialises a completion
static u32 last_random; // written by the IRQ handler, read by ioctl

/* Interrupt handler: runs in interrupt context, so it must be fast and never sleep */
static irqreturn_t edu_rng_async_irq(int irq, void *dev_id)
{
	u32 irq_status = ioread32(devmem + REG_IRQ_STATUS);

	if (!(irq_status & IRQ_RANDOM_READY))
		return IRQ_NONE; // not ours: the IRQ line is shared

	last_random = ioread32(devmem + REG_RANDOM);
	iowrite32(IRQ_RANDOM_READY, devmem + REG_IRQ_STATUS); // acknowledge (write-one-to-clear)
	complete(&rand_done); // wake the ioctl
	return IRQ_HANDLED;
}

static long my_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	unsigned int data = 0x0; //used for reading and writing to user space

	switch (cmd) {
	case EDU_RNG_ASYNC_IOCTL_RAND:
		reinit_completion(&rand_done); // reset BEFORE starting, to avoid a race
		iowrite32(CMD_GENERATE, devmem + REG_COMMAND); // start generation
		if (!wait_for_completion_timeout(
			    &rand_done,
			    msecs_to_jiffies(RAND_TIMEOUT_MS))) // sleep until the IRQ handler completes
			return -ETIMEDOUT;
		data = last_random;
		if (copy_to_user((unsigned int __user *)arg, &data,
				 sizeof(data)))
			return -EFAULT;
		break;

	case EDU_RNG_ASYNC_IOCTL_SEED:
		if (copy_from_user(&data, (unsigned int __user *)arg,
				   sizeof(data)))
			return -EFAULT;
		iowrite32(data, devmem + REG_SEED);
		break;

	default:
		return -ENOTTY; /* "inappropriate ioctl for this device" */
	}
	return 0;
}

static struct file_operations my_fops = {
	.unlocked_ioctl = my_ioctl,
};

static int edu_rng_async_probe(struct pci_dev *pdev,
			       const struct pci_device_id *id)
{
	int ret; //holds the result

	ret = pci_enable_device(pdev); //enable the device
	if (ret)
		return ret;

	ret = pci_request_regions(
		pdev, EDU_RNG_ASYNC_DEVICE_NAME); //request the regions
	if (ret)
		goto err_disable;

	devmem = pci_iomap(pdev, 0, 0); //map the device memory
	if (!devmem) {
		ret = -ENOMEM;
		goto err_release;
	}

	iowrite32(IRQ_RANDOM_READY, devmem + REG_IRQ_STATUS); // clear any stale cause
	pci_intx(pdev, 1); // device interrupt ON

	/* after the mapping (the handler reads registers),
	 * before the cdev (no ioctl until the IRQ is wired up) */
	ret = request_irq(pdev->irq, edu_rng_async_irq, IRQF_SHARED,
			  EDU_RNG_ASYNC_DEVICE_NAME, pdev);
	if (ret)
		goto err_unmap;

	ret = alloc_chrdev_region(
		&devt, 0, 1,
		EDU_RNG_ASYNC_DEVICE_NAME); //allocate a character device region
	if (ret < 0)
		goto err_free_irq;

	cdev_init(&edu_cdev, &my_fops); //initialize the character device
	ret = cdev_add(&edu_cdev, devt, 1); //add the character device
	if (ret < 0)
		goto err_unregion;

	edu_class =
		class_create(EDU_RNG_ASYNC_DEVICE_NAME); //create a device class
	if (IS_ERR(edu_class)) {
		ret = PTR_ERR(edu_class);
		goto err_cdev;
	}

	{
		struct device *dev = device_create(
			edu_class, &pdev->dev, devt, NULL,
			EDU_RNG_ASYNC_DEVICE_NAME); //create the device file
		if (IS_ERR(dev)) {
			ret = PTR_ERR(dev);
			goto err_class;
		}
	}

	printk(KERN_INFO "edu_rng_async driver loaded (irq %d)\n", pdev->irq);
	return 0;

err_class:
	class_destroy(edu_class);
err_cdev:
	cdev_del(&edu_cdev);
err_unregion:
	unregister_chrdev_region(devt, 1);
err_free_irq:
	complete_all(&rand_done); // release any waiter before the handler disappears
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
	device_destroy(edu_class, devt); //destroy the device file
	class_destroy(edu_class); //destroy the device class
	cdev_del(&edu_cdev); //delete the character device
	unregister_chrdev_region(devt,
				 1); //unregister the character device region
	complete_all(&rand_done); //wake any process still waiting for a number
	free_irq(pdev->irq, pdev); //release the interrupt line
	pci_iounmap(pdev, devmem); //unmap the device memory
	pci_release_regions(pdev); //release the regions
	pci_disable_device(pdev); //disable the device
	printk(KERN_INFO "edu_rng_async driver unloaded\n");
}

/* Which devices this driver handles. The empty entry marks the end of the list */
static const struct pci_device_id edu_rng_async_ids[] = {
	{ PCI_DEVICE(EDU_RNG_VENDOR_ID, EDU_RNG_DEVICE_ID) },
	{
		0,
	}
};
MODULE_DEVICE_TABLE(pci, edu_rng_async_ids);

/* Table of callbacks handed to the PCI subsystem */
static struct pci_driver edu_rng_async_driver = {
	.name = EDU_RNG_ASYNC_DEVICE_NAME,
	.id_table = edu_rng_async_ids,
	.probe = edu_rng_async_probe,
	.remove = edu_rng_async_remove,
};

static int __init edu_rng_async_init(void)
{
	return pci_register_driver(&edu_rng_async_driver);
}

static void __exit edu_rng_async_exit(void)
{
	pci_unregister_driver(&edu_rng_async_driver);
}

module_init(edu_rng_async_init);
module_exit(edu_rng_async_exit);
MODULE_LICENSE("GPL");
