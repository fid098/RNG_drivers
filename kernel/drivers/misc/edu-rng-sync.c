#include <linux/ioctl.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/io.h>
#include <uapi/misc/edu-rng-sync.h>
#include <linux/pci.h>
#include <linux/cdev.h>
#include <linux/device.h>

#define EDU_RNG_VENDOR_ID 0x1234
#define EDU_RNG_DEVICE_ID 0xcafe
#define REG_RANDOM 0x0
#define REG_SEED 0x4

static void __iomem *devmem = NULL; // Pointer to the mapped device memory

static dev_t devt; // Device number for the character device
static struct cdev edu_cdev; // Character device structure
static struct class *edu_class; // Device class for the character device

static long my_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	unsigned int data = 0x0; //used for reading and writing to user space

	switch (cmd) {
	case EDU_RNG_SYNC_IOCTL_RAND:
		data = ioread32(devmem + REG_RANDOM);
		if (copy_to_user((unsigned int __user *)arg, &data,
				 sizeof(data)))
			return -EFAULT;
		break;

	case EDU_RNG_SYNC_IOCTL_SEED:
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

static int edu_rng_sync_probe(struct pci_dev *pdev,
			      const struct pci_device_id *id)
{
	int ret; //holds the result

	ret = pci_enable_device(pdev); //enable the device
	if (ret)
		return ret;

	ret = pci_request_regions(
		pdev, EDU_RNG_SYNC_DEVICE_NAME); //request the regions
	if (ret)
		goto err_disable;

	devmem = pci_iomap(pdev, 0, 0); //map the device memory
	if (!devmem) {
		ret = -ENOMEM;
		goto err_release;
	}

	ret = alloc_chrdev_region(
		&devt, 0, 1,
		EDU_RNG_SYNC_DEVICE_NAME); //allocate a character device region

	if (ret < 0)
		goto err_unmap;

	cdev_init(&edu_cdev, &my_fops); //initialize the character device
	ret = cdev_add(&edu_cdev, devt, 1); //add the character device
	if (ret < 0)
		goto err_unregion;

	edu_class =
		class_create(EDU_RNG_SYNC_DEVICE_NAME); //create a device class
	if (IS_ERR(edu_class)) {
		ret = PTR_ERR(edu_class);
		goto err_cdev;
	}

	{
		struct device *dev = device_create(
			edu_class, &pdev->dev, devt, NULL,
			EDU_RNG_SYNC_DEVICE_NAME); //create the device file
		if (IS_ERR(dev)) {
			ret = PTR_ERR(dev);
			goto err_class;
		}
	}

	printk(KERN_INFO "edu_rng_sync driver loaded\n");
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
	device_destroy(edu_class, devt); //destroy the device file
	class_destroy(edu_class); //destroy the device class
	cdev_del(&edu_cdev); //delete the character device
	unregister_chrdev_region(devt,
				 1); //unregister the character device region
	pci_iounmap(pdev, devmem); //unmap the device memory
	pci_release_regions(pdev); //release the regions
	pci_disable_device(pdev); //disable the device
	printk(KERN_INFO "edu_rng_sync driver unloaded\n");
}

/* Which devices this driver handles. The empty entry marks the end of the list */
static const struct pci_device_id edu_rng_sync_ids[] = {
	{ PCI_DEVICE(EDU_RNG_VENDOR_ID, EDU_RNG_DEVICE_ID) },
	{
		0,
	}
};
MODULE_DEVICE_TABLE(pci, edu_rng_sync_ids);

/* Table of callbacks handed to the PCI subsystem */
static struct pci_driver edu_rng_sync_driver = {
	.name = EDU_RNG_SYNC_DEVICE_NAME,
	.id_table = edu_rng_sync_ids,
	.probe = edu_rng_sync_probe,
	.remove = edu_rng_sync_remove,
};

static int __init edu_rng_sync_init(void)
{
	return pci_register_driver(&edu_rng_sync_driver);
}

static void __exit edu_rng_sync_exit(void)
{
	pci_unregister_driver(&edu_rng_sync_driver);
}

module_init(edu_rng_sync_init);
module_exit(edu_rng_sync_exit);
MODULE_LICENSE("GPL");
