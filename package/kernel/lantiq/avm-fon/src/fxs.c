// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * avm_fon - FXS layer: control word, hook events, ring generation with a
 * kernel side guard, and the two character devices /dev/avm_fon (A-law
 * voice) and /dev/avm_fon_ev (hook events).  See uapi/avm_fon.h.
 *
 * Line interface behaviour determined by analysing the vendor firmware for
 * interoperability and by measurements; no vendor code.
 */
#include <linux/compat.h>
#include <linux/fs.h>
#include <linux/ktime.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "avm_fon.h"

#define FXS_EV_CHUNK	8	/* events copied per read() round */

static void avm_fon_release_ref(struct kref *ref)
{
	struct avm_fon_dev *fd = container_of(ref, struct avm_fon_dev, ref);

	mutex_destroy(&fd->mtx);
	mutex_destroy(&fd->rd_mtx);
	mutex_destroy(&fd->wr_mtx);
	mutex_destroy(&fd->ev_mtx);
	kvfree(fd);
}

void avm_fon_put(struct avm_fon_dev *fd)
{
	kref_put(&fd->ref, avm_fon_release_ref);
}

/* hard IRQ context */
static enum hrtimer_restart avm_fon_ring_timer(struct hrtimer *t)
{
	struct avm_fon_dev *fd = container_of(t, struct avm_fon_dev, ring_timer);
	bool again;

	spin_lock(&fd->lock);
	again = fxs_ring_tick(&fd->ring, ktime_get_ns(), fxs_hook_offhook(&fd->hook));
	spin_unlock(&fd->lock);
	if (!again)
		return HRTIMER_NORESTART;
	hrtimer_forward_now(t, ns_to_ktime(FXS_RING_PERIOD_NS));
	return HRTIMER_RESTART;
}

struct avm_fon_dev *avm_fon_alloc(struct device *dev)
{
	struct avm_fon_dev *fd;

	fd = kvzalloc(sizeof(*fd), GFP_KERNEL);
	if (!fd)
		return NULL;
	kref_init(&fd->ref);
	fd->dev = dev;
	spin_lock_init(&fd->lock);
	mutex_init(&fd->mtx);
	mutex_init(&fd->rd_mtx);
	mutex_init(&fd->wr_mtx);
	mutex_init(&fd->ev_mtx);
	init_waitqueue_head(&fd->wq);
	init_waitqueue_head(&fd->ev_wq);
	hrtimer_setup(&fd->ring_timer, avm_fon_ring_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	fd->rx.buf = fd->rx_buf;
	fd->tx_ring.buf = fd->tx_buf;
	fxs_ring_reset(&fd->ring, FXS_CTRL_IDLE);
	return fd;
}

/* Prepare for a link start (IRQ off); fills @tx with the first frame. */
void avm_fon_fxs_reset(struct avm_fon_dev *fd, u16 ctrl, u16 *tx)
{
	unsigned int i;

	spin_lock_irq(&fd->lock);
	fd->frames = 0;
	fd->wake_cnt = 0;
	fd->status_rx = 0;
	fxs_hook_reset(&fd->hook);
	fxs_ring_reset(&fd->ring, ctrl);
	spin_unlock_irq(&fd->lock);

	tx[AVM_FON_SLOT_MAIL] = 0xffff;		/* mailbox idle */
	for (i = 1; i < AVM_FON_SLOT_VOICE; i++)
		tx[i] = 0xfefe;			/* unused voice slots */
	tx[AVM_FON_SLOT_VOICE] = 0x5500 | FXS_SILENCE;
	tx[AVM_FON_SLOT_CTRL] = ctrl;
}

/* Set the control word while no burst is running (link start only). */
void avm_fon_fxs_set_ctrl(struct avm_fon_dev *fd, u16 ctrl)
{
	spin_lock_irq(&fd->lock);
	if (!fd->ring.on)
		fd->ring.ctrl = ctrl;
	spin_unlock_irq(&fd->lock);
}

void avm_fon_fxs_snapshot(struct avm_fon_dev *fd, u64 *frames, u16 *status)
{
	spin_lock_irq(&fd->lock);
	*frames = fd->frames;
	*status = fd->status_rx;
	spin_unlock_irq(&fd->lock);
}

/*
 * Frame interrupt: @rx holds the words of the frame that just ended, @tx
 * receives the words for the next one.  One voice byte per direction, so
 * the earpiece path has one frame (125 us) of extra latency.
 */
void avm_fon_fxs_frame(struct avm_fon_dev *fd, const u16 *rx, u16 *tx)
{
	u16 st = rx[AVM_FON_SLOT_CTRL];
	bool wake = false, ev_wake = false;
	u8 voice = FXS_SILENCE;

	spin_lock(&fd->lock);
	fd->frames++;
	if (!fxs_status_is_reply(st)) {
		fd->status_rx = st;
		if (fxs_hook_update(&fd->hook, st) && fd->ev_open)
			fxs_evring_put(&fd->ev, ktime_get_ns(), fd->hook.raw);
	}
	if (fd->open) {
		fd->rx_overruns += fxs_bring_put_drop(&fd->rx, rx[AVM_FON_SLOT_VOICE] & 0xff);
		if (!fxs_bring_get(&fd->tx_ring, &voice) && fd->tx_primed)
			fd->tx_underruns++;
	}
	tx[AVM_FON_SLOT_VOICE] = 0x5500 | voice;
	tx[AVM_FON_SLOT_CTRL] = fd->ring.ctrl;
	if (++fd->wake_cnt >= FXS_BLOCK) {
		fd->wake_cnt = 0;
		wake = fd->open;
		if (fd->ev_open && fd->ev.w != fd->ev_wake_w) {
			fd->ev_wake_w = fd->ev.w;
			ev_wake = true;
		}
	}
	spin_unlock(&fd->lock);

	if (wake)
		wake_up_interruptible(&fd->wq);
	if (ev_wake)
		wake_up_interruptible(&fd->ev_wq);
}

/* ---- helpers for the file operations (process context) ---- */

static bool fxs_gone(struct avm_fon_dev *fd)
{
	return READ_ONCE(fd->gone);
}

static u32 fxs_rx_used(struct avm_fon_dev *fd)
{
	u32 n;

	spin_lock_irq(&fd->lock);
	n = fxs_bring_used(&fd->rx);
	spin_unlock_irq(&fd->lock);
	return n;
}

static u32 fxs_tx_space(struct avm_fon_dev *fd)
{
	u32 n;

	spin_lock_irq(&fd->lock);
	n = fxs_bring_space(&fd->tx_ring);
	spin_unlock_irq(&fd->lock);
	return n;
}

static u32 fxs_ev_used(struct avm_fon_dev *fd)
{
	u32 n;

	spin_lock_irq(&fd->lock);
	n = fxs_evring_used(&fd->ev);
	spin_unlock_irq(&fd->lock);
	return n;
}

/* Stop ringing; caller holds fd->mtx, must not hold fd->lock. */
static void fxs_ring_off(struct avm_fon_dev *fd)
{
	spin_lock_irq(&fd->lock);
	fxs_ring_stop(&fd->ring, ktime_get_ns());
	spin_unlock_irq(&fd->lock);
	hrtimer_cancel(&fd->ring_timer);
}

static long fxs_ring_ioctl(struct avm_fon_dev *fd, u32 on)
{
	long ret = 0;

	if (on > 1)
		return -EINVAL;
	mutex_lock(&fd->mtx);
	if (fxs_gone(fd)) {
		ret = -EIO;
	} else if (!on) {
		fxs_ring_off(fd);
	} else {
		spin_lock_irq(&fd->lock);
		ret = fxs_ring_start(&fd->ring, ktime_get_ns(), fxs_hook_offhook(&fd->hook));
		spin_unlock_irq(&fd->lock);
		/*
		 * The timer is idle here: every stop either came from the
		 * timer itself (no restart) or was followed by hrtimer_cancel()
		 * under fd->mtx.
		 */
		if (!ret)
			hrtimer_start(&fd->ring_timer, ns_to_ktime(FXS_RING_PERIOD_NS),
				      HRTIMER_MODE_REL);
	}
	mutex_unlock(&fd->mtx);
	return ret;
}

static void fxs_get_status(struct avm_fon_dev *fd, struct avm_fon_status *st)
{
	memset(st, 0, sizeof(*st));
	spin_lock_irq(&fd->lock);
	st->frames = fd->frames - fd->frames_base;
	st->hook = fd->hook.valid ? fd->hook.raw : 0;
	st->ring = fd->ring.on;
	st->ctrl_tx = fd->ring.ctrl;
	st->status_rx = fd->status_rx;
	st->rx_overruns = fd->rx_overruns;
	st->tx_underruns = fd->tx_underruns;
	spin_unlock_irq(&fd->lock);
}

static long fxs_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct avm_fon_dev *fd = f->private_data;
	void __user *p = (void __user *)arg;
	struct avm_fon_status st;
	u32 v;

	if (fxs_gone(fd))
		return -EIO;
	switch (cmd) {
	case AVM_FON_GET_VERSION:
		return put_user((u32)AVM_FON_VERSION, (u32 __user *)p);
	case AVM_FON_GET_STATUS:
		fxs_get_status(fd, &st);
		return copy_to_user(p, &st, sizeof(st)) ? -EFAULT : 0;
	case AVM_FON_RING:
		if (get_user(v, (u32 __user *)p))
			return -EFAULT;
		return fxs_ring_ioctl(fd, v);
	default:
		return -ENOTTY;
	}
}

/* Common part of both release paths; ringing never outlives a close. */
static void fxs_release_common(struct avm_fon_dev *fd)
{
	fxs_ring_off(fd);
	mutex_unlock(&fd->mtx);
	avm_fon_put(fd);
}

/* ---- /dev/avm_fon ---- */

static int fxs_open(struct inode *inode, struct file *f)
{
	/* called under the misc device lock: fd cannot go away meanwhile */
	struct avm_fon_dev *fd = container_of(f->private_data, struct avm_fon_dev, misc);
	int ret = 0;

	mutex_lock(&fd->mtx);
	if (fd->gone) {
		ret = -ENODEV;
	} else if (fd->open) {
		ret = -EBUSY;
	} else {
		spin_lock_irq(&fd->lock);
		fd->rx.r = 0;
		fd->rx.w = 0;
		fd->tx_ring.r = 0;
		fd->tx_ring.w = 0;
		fd->rx_overruns = 0;
		fd->tx_underruns = 0;
		fd->tx_primed = false;
		fd->frames_base = fd->frames;
		fd->open = true;
		spin_unlock_irq(&fd->lock);
		kref_get(&fd->ref);
		f->private_data = fd;
	}
	mutex_unlock(&fd->mtx);
	if (ret)
		return ret;
	return stream_open(inode, f);
}

static int fxs_release(struct inode *inode, struct file *f)
{
	struct avm_fon_dev *fd = f->private_data;

	mutex_lock(&fd->mtx);
	spin_lock_irq(&fd->lock);
	fd->open = false;
	spin_unlock_irq(&fd->lock);
	fxs_release_common(fd);
	return 0;
}

static ssize_t fxs_read(struct file *f, char __user *buf, size_t count, loff_t *ppos)
{
	struct avm_fon_dev *fd = f->private_data;
	size_t want = min_t(size_t, count, FXS_BLOCK);
	size_t done = 0;
	ssize_t ret = 0;
	u32 k;

	if (!count)
		return 0;
	if (mutex_lock_interruptible(&fd->rd_mtx))
		return -ERESTARTSYS;
	while (!fxs_gone(fd) && fxs_rx_used(fd) < want) {
		if (f->f_flags & O_NONBLOCK) {
			if (fxs_rx_used(fd))
				break;
			ret = -EAGAIN;
			goto out;
		}
		if (wait_event_interruptible(fd->wq, fxs_gone(fd) || fxs_rx_used(fd) >= want)) {
			ret = -ERESTARTSYS;
			goto out;
		}
	}
	if (fxs_gone(fd)) {
		ret = -EIO;
		goto out;
	}
	while (done < count) {
		spin_lock_irq(&fd->lock);
		k = fxs_bring_read(&fd->rx, fd->rx_bounce,
				   min_t(size_t, count - done, AVM_FON_BOUNCE));
		spin_unlock_irq(&fd->lock);
		if (!k)
			break;
		if (copy_to_user(buf + done, fd->rx_bounce, k)) {
			ret = -EFAULT;
			break;
		}
		done += k;
	}
out:
	mutex_unlock(&fd->rd_mtx);
	return done ? done : ret;
}

static ssize_t fxs_write(struct file *f, const char __user *buf, size_t count, loff_t *ppos)
{
	struct avm_fon_dev *fd = f->private_data;
	size_t done = 0;
	ssize_t ret = 0;

	if (!count)
		return 0;
	if (mutex_lock_interruptible(&fd->wr_mtx))
		return -ERESTARTSYS;
	while (done < count && !ret) {
		u32 chunk = min_t(size_t, count - done, AVM_FON_BOUNCE);
		u32 pos = 0, k;

		if (copy_from_user(fd->tx_bounce, buf + done, chunk)) {
			ret = -EFAULT;
			break;
		}
		while (pos < chunk) {
			u32 need;

			if (fxs_gone(fd)) {
				ret = -EIO;
				break;
			}
			spin_lock_irq(&fd->lock);
			k = fxs_bring_write(&fd->tx_ring, fd->tx_bounce + pos, chunk - pos);
			if (k)
				fd->tx_primed = true;
			spin_unlock_irq(&fd->lock);
			pos += k;
			if (pos == chunk)
				break;
			if (f->f_flags & O_NONBLOCK) {
				ret = -EAGAIN;
				break;
			}
			need = min_t(u32, chunk - pos, FXS_BLOCK);
			if (wait_event_interruptible(fd->wq,
						     fxs_gone(fd) || fxs_tx_space(fd) >= need)) {
				ret = -ERESTARTSYS;
				break;
			}
		}
		done += pos;
	}
	mutex_unlock(&fd->wr_mtx);
	return done ? done : ret;
}

static __poll_t fxs_poll(struct file *f, poll_table *wait)
{
	struct avm_fon_dev *fd = f->private_data;
	__poll_t mask = 0;

	poll_wait(f, &fd->wq, wait);
	if (fxs_gone(fd))
		return EPOLLERR;
	if (fxs_rx_used(fd) >= FXS_BLOCK)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (fxs_tx_space(fd) >= FXS_BLOCK)
		mask |= EPOLLOUT | EPOLLWRNORM;
	return mask;
}

/* ---- /dev/avm_fon_ev ---- */

static int fxs_ev_open(struct inode *inode, struct file *f)
{
	struct avm_fon_dev *fd = container_of(f->private_data, struct avm_fon_dev, ev_misc);
	int ret = 0;

	mutex_lock(&fd->mtx);
	if (fd->gone) {
		ret = -ENODEV;
	} else if (fd->ev_open) {
		ret = -EBUSY;
	} else {
		spin_lock_irq(&fd->lock);
		fd->ev.r = 0;
		fd->ev.w = 0;
		fd->ev_wake_w = 0;
		fd->ev_open = true;
		spin_unlock_irq(&fd->lock);
		kref_get(&fd->ref);
		f->private_data = fd;
	}
	mutex_unlock(&fd->mtx);
	if (ret)
		return ret;
	return stream_open(inode, f);
}

static int fxs_ev_release(struct inode *inode, struct file *f)
{
	struct avm_fon_dev *fd = f->private_data;

	mutex_lock(&fd->mtx);
	spin_lock_irq(&fd->lock);
	fd->ev_open = false;
	spin_unlock_irq(&fd->lock);
	fxs_release_common(fd);
	return 0;
}

static ssize_t fxs_ev_read(struct file *f, char __user *buf, size_t count, loff_t *ppos)
{
	struct avm_fon_dev *fd = f->private_data;
	struct avm_fon_event ev[FXS_EV_CHUNK];
	size_t n = count / sizeof(ev[0]);
	size_t done = 0;
	ssize_t ret = 0;
	u32 k;

	if (!n)
		return -EINVAL;
	if (mutex_lock_interruptible(&fd->ev_mtx))
		return -ERESTARTSYS;
	while (!fxs_gone(fd) && !fxs_ev_used(fd)) {
		if (f->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out;
		}
		if (wait_event_interruptible(fd->ev_wq, fxs_gone(fd) || fxs_ev_used(fd))) {
			ret = -ERESTARTSYS;
			goto out;
		}
	}
	if (fxs_gone(fd)) {
		ret = -EIO;
		goto out;
	}
	while (done < n) {
		spin_lock_irq(&fd->lock);
		k = fxs_evring_read(&fd->ev, ev, min_t(size_t, n - done, FXS_EV_CHUNK));
		spin_unlock_irq(&fd->lock);
		if (!k)
			break;
		if (copy_to_user(buf + done * sizeof(ev[0]), ev, k * sizeof(ev[0]))) {
			ret = -EFAULT;
			break;
		}
		done += k;
	}
out:
	mutex_unlock(&fd->ev_mtx);
	return done ? done * sizeof(ev[0]) : ret;
}

static __poll_t fxs_ev_poll(struct file *f, poll_table *wait)
{
	struct avm_fon_dev *fd = f->private_data;

	poll_wait(f, &fd->ev_wq, wait);
	if (fxs_gone(fd))
		return EPOLLERR;
	return fxs_ev_used(fd) ? EPOLLIN | EPOLLRDNORM : 0;
}

static const struct file_operations fxs_fops = {
	.owner		= THIS_MODULE,
	.open		= fxs_open,
	.release	= fxs_release,
	.read		= fxs_read,
	.write		= fxs_write,
	.poll		= fxs_poll,
	.unlocked_ioctl	= fxs_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static const struct file_operations fxs_ev_fops = {
	.owner		= THIS_MODULE,
	.open		= fxs_ev_open,
	.release	= fxs_ev_release,
	.read		= fxs_ev_read,
	.poll		= fxs_ev_poll,
	.unlocked_ioctl	= fxs_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

/* Mark the port gone: open files see EIO/POLLERR, ringing stops. */
static void fxs_shutdown(struct avm_fon_dev *fd)
{
	mutex_lock(&fd->mtx);
	spin_lock_irq(&fd->lock);
	WRITE_ONCE(fd->gone, true);
	spin_unlock_irq(&fd->lock);
	fxs_ring_off(fd);
	mutex_unlock(&fd->mtx);
	wake_up_interruptible_all(&fd->wq);
	wake_up_interruptible_all(&fd->ev_wq);
}

/* Called once the link runs. */
int avm_fon_fxs_register(struct avm_fon_dev *fd)
{
	int ret;

	fd->misc.minor = MISC_DYNAMIC_MINOR;
	fd->misc.name = "avm_fon";
	fd->misc.fops = &fxs_fops;
	fd->misc.mode = 0600;
	fd->misc.parent = fd->dev;
	fd->ev_misc.minor = MISC_DYNAMIC_MINOR;
	fd->ev_misc.name = "avm_fon_ev";
	fd->ev_misc.fops = &fxs_ev_fops;
	fd->ev_misc.mode = 0600;
	fd->ev_misc.parent = fd->dev;

	ret = misc_register(&fd->misc);
	if (ret)
		return ret;
	ret = misc_register(&fd->ev_misc);
	if (ret) {
		/* /dev/avm_fon was visible and may already be open */
		misc_deregister(&fd->misc);
		fxs_shutdown(fd);
		return ret;
	}
	fd->registered = true;
	return 0;
}

/*
 * Teardown before the link stops: no new opens, files still open see EIO
 * (POLLERR), ringing is stopped and the control word is back at rest.
 */
void avm_fon_fxs_unregister(struct avm_fon_dev *fd)
{
	if (fd->registered) {
		/* takes the misc lock, which open() runs under: not under fd->mtx */
		misc_deregister(&fd->ev_misc);
		misc_deregister(&fd->misc);
		fd->registered = false;
	}
	fxs_shutdown(fd);
}
