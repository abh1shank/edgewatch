// SPDX-License-Identifier: GPL-2.0

#include <linux/atomic.h>
#include <linux/compat.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/kfifo.h>
#include <linux/kref.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "../include/edgewatch_uapi.h"

/*
 * kfifo works most efficiently with a power-of-two capacity.
 *
 * This is the number of complete edgewatch_event objects, not bytes.
 */
#define EDGEWATCH_FIFO_DEPTH 256U

/*
 * Maximum number of events copied during one read() operation.
 *
 * 32 events x 32 bytes = 1024 bytes of temporary stack storage.
 */
#define EDGEWATCH_READ_BATCH 32U

struct edgewatch_device {
    struct device *dev;

    /*
     * Physical resources obtained from Device Tree.
     */
    struct gpio_desc *event_gpio;
    struct gpio_desc *selftest_gpio;
    int irq;

    /*
     * Event FIFO.
     *
     * IRQ handler:
     *     producer
     *
     * read():
     *     consumer
     */
    DECLARE_KFIFO_PTR(event_fifo, struct edgewatch_event);

    /*
     * Protects:
     *     event_fifo
     *     fifo_high_watermark
     *     overflow_pending
     *     removed
     */
    spinlock_t fifo_lock;

    /*
     * Wakes readers sleeping because the FIFO was empty.
     */
    wait_queue_head_t read_queue;

    /*
     * Prevents two userspace readers from removing events from
     * the FIFO simultaneously.
     */
    struct mutex read_lock;

    /*
     * Creates /dev/edgewatch0.
     */
    struct miscdevice miscdev;

    /*
     * Lifetime management.
     *
     * The platform device owns one reference.
     * Every open file owns another reference.
     */
    struct kref refcount;

    /*
     * Sequence number counts all successfully read GPIO edges,
     * including events later dropped because the FIFO was full.
     */
    atomic64_t next_sequence;

    /*
     * Statistics.
     */
    atomic64_t events_queued;
    atomic64_t events_dropped;
    atomic64_t gpio_read_errors;

    /*
     * Protected by fifo_lock.
     */
    u64 fifo_high_watermark;
    bool overflow_pending;// set when an event is dropped due to FIFO full
    bool removed;//no new events should be queued after this is set
};

/*
 * Called when the platform-device reference and every open-file
 * reference have been released.
 */
static void edgewatch_device_release(struct kref *ref)
{
    struct edgewatch_device *ew =
 //container_of is a popular macro used to retrieve 
 // the starting address of a structure 
 // when you only have a pointer to one of its internal members.
       container_of(ref, struct edgewatch_device, refcount);

    kfifo_free(&ew->event_fifo);
    kfree(ew);
}

/*
 * Check whether read() should stop sleeping.
 *
 * This helper takes the same spinlock used by the producer and
 * consumer so the FIFO and removed state are inspected consistently.
 */
static bool edgewatch_read_ready(struct edgewatch_device *ew)
{
    unsigned long flags;
    bool ready;

    spin_lock_irqsave(&ew->fifo_lock, flags);

    ready = !kfifo_is_empty(&ew->event_fifo) || ew->removed;

    spin_unlock_irqrestore(&ew->fifo_lock, flags);

    return ready;
}

/*
 * GPIO interrupt handler.
 *
 * Execution context:
 *     hard IRQ context
 *
 * It must not:
 *     sleep
 *     acquire a mutex
 *     copy data to userspace
 *     perform file or network I/O
 */
static irqreturn_t edgewatch_irq_handler(int irq, void *data)
{
    struct edgewatch_device *ew = data;
    struct edgewatch_event event;
    unsigned long flags;
    unsigned int fifo_fill;
    bool queued = false;
    int value;

    /*
     * Read the logical GPIO value after the edge.
     *
     * This is safe only because probe() rejects GPIO controllers
     * whose get operation may sleep.
     */
    value = gpiod_get_value(ew->event_gpio);
    if (value < 0) {
        atomic64_inc(&ew->gpio_read_errors);

        dev_err_ratelimited(
            ew->dev,
            "failed to read event GPIO: %d\n",
            value);

        return IRQ_HANDLED;
    }

    memset(&event, 0, sizeof(event));

    event.abi_version = EDGEWATCH_ABI_VERSION;
    event.event_size = sizeof(event);

    /*
     * Sequence is assigned before checking FIFO capacity.
     *
     * Therefore, if an event is dropped, userspace later sees a
     * sequence gap and can determine that data was lost.
     */
    event.sequence = atomic64_inc_return(&ew->next_sequence);
    event.timestamp_ns = ktime_get_ns();

    event.value = value ? 1U : 0U;
    event.edge = value ?
        EDGEWATCH_EDGE_RISING :
        EDGEWATCH_EDGE_FALLING;

    spin_lock_irqsave(&ew->fifo_lock, flags);

    if (ew->removed) {
        /*
         * Device removal has started. Do not enqueue new data.
         */
        spin_unlock_irqrestore(&ew->fifo_lock, flags);
        return IRQ_HANDLED;
    }

    if (kfifo_is_full(&ew->event_fifo)) {
        /*
         * Bounded-buffer overload policy:
         *
         * Drop the newest event, preserve events already queued,
         * count the loss, and mark the next successful event.
         */
        atomic64_inc(&ew->events_dropped);
        ew->overflow_pending = true;
    } else {
        if (ew->overflow_pending) {
            event.flags |= EDGEWATCH_EVENT_FLAG_OVERFLOW;
            ew->overflow_pending = false;
        }

        /*
         * The typed kfifo stores one complete structure.
         */
        if (kfifo_in(&ew->event_fifo, &event, 1U) == 1U) {
            atomic64_inc(&ew->events_queued);
            queued = true;

            fifo_fill = kfifo_len(&ew->event_fifo);

            if (fifo_fill > ew->fifo_high_watermark)
                ew->fifo_high_watermark = fifo_fill;
        } else {
            /*
             * This should not normally happen because full was
             * checked while holding the same lock.
             */
            atomic64_inc(&ew->events_dropped);
            ew->overflow_pending = true;
        }
    }

    spin_unlock_irqrestore(&ew->fifo_lock, flags);

    /*
     * Wake readers only after the shared state has been changed.
     */
    if (queued)
        wake_up_interruptible_poll(
            &ew->read_queue,
            EPOLLIN | EPOLLRDNORM);

    return IRQ_HANDLED;
}

/*
 * Called when userspace opens /dev/edgewatch0.
 *
 * For misc devices, file->private_data initially points to the
 * struct miscdevice registered with misc_register().
 */
static int edgewatch_open(struct inode *inode, struct file *file)
{
    struct miscdevice *misc = file->private_data;
    struct edgewatch_device *ew;

    ew = container_of(
        misc,
        struct edgewatch_device,
        miscdev);

    /*
     * Acquire a reference for this open file.
     */
    if (!kref_get_unless_zero(&ew->refcount))
        return -ENODEV;

    /*
     * Removal may have started between misc-device lookup and
     * reference acquisition.
     */
    if (READ_ONCE(ew->removed)) {
        kref_put(&ew->refcount, edgewatch_device_release);
        return -ENODEV;
    }

    /*
     * Replace the miscdevice pointer with our per-device pointer.
     * Later file operations can now retrieve ew directly.
     */
    file->private_data = ew;

    return nonseekable_open(inode, file);
}

/*
 * Called when an open file descriptor is closed.
 */
static int edgewatch_release_file(
    struct inode *inode,
    struct file *file)
{
    struct edgewatch_device *ew = file->private_data;

    kref_put(&ew->refcount, edgewatch_device_release);

    return 0;
}

/*
 * Return binary edgewatch_event records to userspace.
 */
static ssize_t edgewatch_read(
    struct file *file,
    char __user *user_buffer,
    size_t count,
    loff_t *position)
{
    struct edgewatch_device *ew = file->private_data;
    struct edgewatch_event events[EDGEWATCH_READ_BATCH];
    unsigned long flags;
    unsigned int requested;
    unsigned int copied_events;
    size_t copied_bytes;
    int ret;

    /*
     * read() returns only complete event records.
     */
    if (count < sizeof(struct edgewatch_event))
        return -EINVAL;

    requested = min_t(
        unsigned int,
        count / sizeof(struct edgewatch_event),
        EDGEWATCH_READ_BATCH);

    if (mutex_lock_interruptible(&ew->read_lock))
        return -ERESTARTSYS;

    for (;;) {
        spin_lock_irqsave(&ew->fifo_lock, flags);

        if (!kfifo_is_empty(&ew->event_fifo)) {
            copied_events = kfifo_out(
                &ew->event_fifo,
                events,
                requested);

            spin_unlock_irqrestore(
                &ew->fifo_lock,
                flags);

            break;
        }

        if (ew->removed) {
            spin_unlock_irqrestore(
                &ew->fifo_lock,
                flags);

            mutex_unlock(&ew->read_lock);

            /*
             * EOF: device is gone and no buffered events remain.
             */
            return 0;
        }

        spin_unlock_irqrestore(&ew->fifo_lock, flags);

        if (file->f_flags & O_NONBLOCK) {
            mutex_unlock(&ew->read_lock);
            return -EAGAIN;
        }

        /*
         * Sleep until:
         *     the IRQ handler adds an event, or
         *     device removal begins.
         */
        ret = wait_event_interruptible(
            ew->read_queue,
            edgewatch_read_ready(ew));

        if (ret) {
            mutex_unlock(&ew->read_lock);
            return ret;
        }

        /*
         * Recheck everything in the loop after waking.
         * Wakeups do not themselves guarantee data remains present.
         */
    }

    copied_bytes =
        copied_events * sizeof(struct edgewatch_event);

    /*
     * The spinlock is deliberately not held during copy_to_user().
     * User-memory access may fault or sleep.
     */
    if (copy_to_user(
            user_buffer,
            events,
            copied_bytes)) {
        /*
         * The events have already been removed from the FIFO.
         * This initial implementation reports EFAULT; a later
         * refinement could use peek-and-commit semantics.
         */
        mutex_unlock(&ew->read_lock);
        return -EFAULT;
    }

    mutex_unlock(&ew->read_lock);

    return copied_bytes;
}

/*
 * Support poll(), select(), and epoll().
 */
static __poll_t edgewatch_poll(
    struct file *file,
    poll_table *wait)
{
    struct edgewatch_device *ew = file->private_data;
    unsigned long flags;
    __poll_t mask = 0;

    /*
     * Register this caller on the wait queue.
     *
     * poll_wait() does not itself sleep; it tells the VFS which
     * wait queue should wake this polling operation.
     */
    poll_wait(file, &ew->read_queue, wait);

    spin_lock_irqsave(&ew->fifo_lock, flags);

    if (!kfifo_is_empty(&ew->event_fifo))
        mask |= EPOLLIN | EPOLLRDNORM;

    if (ew->removed)
        mask |= EPOLLHUP;

    spin_unlock_irqrestore(&ew->fifo_lock, flags);

    return mask;
}

/*
 * Copy a consistent statistics snapshot to userspace.
 */
static long edgewatch_get_stats(
    struct edgewatch_device *ew,
    unsigned long arg)
{
    struct edgewatch_ioc_stats stats;
    unsigned long flags;

    memset(&stats, 0, sizeof(stats));

    stats.abi_version = EDGEWATCH_ABI_VERSION;
    stats.struct_size = sizeof(stats);
    stats.fifo_depth = EDGEWATCH_FIFO_DEPTH;

    stats.events_queued =
        atomic64_read(&ew->events_queued);

    stats.events_dropped =
        atomic64_read(&ew->events_dropped);

    stats.gpio_read_errors =
        atomic64_read(&ew->gpio_read_errors);

    stats.last_sequence =
        atomic64_read(&ew->next_sequence);

    spin_lock_irqsave(&ew->fifo_lock, flags);

    stats.fifo_fill = kfifo_len(&ew->event_fifo);
    stats.fifo_high_watermark =
        ew->fifo_high_watermark;

    spin_unlock_irqrestore(&ew->fifo_lock, flags);

    if (copy_to_user(
            (void __user *)arg,
            &stats,
            sizeof(stats)))
        return -EFAULT;

    return 0;
}

/*
 * Clear diagnostic counters.
 *
 * Sequence is deliberately not reset because sequence numbers
 * should remain monotonic throughout one driver lifetime.
 */
static void edgewatch_clear_stats(struct edgewatch_device *ew)
{
    unsigned long flags;

    atomic64_set(&ew->events_queued, 0);
    atomic64_set(&ew->events_dropped, 0);
    atomic64_set(&ew->gpio_read_errors, 0);

    spin_lock_irqsave(&ew->fifo_lock, flags);

    ew->fifo_high_watermark =
        kfifo_len(&ew->event_fifo);

    ew->overflow_pending = false;

    spin_unlock_irqrestore(&ew->fifo_lock, flags);
}

/*
 * Handle control operations that are not naturally represented
 * by read() or poll().
 */
static long edgewatch_ioctl(
    struct file *file,
    unsigned int command,
    unsigned long arg)
{
    struct edgewatch_device *ew = file->private_data;
    __u32 value;

    if (READ_ONCE(ew->removed))
        return -ENODEV;

    switch (command) {
    case EDGEWATCH_IOC_GET_STATS:
        return edgewatch_get_stats(ew, arg);

    case EDGEWATCH_IOC_CLEAR_STATS:
        edgewatch_clear_stats(ew);
        return 0;

    case EDGEWATCH_IOC_SET_SELFTEST:
        if (copy_from_user(
                &value,
                (void __user *)arg,
                sizeof(value)))
            return -EFAULT;

        if (value > 1U)
            return -EINVAL;

        /*
         * ioctl runs in process context, so the cansleep form is
         * safe even if the output GPIO controller can sleep.
         */
        gpiod_set_value_cansleep(
            ew->selftest_gpio,
            value);

        return 0;

    default:
        return -ENOTTY;
    }
}

static const struct file_operations edgewatch_fops = {
    .owner = THIS_MODULE,
    .open = edgewatch_open,
    .release = edgewatch_release_file,
    .read = edgewatch_read,
    .poll = edgewatch_poll,
    .unlocked_ioctl = edgewatch_ioctl,

#ifdef CONFIG_COMPAT
    .compat_ioctl = compat_ptr_ioctl,
#endif

    .llseek = no_llseek,
};

/*
 * Initialize one Device Tree-described EdgeWatch device.
 */
static int edgewatch_probe(struct platform_device *pdev)
{
    struct device *dev = &pdev->dev;
    struct edgewatch_device *ew;
    int initial_value;
    int ret;

    dev_info(dev, "probe started\n");

    /*
     * kzalloc rather than devm_kzalloc:
     *
     * Open file descriptors may outlive device unbinding, so the
     * private structure is released through kref instead.
     */
    ew = kzalloc(sizeof(*ew), GFP_KERNEL);
    if (!ew)
        return -ENOMEM;

    ew->dev = dev;

    spin_lock_init(&ew->fifo_lock);
    init_waitqueue_head(&ew->read_queue);
    mutex_init(&ew->read_lock);
    kref_init(&ew->refcount);

    atomic64_set(&ew->next_sequence, 0);
    atomic64_set(&ew->events_queued, 0);
    atomic64_set(&ew->events_dropped, 0);
    atomic64_set(&ew->gpio_read_errors, 0);

    /*
     * Allocate storage for 256 complete event structures.
     */
    ret = kfifo_alloc(
        &ew->event_fifo,
        EDGEWATCH_FIFO_DEPTH,
        GFP_KERNEL);
    if (ret) {
        dev_err(dev, "failed to allocate event FIFO: %d\n", ret);
        goto error_free_device;
    }

    ew->event_gpio = devm_gpiod_get(
        dev,
        "event",
        GPIOD_IN);
    if (IS_ERR(ew->event_gpio)) {
        ret = dev_err_probe(
            dev,
            PTR_ERR(ew->event_gpio),
            "failed to acquire event GPIO\n");

        goto error_free_fifo;
    }

    /*
     * A GPIO accessed from a hard IRQ handler must not require
     * sleeping operations.
     */
    if (gpiod_cansleep(ew->event_gpio)) {
        dev_err(
            dev,
            "event GPIO cannot be read safely in hard IRQ context\n");

        ret = -EINVAL;
        goto error_free_fifo;
    }

    ew->selftest_gpio = devm_gpiod_get(
        dev,
        "selftest",
        GPIOD_OUT_LOW);
    if (IS_ERR(ew->selftest_gpio)) {
        ret = dev_err_probe(
            dev,
            PTR_ERR(ew->selftest_gpio),
            "failed to acquire self-test GPIO\n");

        goto error_free_fifo;
    }

    ew->irq = gpiod_to_irq(ew->event_gpio);
    if (ew->irq < 0) {
        ret = dev_err_probe(
            dev,
            ew->irq,
            "failed to map event GPIO to IRQ\n");

        goto error_free_fifo;
    }

    ret = devm_request_irq(
        dev,
        ew->irq,
        edgewatch_irq_handler,
        IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
        dev_name(dev),
        ew);
    if (ret) {
        ret = dev_err_probe(
            dev,
            ret,
            "failed to request IRQ %d\n",
            ew->irq);

        goto error_free_fifo;
    }

    ew->miscdev.minor = MISC_DYNAMIC_MINOR;
    ew->miscdev.name = "edgewatch0";
    ew->miscdev.fops = &edgewatch_fops;
    ew->miscdev.parent = dev;
    ew->miscdev.mode = 0600;

    ret = misc_register(&ew->miscdev);
    if (ret) {
        dev_err(
            dev,
            "failed to register misc device: %d\n",
            ret);

        goto error_free_fifo;
    }

    platform_set_drvdata(pdev, ew);

    initial_value = gpiod_get_value(ew->event_gpio);

    dev_info(
        dev,
        "ready: irq=%d input=%d fifo_depth=%u device=/dev/%s\n",
        ew->irq,
        initial_value,
        EDGEWATCH_FIFO_DEPTH,
        ew->miscdev.name);

    return 0;

error_free_fifo:
    kfifo_free(&ew->event_fifo);

error_free_device:
    kfree(ew);

    return ret;
}

/*
 * Detach the driver from one platform device.
 */
static void edgewatch_remove(struct platform_device *pdev)
{
    struct edgewatch_device *ew =
        platform_get_drvdata(pdev);

    /*
     * Prevent new userspace opens.
     */
    misc_deregister(&ew->miscdev);

    /*
     * Stop and synchronize the producer before private state may
     * be released.
     */
    disable_irq(ew->irq);
    synchronize_irq(ew->irq);

    gpiod_set_value_cansleep(ew->selftest_gpio, 0);

    spin_lock_irq(&ew->fifo_lock);
    ew->removed = true;
    spin_unlock_irq(&ew->fifo_lock);

    /*
     * Wake blocked readers. They will drain remaining events and
     * then receive EOF.
     */
    wake_up_interruptible_poll(
        &ew->read_queue,
        EPOLLIN | EPOLLRDNORM | EPOLLHUP);

    platform_set_drvdata(pdev, NULL);

    dev_info(&pdev->dev, "removed\n");

    /*
     * Drop the platform device's reference.
     *
     * Memory remains valid while any userspace file remains open.
     */
    kref_put(&ew->refcount, edgewatch_device_release);
}

static const struct of_device_id edgewatch_of_match[] = {
    {
        .compatible = "abhishank,edgewatch-v1",
    },
    { }
};
MODULE_DEVICE_TABLE(of, edgewatch_of_match);

static struct platform_driver edgewatch_driver = {
    .probe = edgewatch_probe,
    .remove = edgewatch_remove,
    .driver = {
        .name = "edgewatch",
        .of_match_table = edgewatch_of_match,
    },
};

module_platform_driver(edgewatch_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Abhishank Saran");
MODULE_DESCRIPTION(
    "Timestamped GPIO edge acquisition driver");
MODULE_VERSION("0.2");
