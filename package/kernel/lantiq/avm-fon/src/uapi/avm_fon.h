/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * avm_fon.h - userspace interface of the avm_fon kernel driver
 *
 * The driver exposes one analog FXS port (telephone line) as two misc
 * character devices:
 *
 *   /dev/avm_fon     voice samples (G.711 A-law) and control ioctls
 *   /dev/avm_fon_ev  hook switch events
 *
 * Both nodes are root-only (mode 0600) and can be opened by one process at
 * a time (a second open() fails with EBUSY).  open() fails with ENODEV as
 * long as the line hardware is not up; callers are expected to retry.
 * Once the hardware has been released again (driver unbind), read(), write()
 * and ioctl() fail with EIO and poll() reports POLLERR.
 *
 * Voice stream (/dev/avm_fon)
 * ---------------------------
 * The stream is 8000 samples per second, 8 bit A-law, mono: one byte per
 * 125 us frame, received (microphone of the telephone) and transmitted
 * (earpiece) in lock step.
 *
 *   read()   blocks until at least min(count, 160) bytes (20 ms) are
 *            available and then returns everything available up to count.
 *            With O_NONBLOCK it returns what is there or EAGAIN.  The
 *            receive ring holds 8192 bytes; on overflow the oldest bytes are
 *            dropped and counted in avm_fon_status.rx_overruns.
 *   write()  queues bytes for the earpiece into a ring of 8192 bytes.  It
 *            blocks until everything is queued (O_NONBLOCK: queues what
 *            fits).  While the ring is empty the line is fed with A-law
 *            silence (0xd5).  Underruns after the first write() are counted
 *            in avm_fon_status.tx_underruns.
 *   poll()   POLLIN from 160 received bytes, POLLOUT from 160 free bytes.
 *
 * Ring and counters are reset by open().  Both directions only run while
 * the node is open; otherwise silence is transmitted.
 *
 * Hook events (/dev/avm_fon_ev)
 * -----------------------------
 * read() returns whole struct avm_fon_event records (count must be at least
 * sizeof(struct avm_fon_event), else EINVAL), blocking or poll()-able, from
 * a ring of at least 64 records (oldest dropped on overflow).  Events are
 * raw, undebounced edges of the loop-current detector.  t_ns is
 * CLOCK_MONOTONIC (ktime_get_ns()) taken in the interrupt that observed the
 * edge, so pulse and flash durations are accurate to about 1 ms even though
 * the wakeup is up to 20 ms late.  There is no initial event; query the
 * initial state with AVM_FON_GET_STATUS.
 *
 * ioctls
 * ------
 * All ioctls are accepted on both nodes.  Structures are laid out without
 * implicit padding (all members naturally aligned, sizes are multiples of
 * 8) so that 32 bit and 64 bit userspace see the same layout and no compat
 * translation is needed.  Reserved members must be written as zero by
 * userspace and are zero when returned by the kernel.
 */
#ifndef _UAPI_LINUX_AVM_FON_H
#define _UAPI_LINUX_AVM_FON_H

#include <linux/ioctl.h>
#include <linux/types.h>

/*
 * Interface version, returned by AVM_FON_GET_VERSION.  The major number
 * changes on incompatible changes, the minor number on compatible
 * extensions (for example use of a reserved member).
 */
#define AVM_FON_VERSION_MAJOR	1
#define AVM_FON_VERSION_MINOR	0
#define AVM_FON_VERSION		((AVM_FON_VERSION_MAJOR << 16) | AVM_FON_VERSION_MINOR)

/* Event types of struct avm_fon_event.type */
#define AVM_FON_EV_HOOK		1	/* val: 1 = off-hook (loop closed), 0 = on-hook */

/**
 * struct avm_fon_event - record read from /dev/avm_fon_ev
 * @t_ns:     CLOCK_MONOTONIC time of the edge in nanoseconds
 * @type:     AVM_FON_EV_*
 * @val:      event value, see the event type
 * @reserved: must be zero
 */
struct avm_fon_event {
	__u64 t_ns;
	__u32 type;
	__u32 val;
	__u32 reserved[2];
};

/**
 * struct avm_fon_status - snapshot returned by AVM_FON_GET_STATUS
 * @frames:       number of 125 us frames processed since open()
 * @hook:         raw hook state, 1 = off-hook
 * @ring:         1 while the ringing signal is being generated
 * @ctrl_tx:      control word currently sent to the line interface
 * @status_rx:    last status word received from the line interface
 * @rx_overruns:  received bytes dropped since open()
 * @tx_underruns: transmitted bytes replaced by silence since open()
 * @reserved:     zero
 */
struct avm_fon_status {
	__u64 frames;
	__u32 hook;
	__u32 ring;
	__u32 ctrl_tx;
	__u32 status_rx;
	__u32 rx_overruns;
	__u32 tx_underruns;
	__u32 reserved[2];
};

/*
 * ioctl magic.  'Y' is not used by any entry of
 * Documentation/userspace-api/ioctl/ioctl-number.rst; the range 0x00-0x0f
 * is reserved for this driver.
 */
#define AVM_FON_IOC_MAGIC	'Y'

/* Get the interface version (AVM_FON_VERSION) the driver implements. */
#define AVM_FON_GET_VERSION	_IOR(AVM_FON_IOC_MAGIC, 0x00, __u32)

/* Get a status snapshot. */
#define AVM_FON_GET_STATUS	_IOR(AVM_FON_IOC_MAGIC, 0x01, struct avm_fon_status)

/*
 * Start or stop ringing.  The argument is a POINTER to a __u32 holding 1
 * (start) or 0 (stop); the value is never passed directly.  The kernel
 * generates the 25 Hz ringing signal itself and enforces the safe limits
 * independently of userspace: at most 1500 ms per start (afterwards it
 * stops by itself) and at least 3500 ms between the end of one burst and the
 * next start.  Errors:
 *   EBUSY  ringing is already active, the minimum pause has not elapsed
 *          or the telephone is off-hook
 *   EIO    the hardware is not up
 *   EINVAL the value is neither 0 nor 1
 * Stopping always succeeds, also if nothing is ringing.  Ringing stops when
 * the telephone goes off-hook and when the device is closed.  Cadence
 * (for example 1 s on, 4 s off) is the business of userspace.
 */
#define AVM_FON_RING		_IOW(AVM_FON_IOC_MAGIC, 0x02, __u32)

#endif /* _UAPI_LINUX_AVM_FON_H */
