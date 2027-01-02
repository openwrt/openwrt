/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * avm_fon - internal definitions shared by the SC14441 loader (sc14441_boot.c),
 * the PCM/TDM block driver (xrx200_pcm.c) and the FXS layer (fxs.c).
 */
#ifndef AVM_FON_H
#define AVM_FON_H

#include <linux/platform_device.h>
#include <linux/of.h>

extern struct platform_driver avm_sc14441_driver;	/* sc14441_boot.c */
extern struct platform_driver avm_fon_pcm_driver;	/* xrx200_pcm.c */

/*
 * State of the DECT/analog chip as seen by the PCM driver.
 * avm_sc14441_state() looks up the loader bound to the node @np (the
 * "avm,sc14441" phandle of the pcm node) and returns:
 *   0            firmware loaded, chip running, TDM clocks should be present
 *   -EPROBE_DEFER loader not probed yet or upload still in progress
 *   -ENOENT      firmware missing (install avm-fon-fw-installer): stay idle
 *   -ENODATA     chip running without valid calibration: no hook detection,
 *                stay idle
 *   -EIO         upload failed
 * Reentrant, no sleeping.
 */
int avm_sc14441_state(struct device_node *np);

/* ---- PCM driver <-> FXS layer (xrx200_pcm.c, fxs.c) ---- */

#include <linux/hrtimer.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "fxs_logic.h"

/* TDM frame: six 16 bit slots */
#define AVM_FON_NSLOTS		6
#define AVM_FON_SLOT_MAIL	0	/* chip mailbox, kept idle */
#define AVM_FON_SLOT_VOICE	4	/* low byte: A-law of the FXS port */
#define AVM_FON_SLOT_CTRL	5	/* control word out, status word in */

#define AVM_FON_BOUNCE		1024	/* copy chunk between ring and user */

/**
 * struct avm_fon_dev - one FXS port
 *
 * Allocated by the PCM driver, reference counted because open files may
 * outlive the platform device.  @lock is taken by the frame interrupt and
 * the ring timer and protects everything marked [L]; @mtx serialises
 * open/release, ringing control and teardown.
 */
struct avm_fon_dev {
	struct kref ref;
	struct device *dev;

	/* PCM block, owned by xrx200_pcm.c */
	void __iomem *regs;
	int irq;
	struct device_node *chip_np;
	struct delayed_work start_work;
	unsigned int start_polls;
	bool link_up;
	u16 tx[AVM_FON_NSLOTS];		/* words for the next frame, IRQ only */

	/* FXS layer, owned by fxs.c */
	spinlock_t lock;
	struct mutex mtx;		/* open/release, ringing, teardown */
	struct mutex rd_mtx;		/* reader, rx_bounce */
	struct mutex wr_mtx;		/* writer, tx_bounce */
	struct mutex ev_mtx;		/* event reader */
	wait_queue_head_t wq;		/* audio readers and writers */
	wait_queue_head_t ev_wq;	/* event readers */
	struct hrtimer ring_timer;
	struct miscdevice misc;
	struct miscdevice ev_misc;
	bool registered;

	bool open;			/* [L] /dev/avm_fon is open */
	bool ev_open;			/* [L] /dev/avm_fon_ev is open */
	bool gone;			/* [L] hardware released */
	bool tx_primed;			/* [L] write() since open() */
	u64 frames;			/* [L] */
	u64 frames_base;		/* [L] value of frames at open() */
	u32 wake_cnt;			/* [L] */
	u32 ev_wake_w;			/* [L] */
	u32 rx_overruns;		/* [L] */
	u32 tx_underruns;		/* [L] */
	u16 status_rx;			/* [L] */
	struct fxs_hook hook;		/* [L] */
	struct fxs_ring ring;		/* [L] */
	struct fxs_bring rx;		/* [L] */
	struct fxs_bring tx_ring;	/* [L] */
	struct fxs_evring ev;		/* [L] */

	u8 rx_buf[FXS_AUDIO_RING];
	u8 tx_buf[FXS_AUDIO_RING];
	u8 rx_bounce[AVM_FON_BOUNCE];
	u8 tx_bounce[AVM_FON_BOUNCE];
};

struct avm_fon_dev *avm_fon_alloc(struct device *dev);
void avm_fon_put(struct avm_fon_dev *fd);
void avm_fon_fxs_reset(struct avm_fon_dev *fd, u16 ctrl, u16 *tx);
void avm_fon_fxs_set_ctrl(struct avm_fon_dev *fd, u16 ctrl);
void avm_fon_fxs_snapshot(struct avm_fon_dev *fd, u64 *frames, u16 *status);
void avm_fon_fxs_frame(struct avm_fon_dev *fd, const u16 *rx, u16 *tx);
int avm_fon_fxs_register(struct avm_fon_dev *fd);
void avm_fon_fxs_unregister(struct avm_fon_dev *fd);

#endif /* AVM_FON_H */
