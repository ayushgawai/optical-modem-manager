// SPDX-License-Identifier: MIT
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include "om_model.h"

static DEFINE_MUTEX(bank_lock);
static DECLARE_WAIT_QUEUE_HEAD(irq_wait);
static struct om_bank bank;
static bool claimed, pending;

static int sim_open(struct inode *inode, struct file *file)
{
    int rc = 0;
    mutex_lock(&bank_lock);
    if (claimed)
        rc = -EBUSY;
    else
        claimed = true;
    mutex_unlock(&bank_lock);
    return rc;
}

static int sim_release(struct inode *inode, struct file *file)
{
    mutex_lock(&bank_lock);
    claimed = false;
    mutex_unlock(&bank_lock);
    return 0;
}

static long sim_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    void __user *user = (void __user *)arg;
    struct om_config cfg;
    om_word fault, before;
    int rc = 0;

    mutex_lock(&bank_lock);
    before = bank.reg[OM_EVENTS];
    switch (cmd) {
    case OM_READ:
        rc = copy_to_user(user, &bank, sizeof(bank)) ? -EFAULT : 0;
        break;
    case OM_APPLY:
        rc = copy_from_user(&cfg, user, sizeof(cfg)) ? -EFAULT :
             om_commit(&bank, &cfg);
        break;
    case OM_INJECT:
        rc = copy_from_user(&fault, user, sizeof(fault)) ? -EFAULT :
             om_fault_set(&bank, fault);
        break;
    case OM_ACK:
        pending = false;
        break;
    default:
        rc = -ENOTTY;
    }
    if (before != bank.reg[OM_EVENTS]) {
        pending = true;
        wake_up_interruptible(&irq_wait);
    }
    mutex_unlock(&bank_lock);
    return rc;
}

static __poll_t sim_poll(struct file *file, poll_table *wait)
{
    __poll_t ready;
    poll_wait(file, &irq_wait, wait);
    mutex_lock(&bank_lock);
    ready = pending ? EPOLLIN | EPOLLRDNORM : 0;
    mutex_unlock(&bank_lock);
    return ready;
}

static const struct file_operations sim_ops = {
    .owner = THIS_MODULE, .open = sim_open, .release = sim_release,
    .unlocked_ioctl = sim_ioctl, .poll = sim_poll, /* no .llseek: no_llseek left in 6.12 */
};
static struct miscdevice device = {
    .minor = MISC_DYNAMIC_MINOR, .name = "om-sim", .fops = &sim_ops,
    .mode = 0600,
};
static int __init sim_init(void)
{
    om_reset(&bank);
    return misc_register(&device);
}
static void __exit sim_exit(void) { misc_deregister(&device); }
module_init(sim_init);
module_exit(sim_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("Coherent optical modem register simulator");
