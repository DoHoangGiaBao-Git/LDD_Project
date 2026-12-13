/* sbpipe driver libraries */

// Loadable Kernel Module Libraries
#include <linux/init.h>         // __init, __exit macros
#include <linux/module.h>       // Core LKM: module_init, module_exit, module_param, MODULE_LICENSE, THIS_MODULE
#include <linux/kernel.h>       // pr_info(), pr_err(), printk() and macro container_of()
#include <linux/minmax.h>       // min(), min_t() for limiting read/write bytes

// File And Character Device Libraries
#include <linux/fs.h>           // file_operations, struct file, struct inode, alloc_chrdev_region(), stream_open(), noop_llseek
#include <linux/cdev.h>         // character device struct: struct cdev, cdev_init(), cdev_add(), cdev_del()
#include <linux/device.h>       // Automatically create node inside /dev and sysfs: class_create(), device_create(), device_destroy(), class_destroy()
#include <linux/uaccess.h>      // Safely transfer data between user space and kernel space: copy_from_user(), copy_to_user()

// SBPIPE Libraries
#include <linux/slab.h>         // Dynamically allocating memory inside Kernel for ring buffer: kzalloc(), kfree()
#include <linux/mutex.h>        // Mutex to protect ring buffer: struct mutex, mutex_init(), mutex_lock_interruptible(), mutex_unlock()
#include <linux/wait.h>         // Wait queue (Blocking I/O): wait_queue_head_t, init_waitqueue_head(), wait_event_interruptible(), wake_up_interruptible()
#include <linux/poll.h>         // Non-blocking I/O threads: poll_table, poll_wait(), EPOLLIN, EPOLLOUT, EPOLLHUP

#define NDEVS 2                 // 2 Devices: sbpipe0 and sbpipe1
#define ATOMIC_WRITE_MAX 64     // Max bytes to be written at once (No bytes from other write processes)

// Device Capacity
static int capacity = 4096;
module_param(capacity, int, 0444);
MODULE_PARM_DESC(capacity, "Device capacity (Default: 4096 bytes)");

// Device trace option
static int trace = 0;
module_param(trace, int, 0444);
MODULE_PARM_DESC(trace, "log each callback: 0 = off, 1 = on");

// Mutex option (for negative race-condition testing)
static bool disable_lock = false;
module_param(disable_lock, bool, 0644);
MODULE_PARM_DESC(disable_lock, "Disable mutex locking in read/write to test race conditions (Default: false)");

/* struct sbpipe_dev and driver variables */
struct sbpipe_dev {
        char *buf;                  // Dynamic Ring buffer
        size_t capacity;            // Capacity (byte)
        size_t head;                // Write position
        size_t tail;                // Read position
        size_t count;               // Current number of bytes inside buffer

        unsigned int readers;       // Read fd
        unsigned int writers;       // Write fd

        struct mutex lock;          // Mutex lock
        wait_queue_head_t read_q;   // Read queue
        wait_queue_head_t write_q;  // Write queue

        struct cdev cdev;           // Character Device map entry
};

// Driver variables
static struct sbpipe_dev devs[NDEVS];   // Device array
static dev_t base_dev;                  // Device Number
static struct class *sb_class;          // Create class /sys/class/sbpipe

// Return Device Number for device i
static dev_t sb_devt(int i)
{
        return MKDEV(MAJOR(base_dev), MINOR(base_dev) + i);
}

// Conditional lock helpers controlled by disable_lock module parameter
static inline int sbpipe_lock(struct sbpipe_dev *dev)
{
        if (!disable_lock) {
                if (mutex_lock_interruptible(&dev->lock))
                        return -ERESTARTSYS;
        }
        return 0;
}

static inline void sbpipe_unlock(struct sbpipe_dev *dev)
{
        if (!disable_lock)
                mutex_unlock(&dev->lock);
}

// Open Function
static int sbpipe_open(struct inode *inode, struct file *file)
{
        struct sbpipe_dev *dev =
                container_of(inode->i_cdev, struct sbpipe_dev, cdev);

        file->private_data = dev;

        // Get mutex lock to protect user counters
        if (mutex_lock_interruptible(&dev->lock))
                return -ERESTARTSYS;

        // Increase read/write counters
        if (file->f_mode & FMODE_READ)
                dev->readers++;
        if (file->f_mode & FMODE_WRITE)
                dev->writers++;

        if (trace)
                pr_info("sbpipe: open dev %td (readers=%u, writers=%u)\n",
                        dev - devs, dev->readers, dev->writers);

        mutex_unlock(&dev->lock);

        // Configure file in stream mode
        return stream_open(inode, file);
}

// Release Function
static int sbpipe_release(struct inode *inode, struct file *file)
{
        struct sbpipe_dev *dev = file->private_data;

        // Mutex lock to protect user counters
        mutex_lock(&dev->lock);

        // Decrease read/write counters
        if (file->f_mode & FMODE_READ)
                dev->readers--;
        if (file->f_mode & FMODE_WRITE)
                dev->writers--;

        if (trace)
                pr_info("sbpipe: release dev %td (readers=%u, writers=%u)\n",
                        dev - devs, dev->readers, dev->writers);
        mutex_unlock(&dev->lock);

        // Wake every process on both queues
        wake_up_interruptible_all(&dev->read_q);
        wake_up_interruptible_all(&dev->write_q);
        return 0;
}

// Read Function
static ssize_t sbpipe_read(struct file *file, char __user *buf,
                           size_t count, loff_t *ppos)
{
        struct sbpipe_dev *dev = file->private_data;
        size_t n, first_chunk, second_chunk;

        (void)ppos; // Stream device ignores file offset

        if (count == 0)
                return 0;

        // Acquire device mutex (skipped when disable_lock=1)
        if (sbpipe_lock(dev))
                return -ERESTARTSYS;

        // Loop until data arrives or no writers remain (prevents spurious wakeups)
        while (dev->count == 0) {
                if (dev->writers == 0) {
                        sbpipe_unlock(dev);
                        return 0; // EOF: buffer is empty and all write ends are closed
                }
                if (file->f_flags & O_NONBLOCK) {
                        sbpipe_unlock(dev);
                        return -EAGAIN; // Non-blocking mode: do not sleep
                }

                // MUST release lock before sleeping so writers can enter and produce data
                sbpipe_unlock(dev);
                if (wait_event_interruptible(dev->read_q,
                                             dev->count > 0 || dev->writers == 0))
                        return -ERESTARTSYS;

                // Re-acquire lock before re-evaluating the while condition
                if (sbpipe_lock(dev))
                        return -ERESTARTSYS;
        }

        // Calculate readable bytes and split into two chunks if wrapping around buffer end
        n = min(count, dev->count);
        first_chunk = min(n, dev->capacity - dev->tail);
        second_chunk = n - first_chunk;

        // Copy data to user space BEFORE updating ring buffer indices (preserves state on -EFAULT)
        if (copy_to_user(buf, dev->buf + dev->tail, first_chunk)) {
                sbpipe_unlock(dev);
                return -EFAULT;
        }
        if (second_chunk > 0 &&
            copy_to_user(buf + first_chunk, dev->buf, second_chunk)) {
                sbpipe_unlock(dev);
                return -EFAULT;
        }

        // Commit read transaction: advance tail pointer and decrease byte count
        dev->tail = (dev->tail + n) % dev->capacity;
        dev->count -= n;

        sbpipe_unlock(dev);

        // Wake up writers waiting for free buffer space
        wake_up_interruptible(&dev->write_q);
        return n;
}

// Write Function
static ssize_t sbpipe_write(struct file *file, const char __user *buf,
                            size_t count, loff_t *ppos)
{
        struct sbpipe_dev *dev = file->private_data;
        size_t min_space, free_space, n, first_chunk, second_chunk;

        (void)ppos; // Stream device ignores file offset

        if (count == 0)
                return 0;

        // Atomic write requirement: writes <= 64 bytes must wait for full 'count' free space
        min_space = (count <= ATOMIC_WRITE_MAX) ? count : 1;

        if (sbpipe_lock(dev))
                return -ERESTARTSYS;

        // Guard against custom module capacity smaller than ATOMIC_WRITE_MAX
        if (min_space > dev->capacity)
                min_space = dev->capacity;

        // Sleep while available space is smaller than required threshold
        while ((dev->capacity - dev->count) < min_space) {
                if (file->f_flags & O_NONBLOCK) {
                        sbpipe_unlock(dev);
                        return -EAGAIN;
                }

                // Release mutex before sleeping so readers can drain the buffer
                sbpipe_unlock(dev);
                if (wait_event_interruptible(dev->write_q,
                                             (dev->capacity - dev->count) >= min_space))
                        return -ERESTARTSYS;

                // Re-acquire mutex before re-checking free space
                if (sbpipe_lock(dev))
                        return -ERESTARTSYS;
        }

        // Calculate writable bytes and split into two chunks if wrapping around buffer end
        free_space = dev->capacity - dev->count;
        n = min(count, free_space);
        first_chunk = min(n, dev->capacity - dev->head);
        second_chunk = n - first_chunk;

        // Copy data from user space BEFORE updating head/count (preserves state on -EFAULT)
        if (copy_from_user(dev->buf + dev->head, buf, first_chunk)) {
                sbpipe_unlock(dev);
                return -EFAULT;
        }
        if (second_chunk > 0 &&
            copy_from_user(dev->buf, buf + first_chunk, second_chunk)) {
                sbpipe_unlock(dev);
                return -EFAULT;
        }

        // Commit write transaction: advance head pointer and increase byte count
        dev->head = (dev->head + n) % dev->capacity;
        dev->count += n;

        sbpipe_unlock(dev);

        // Wake up readers waiting for incoming data
        wake_up_interruptible(&dev->read_q);
        return n;
}

// Poll Function
static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
        struct sbpipe_dev *dev = file->private_data;
        __poll_t mask = 0;

        // Register both wait queues with VFS poll table (does not sleep here)
        poll_wait(file, &dev->read_q, wait);
        poll_wait(file, &dev->write_q, wait);

        // Inspect current buffer state under lock to build readiness bitmask
       	if (!disable_lock)
		mutex_lock(&dev->lock);

	if (dev->count > 0)
                mask |= EPOLLIN | EPOLLRDNORM;  // Readable: data is available
        if (dev->writers == 0)
                mask |= EPOLLHUP;               // Hangup: all writers closed
        if (dev->count < dev->capacity)
                mask |= EPOLLOUT | EPOLLWRNORM; // Writable: free space is available
        mutex_unlock(&dev->lock);

        return mask;
}

// VFS dispatch table: maps user-space system calls to driver callbacks
static const struct file_operations sbpipe_fops = {
        .owner          = THIS_MODULE,      // Pin module in memory while any fd is open
        .open           = sbpipe_open,
        .release        = sbpipe_release,
        .read           = sbpipe_read,
        .write          = sbpipe_write,
        .poll           = sbpipe_poll,
        .llseek         = noop_llseek,      // Reject seek operations with -ESPIPE
};

static int __init sbpipe_init(void)
{
        struct device *d;
        int ret, i;

        // Validate module parameter before allocating any kernel resources
        if (capacity <= 0) {
                pr_err("sbpipe: capacity must be > 0\n");
                return -EINVAL;
        }

        // Dynamically allocate a range of NDEVS consecutive device numbers
        ret = alloc_chrdev_region(&base_dev, 0, NDEVS, "sbpipe");
        if (ret)
                return ret;

        // Create sysfs device class (/sys/class/sbpipe)
        sb_class = class_create(THIS_MODULE, "sbpipe");
        if (IS_ERR(sb_class)) {
                ret = PTR_ERR(sb_class);
                goto err_unregister;
        }

        // Initialize state, register cdev, and publish /dev/sbpipe%d for each device
        for (i = 0; i < NDEVS; i++) {
                devs[i].buf = kzalloc(capacity, GFP_KERNEL);
                if (!devs[i].buf) {
                        ret = -ENOMEM;
                        goto err_devices;
                }
                devs[i].capacity = capacity;

                mutex_init(&devs[i].lock);
                init_waitqueue_head(&devs[i].read_q);
                init_waitqueue_head(&devs[i].write_q);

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

        pr_info("sbpipe: loaded, %d devices (capacity=%d, disable_lock=%d)\n",
                NDEVS, capacity, disable_lock);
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
MODULE_DESCRIPTION("sbpipe: multi-producer multi-consumer pipe character device");
