// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/minmax.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/version.h>

#define NDEVS           2
#define ATOMIC_WRITE_SZ 64

static int capacity = 4096;
module_param(capacity, int, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity in bytes (default 4096)");

struct sbpipe_dev {
	char *buf;
	size_t size;
	size_t head;
	size_t tail;
	size_t count;
	unsigned int writers;
	struct mutex lock;
	wait_queue_head_t read_wq;
	wait_queue_head_t write_wq;
	struct cdev cdev;
};

static struct sbpipe_dev devs[NDEVS];
static dev_t base_dev;
static struct class *sb_class;

#ifdef BUG_NO_LOCK
#define sb_lock_interruptible(d)   (0)
#define sb_lock(d)                 do {} while (0)
#define sb_unlock(d)               do {} while (0)
#else
#define sb_lock_interruptible(d)   mutex_lock_interruptible(&(d)->lock)
#define sb_lock(d)                 mutex_lock(&(d)->lock)
#define sb_unlock(d)               mutex_unlock(&(d)->lock)
#endif

static dev_t sb_devt(int i)
{
	return MKDEV(MAJOR(base_dev), MINOR(base_dev) + i);
}

static int sbpipe_open(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev =
		container_of(inode->i_cdev, struct sbpipe_dev, cdev);

	file->private_data = dev;

	if (file->f_mode & FMODE_WRITE) {
		if (sb_lock_interruptible(dev))
			return -ERESTARTSYS;
		dev->writers++;
		sb_unlock(dev);
	}

	return stream_open(inode, file);
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev = file->private_data;

	if (file->f_mode & FMODE_WRITE) {
		sb_lock(dev);
		if (dev->writers > 0)
			dev->writers--;
		if (dev->writers == 0)
			wake_up_interruptible(&dev->read_wq);
		sb_unlock(dev);
	}
	return 0;
}

static ssize_t sbpipe_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	size_t n, chunk1, chunk2;

	if (count == 0)
		return 0;

	if (sb_lock_interruptible(dev))
		return -ERESTARTSYS;

	while (dev->count == 0) {
		if (dev->writers == 0) {
			sb_unlock(dev);
			return 0; /* EOF */
		}
		sb_unlock(dev);

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		if (wait_event_interruptible(dev->read_wq,
					     dev->count > 0 || dev->writers == 0))
			return -ERESTARTSYS;

		if (sb_lock_interruptible(dev))
			return -ERESTARTSYS;
	}

	n = min_t(size_t, count, dev->count);
	chunk1 = min_t(size_t, n, dev->size - dev->tail);
	chunk2 = n - chunk1;

	if (copy_to_user(buf, dev->buf + dev->tail, chunk1)) {
		sb_unlock(dev);
		return -EFAULT;
	}
	if (chunk2 > 0 && copy_to_user(buf + chunk1, dev->buf, chunk2)) {
		sb_unlock(dev);
		return -EFAULT;
	}

	dev->tail = (dev->tail + n) % dev->size;
	dev->count -= n;

	sb_unlock(dev);
	wake_up_interruptible(&dev->write_wq);
	return n;
}

static ssize_t sbpipe_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	size_t needed, free_space, to_write, chunk1, chunk2;

	if (count == 0)
		return 0;

	if (count <= ATOMIC_WRITE_SZ && count > dev->size)
		return -ENOSPC;

	needed = (count <= ATOMIC_WRITE_SZ) ? count : 1;

	if (sb_lock_interruptible(dev))
		return -ERESTARTSYS;

	while ((dev->size - dev->count) < needed) {
		sb_unlock(dev);

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		if (wait_event_interruptible(dev->write_wq,
					     (dev->size - dev->count) >= needed))
			return -ERESTARTSYS;

		if (sb_lock_interruptible(dev))
			return -ERESTARTSYS;
	}

	free_space = dev->size - dev->count;
	to_write = min_t(size_t, count, free_space);
	chunk1 = min_t(size_t, to_write, dev->size - dev->head);
	chunk2 = to_write - chunk1;

	if (copy_from_user(dev->buf + dev->head, buf, chunk1)) {
		sb_unlock(dev);
		return -EFAULT;
	}
	if (chunk2 > 0 && copy_from_user(dev->buf, buf + chunk1, chunk2)) {
		sb_unlock(dev);
		return -EFAULT;
	}

	dev->head = (dev->head + to_write) % dev->size;
	dev->count += to_write;

	sb_unlock(dev);
	wake_up_interruptible(&dev->read_wq);
	return to_write;
}

static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
	struct sbpipe_dev *dev = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &dev->read_wq, wait);
	poll_wait(file, &dev->write_wq, wait);

	sb_lock(dev);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	else if (dev->writers == 0)
		mask |= EPOLLIN | EPOLLRDNORM | EPOLLHUP;

	if (dev->count < dev->size)
		mask |= EPOLLOUT | EPOLLWRNORM;
	sb_unlock(dev);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
};

static int __init sbpipe_init(void)
{
	struct device *d;
	int i, ret;

	if (capacity <= 0) {
		pr_err("sbpipe: capacity must be > 0 (got %d)\n", capacity);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&base_dev, 0, NDEVS, "sbpipe");
	if (ret)
		return ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	sb_class = class_create("sbpipe");
#else
	sb_class = class_create(THIS_MODULE, "sbpipe");
#endif
	if (IS_ERR(sb_class)) {
		ret = PTR_ERR(sb_class);
		goto err_unregister;
	}

	for (i = 0; i < NDEVS; i++) {
		devs[i].buf = kmalloc(capacity, GFP_KERNEL);
		if (!devs[i].buf) {
			ret = -ENOMEM;
			goto err_devices;
		}
		devs[i].size = capacity;
		devs[i].head = 0;
		devs[i].tail = 0;
		devs[i].count = 0;
		devs[i].writers = 0;
		mutex_init(&devs[i].lock);
		init_waitqueue_head(&devs[i].read_wq);
		init_waitqueue_head(&devs[i].write_wq);

		cdev_init(&devs[i].cdev, &sbpipe_fops);
		devs[i].cdev.owner = THIS_MODULE;
		ret = cdev_add(&devs[i].cdev, sb_devt(i), 1);
		if (ret) {
			kfree(devs[i].buf);
			goto err_devices;
		}

		d = device_create(sb_class, NULL, sb_devt(i), NULL, "sbpipe%d", i);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			goto err_cdev;
		}
	}

	pr_info("sbpipe: loaded, %d devices at major %u, capacity=%d\n",
		NDEVS, MAJOR(base_dev), capacity);
	return 0;

err_cdev:
	cdev_del(&devs[i].cdev);
	kfree(devs[i].buf);
err_devices:
	while (--i >= 0) {
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
		kfree(devs[i].buf);
	}
	class_destroy(sb_class);
err_unregister:
	unregister_chrdev_region(base_dev, NDEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i = NDEVS;

	while (--i >= 0) {
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
		kfree(devs[i].buf);
	}
	class_destroy(sb_class);
	unregister_chrdev_region(base_dev, NDEVS);
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ELT3297 Final Project: sbpipe character driver");
