// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe - character device hoat dong nhu pipe, phat trien tu simplebuf (Lab 5).
 *
 * Hai thiet bi /dev/sbpipe0 va /dev/sbpipe1. Moi thiet bi co ring buffer
 * rieng (capacity byte), mutex rieng va hai wait queue rieng (readq, writeq).
 * Cac thiet bi khong dung chung trang thai.
 *
 * Bat bien cua moi thiet bi (dung khi giu dev->lock):
 *   0 <= head < capacity
 *   0 <= count <= capacity
 *   du lieu hop le nam o buf[head], buf[head+1], ... buf[(head+count-1) % capacity]
 *   vi tri ghi tiep theo: tail = (head + count) % capacity
 */
#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/minmax.h>

#define DEVICE_NAME   "sbpipe"
#define DEVICE_COUNT  2
#define SBPIPE_ATOMIC 64            /* write() <= 64 byte: luu tron mot lan */
#define CAPACITY_MIN  SBPIPE_ATOMIC
#define CAPACITY_MAX  (1U << 20)

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Dung luong ring buffer moi thiet bi (byte, 64..1048576, mac dinh 4096)");

struct sbpipe_device {
    struct cdev cdev;
    dev_t devt;
    struct mutex lock;              /* bao ve buf, head, count, nreaders, nwriters */
    wait_queue_head_t readq;        /* tien trinh doc cho du lieu (va poll POLLIN) */
    wait_queue_head_t writeq;       /* tien trinh ghi cho cho trong (va poll POLLOUT) */
    char *buf;                      /* ring buffer, capacity byte */
    size_t head;                    /* vi tri byte cu nhat */
    size_t count;                   /* so byte dang co trong buffer */
    unsigned int nreaders;          /* so file dang mo co quyen doc */
    unsigned int nwriters;          /* so file dang mo co quyen ghi */
};

static struct sbpipe_device devices[DEVICE_COUNT];
static dev_t base_devt;
static struct class *sbclass;

/* Hai ham chep du lieu duoi day chi duoc goi khi dang giu dev->lock. */

/* Chep n byte cu nhat ra user, chua xoa khoi buffer. */
static int sb_copy_out(struct sbpipe_device *dev, char __user *ubuf, size_t n)
{
    size_t first = min_t(size_t, n, capacity - dev->head);

    if (copy_to_user(ubuf, dev->buf + dev->head, first))
        return -EFAULT;
    if (n > first && copy_to_user(ubuf + first, dev->buf, n - first))
        return -EFAULT;
    return 0;
}

/* Chep n byte tu user vao vung trong sau tail, chua tang count. */
static int sb_copy_in(struct sbpipe_device *dev, const char __user *ubuf, size_t n)
{
    size_t tail = (dev->head + dev->count) % capacity;
    size_t first = min_t(size_t, n, capacity - tail);

    if (copy_from_user(dev->buf + tail, ubuf, first))
        return -EFAULT;
    if (n > first && copy_from_user(dev->buf, ubuf + first, n - first))
        return -EFAULT;
    return 0;
}

static int sbpipe_open(struct inode *inode, struct file *filp)
{
    struct sbpipe_device *dev;

    dev = container_of(inode->i_cdev, struct sbpipe_device, cdev);
    filp->private_data = dev;
    stream_open(inode, filp);       /* khong co vi tri file: lseek/pread -> ESPIPE */

    if (mutex_lock_interruptible(&dev->lock))
        return -ERESTARTSYS;
    if (filp->f_mode & FMODE_READ)
        dev->nreaders++;
    if (filp->f_mode & FMODE_WRITE)
        WRITE_ONCE(dev->nwriters, dev->nwriters + 1);
    mutex_unlock(&dev->lock);

    pr_debug("sbpipe: open minor %u (r=%u w=%u)\n",
             MINOR(dev->devt), dev->nreaders, dev->nwriters);
    return 0;
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
    struct sbpipe_device *dev = filp->private_data;
    bool last_writer = false;

    mutex_lock(&dev->lock);
    if (filp->f_mode & FMODE_READ)
        dev->nreaders--;
    if (filp->f_mode & FMODE_WRITE) {
        WRITE_ONCE(dev->nwriters, dev->nwriters - 1);
        last_writer = (dev->nwriters == 0);
    }
    mutex_unlock(&dev->lock);

    /* Khong con ai ghi: tien trinh doc dang ngu phai thuc day de tra ve 0. */
    if (last_writer)
        wake_up_interruptible(&dev->readq);
    return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
                           size_t len, loff_t *ppos)
{
    struct sbpipe_device *dev = filp->private_data;
    size_t n;
    int ret;

    if (len == 0)
        return 0;

    if (mutex_lock_interruptible(&dev->lock))
        return -ERESTARTSYS;

    while (dev->count == 0) {
        if (dev->nwriters == 0) {           /* rong va khong con ai ghi: EOF */
            mutex_unlock(&dev->lock);
            return 0;
        }
        if (filp->f_flags & O_NONBLOCK) {
            mutex_unlock(&dev->lock);
            return -EAGAIN;
        }
        /* (R1) nha lock truoc khi ngu de tien trinh ghi vao duoc */
        mutex_unlock(&dev->lock);
        /* (R2) ngu cho den khi co du lieu hoac khong con ai ghi */
        if (wait_event_interruptible(dev->readq,
                                     READ_ONCE(dev->count) > 0 ||
                                     READ_ONCE(dev->nwriters) == 0))
            return -ERESTARTSYS;
        /* (R3) lay lai lock; vong while kiem tra lai dieu kien vi tien
         * trinh doc khac co the da lay het du lieu truoc */
        if (mutex_lock_interruptible(&dev->lock))
            return -ERESTARTSYS;
    }

    n = min_t(size_t, len, dev->count);
    ret = sb_copy_out(dev, ubuf, n);
    if (ret) {                              /* EFAULT: buffer giu nguyen */
        mutex_unlock(&dev->lock);
        return ret;
    }
    dev->head = (dev->head + n) % capacity;
    WRITE_ONCE(dev->count, dev->count - n);
    mutex_unlock(&dev->lock);

    /* (R4) da giai phong n byte: danh thuc tien trinh ghi va poll(POLLOUT) */
    wake_up_interruptible(&dev->writeq);
    return n;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
                            size_t len, loff_t *ppos)
{
    struct sbpipe_device *dev = filp->private_data;
    size_t need, n;
    int ret;

    if (len == 0)
        return 0;

    /* <= 64 byte: phai co du cho cho ca lan ghi, khong bao gio ghi mot phan */
    need = (len <= SBPIPE_ATOMIC) ? len : 1;

    if (mutex_lock_interruptible(&dev->lock))
        return -ERESTARTSYS;

    while (capacity - dev->count < need) {
        if (filp->f_flags & O_NONBLOCK) {
            mutex_unlock(&dev->lock);
            return -EAGAIN;
        }
        /* (W1) nha lock truoc khi ngu de tien trinh doc vao duoc */
        mutex_unlock(&dev->lock);
        /* (W2) ngu cho den khi du cho trong */
        if (wait_event_interruptible(dev->writeq,
                                     capacity - READ_ONCE(dev->count) >= need))
            return -ERESTARTSYS;
        /* (W3) lay lai lock va kiem tra lai: tien trinh ghi khac co the
         * da chiem cho trong truoc */
        if (mutex_lock_interruptible(&dev->lock))
            return -ERESTARTSYS;
    }

    n = min_t(size_t, len, capacity - dev->count);
    ret = sb_copy_in(dev, ubuf, n);
    if (ret) {                              /* EFAULT: count khong doi */
        mutex_unlock(&dev->lock);
        return ret;
    }
    WRITE_ONCE(dev->count, dev->count + n);
    mutex_unlock(&dev->lock);

    /* (W4) co du lieu moi: danh thuc tien trinh doc va poll(POLLIN) */
    wake_up_interruptible(&dev->readq);
    return n;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
    struct sbpipe_device *dev = filp->private_data;
    __poll_t mask = 0;

    poll_wait(filp, &dev->readq, wait);
    poll_wait(filp, &dev->writeq, wait);

    mutex_lock(&dev->lock);
    if (dev->count > 0)
        mask |= EPOLLIN | EPOLLRDNORM;
    if (dev->count < capacity)
        mask |= EPOLLOUT | EPOLLWRNORM;
    if (dev->count == 0 && dev->nwriters == 0)
        mask |= EPOLLHUP;                   /* read() se tra ve 0 ngay */
    mutex_unlock(&dev->lock);
    return mask;
}

static const struct file_operations sbpipe_fops = {
    .owner = THIS_MODULE,
    .open = sbpipe_open,
    .release = sbpipe_release,
    .read = sbpipe_read,
    .write = sbpipe_write,
    .poll = sbpipe_poll,
};

static void sbpipe_free_buffers(void)
{
    int i;

    for (i = 0; i < DEVICE_COUNT; i++) {
        kvfree(devices[i].buf);
        devices[i].buf = NULL;
    }
}

static int __init sbpipe_init(void)
{
    struct device *dev;
    int ret, i, n_cdev = 0, n_dev = 0;

    if (capacity < CAPACITY_MIN || capacity > CAPACITY_MAX) {
        pr_err("sbpipe: capacity=%u khong hop le (%u..%u)\n",
               capacity, CAPACITY_MIN, CAPACITY_MAX);
        return -EINVAL;
    }

    /* khoi tao xong trang thai moi thiet bi truoc khi cdev_add */
    for (i = 0; i < DEVICE_COUNT; i++) {
        devices[i].buf = kvmalloc(capacity, GFP_KERNEL);
        if (!devices[i].buf) {
            ret = -ENOMEM;
            goto err_buf;
        }
        mutex_init(&devices[i].lock);
        init_waitqueue_head(&devices[i].readq);
        init_waitqueue_head(&devices[i].writeq);
        devices[i].head = 0;
        devices[i].count = 0;
        devices[i].nreaders = 0;
        devices[i].nwriters = 0;
    }

    ret = alloc_chrdev_region(&base_devt, 0, DEVICE_COUNT, DEVICE_NAME);
    if (ret < 0)
        goto err_buf;

    for (i = 0; i < DEVICE_COUNT; i++) {
        devices[i].devt = MKDEV(MAJOR(base_devt), MINOR(base_devt) + i);
        cdev_init(&devices[i].cdev, &sbpipe_fops);
        devices[i].cdev.owner = THIS_MODULE;
        ret = cdev_add(&devices[i].cdev, devices[i].devt, 1);
        if (ret < 0)
            goto err_cdev;
        n_cdev++;
    }

    /* kernel >= 6.4: class_create() chi con tham so ten */
    sbclass = class_create(DEVICE_NAME);
    if (IS_ERR(sbclass)) {
        ret = PTR_ERR(sbclass);
        goto err_cdev;
    }

    for (i = 0; i < DEVICE_COUNT; i++) {
        dev = device_create(sbclass, NULL, devices[i].devt, NULL,
                            DEVICE_NAME "%d", i);
        if (IS_ERR(dev)) {
            ret = PTR_ERR(dev);
            goto err_device;
        }
        n_dev++;
    }

    pr_info("sbpipe: loaded, major=%u, %d devices, capacity=%u\n",
            MAJOR(base_devt), DEVICE_COUNT, capacity);
    return 0;

err_device:
    while (n_dev > 0)
        device_destroy(sbclass, devices[--n_dev].devt);
    class_destroy(sbclass);
err_cdev:
    while (n_cdev > 0)
        cdev_del(&devices[--n_cdev].cdev);
    unregister_chrdev_region(base_devt, DEVICE_COUNT);
err_buf:
    sbpipe_free_buffers();
    return ret;
}

static void __exit sbpipe_exit(void)
{
    int i;

    for (i = 0; i < DEVICE_COUNT; i++)
        device_destroy(sbclass, devices[i].devt);
    class_destroy(sbclass);
    for (i = 0; i < DEVICE_COUNT; i++) {
        cdev_del(&devices[i].cdev);
        mutex_destroy(&devices[i].lock);
    }
    unregister_chrdev_region(base_devt, DEVICE_COUNT);
    sbpipe_free_buffers();
    pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Hoang Nghia Tuan <23020877>");
MODULE_DESCRIPTION("sbpipe: pipe-like character device (2 devices, ring buffer, wait queues, poll)");
