/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * avm_fon - hardware independent logic of the FXS layer: control and status
 * word of the line interface, hook tracking, ring guard and the ring
 * buffers.  Everything here is pure (no locking, no I/O, time passed in by
 * the caller) so that it can be unit tested outside the kernel.
 *
 * The bit meanings were determined by analysing the vendor firmware for
 * interoperability and by measurements on the device; no vendor code is
 * used.
 */
#ifndef AVM_FON_FXS_LOGIC_H
#define AVM_FON_FXS_LOGIC_H

#include <linux/errno.h>
#include <linux/string.h>
#include <linux/types.h>

#include "uapi/avm_fon.h"

/*
 * Control word, sent to the line interface once per frame.
 *
 * LINE_A/LINE_B are two complementary line state bits; inverting both every
 * 20 ms while RING is set makes the line interface generate the 25 Hz
 * ringing voltage.  ACTIVE must be set for ringing to have any effect
 * (measured: 0x0003 <-> 0x0005 does not ring, 0x0013 <-> 0x0015 does).
 * The tested setup keeps ACTIVE set at all times outside ringing (0x0012)
 * and has been verified with ringing, hook detection, speech in both
 * directions and DTMF.  The vendor firmware was observed to send 0x0002
 * while a call is up; this driver does not do that.
 */
#define FXS_CTRL_RING		0x0001
#define FXS_CTRL_LINE_A		0x0002
#define FXS_CTRL_LINE_B		0x0004
#define FXS_CTRL_ACTIVE		0x0010

/* rest state: normal feed, ringing off */
#define FXS_CTRL_IDLE		(FXS_CTRL_LINE_A | FXS_CTRL_ACTIVE)
/* presence probe after link start: both line bits for about 200 ms */
#define FXS_CTRL_PROBE		(FXS_CTRL_LINE_A | FXS_CTRL_LINE_B)

/* Status word received from the line interface once per frame. */
#define FXS_STAT_REPLY		0x8000	/* reply to a command, not a status word */
#define FXS_STAT_ONHOOK		0x0008	/* 1: loop open (on-hook), 0: off-hook */

/* frames the hook bit must be stable before the ring guard trusts it */
#define FXS_HOOK_DEBOUNCE	8

/*
 * Ring guard.  The limits are conservative values chosen for this driver,
 * they are enforced regardless of what userspace asks for.
 */
#define FXS_RING_PERIOD_NS	20000000ULL	/* line bits inverted every 20 ms */
#define FXS_RING_MAX_NS		1500000000ULL	/* longest burst */
#define FXS_RING_PAUSE_NS	3500000000ULL	/* shortest pause between bursts */
#define FXS_RING_TRIP_TICKS	10		/* off-hook ticks that end a burst */

/* Ring buffers; sizes are powers of two, indices run freely and wrap. */
#define FXS_AUDIO_RING		8192	/* bytes per direction, ~1 s of A-law */
#define FXS_EV_RING		128	/* hook events */
#define FXS_BLOCK		160	/* 20 ms of A-law: wake-up and poll threshold */
#define FXS_SILENCE		0xd5	/* A-law idle pattern */

struct fxs_hook {
	u8 raw;		/* last raw state, 1 = off-hook */
	u8 deb;		/* debounced state, 1 = off-hook */
	u8 run;		/* frames since the last raw change */
	bool valid;	/* raw is valid (at least one status word seen) */
	bool deb_valid;	/* deb is valid */
};

struct fxs_ring {
	u64 start_ns;	/* start of the running burst */
	u64 end_ns;	/* end of the last burst */
	u32 ticks;	/* line inversions in this burst */
	u32 trip;	/* consecutive off-hook ticks */
	u16 ctrl;	/* control word to send */
	bool on;
	bool ended;	/* end_ns is valid */
};

struct fxs_bring {
	u8 *buf;	/* FXS_AUDIO_RING bytes */
	u32 r;
	u32 w;
};

struct fxs_evring {
	struct avm_fon_event ev[FXS_EV_RING];
	u32 r;
	u32 w;
};

static inline bool fxs_status_is_reply(u16 w)
{
	return w & FXS_STAT_REPLY;
}

static inline u8 fxs_status_offhook(u16 w)
{
	return !(w & FXS_STAT_ONHOOK);
}

static inline void fxs_hook_reset(struct fxs_hook *h)
{
	memset(h, 0, sizeof(*h));
}

/*
 * Feed one status word (reply words must be filtered by the caller).
 * Returns true if the raw hook state changed; the first word only
 * establishes the initial state and is not an edge.
 */
static inline bool fxs_hook_update(struct fxs_hook *h, u16 w)
{
	u8 off = fxs_status_offhook(w);
	bool edge = false;

	if (!h->valid) {
		h->valid = true;
		h->raw = off;
		h->run = 1;
	} else if (off != h->raw) {
		h->raw = off;
		h->run = 1;
		edge = true;
	} else if (h->run < FXS_HOOK_DEBOUNCE) {
		h->run++;
	}
	if (h->run >= FXS_HOOK_DEBOUNCE) {
		h->deb = h->raw;
		h->deb_valid = true;
	}
	return edge;
}

/* debounced off-hook; unknown counts as on-hook */
static inline bool fxs_hook_offhook(const struct fxs_hook *h)
{
	return h->deb_valid && h->deb;
}

static inline void fxs_ring_reset(struct fxs_ring *r, u16 ctrl)
{
	memset(r, 0, sizeof(*r));
	r->ctrl = ctrl;
}

/* Start a burst at @now; -EBUSY while ringing, off-hook or within the pause. */
static inline int fxs_ring_start(struct fxs_ring *r, u64 now, bool offhook)
{
	if (r->on || offhook)
		return -EBUSY;
	if (r->ended && now - r->end_ns < FXS_RING_PAUSE_NS)
		return -EBUSY;
	r->on = true;
	r->start_ns = now;
	r->ticks = 0;
	r->trip = 0;
	r->ctrl = FXS_CTRL_IDLE | FXS_CTRL_RING;
	return 0;
}

/* End a burst (no-op if none is running) and return to the rest state. */
static inline void fxs_ring_stop(struct fxs_ring *r, u64 now)
{
	if (!r->on)
		return;
	r->on = false;
	r->ended = true;
	r->end_ns = now;
	r->ctrl = FXS_CTRL_IDLE;
}

/*
 * Timer tick, every FXS_RING_PERIOD_NS while a burst runs.  Ends the burst
 * after FXS_RING_TRIP_TICKS consecutive off-hook ticks (ring trip) and
 * before an inversion that would exceed FXS_RING_MAX_NS.  Returns true if
 * the timer has to fire again.
 */
static inline bool fxs_ring_tick(struct fxs_ring *r, u64 now, bool offhook)
{
	if (!r->on)
		return false;
	if (offhook) {
		if (++r->trip >= FXS_RING_TRIP_TICKS) {
			fxs_ring_stop(r, now);
			return false;
		}
	} else {
		r->trip = 0;
	}
	if (now - r->start_ns + FXS_RING_PERIOD_NS > FXS_RING_MAX_NS) {
		fxs_ring_stop(r, now);
		return false;
	}
	r->ctrl ^= FXS_CTRL_LINE_A | FXS_CTRL_LINE_B;
	r->ticks++;
	return true;
}

static inline u32 fxs_bring_used(const struct fxs_bring *b)
{
	return b->w - b->r;
}

static inline u32 fxs_bring_space(const struct fxs_bring *b)
{
	return FXS_AUDIO_RING - fxs_bring_used(b);
}

/* Producer side of the receive ring: drops the oldest byte when full. */
static inline u32 fxs_bring_put_drop(struct fxs_bring *b, u8 c)
{
	u32 dropped = 0;

	if (fxs_bring_used(b) >= FXS_AUDIO_RING) {
		b->r++;
		dropped = 1;
	}
	b->buf[b->w % FXS_AUDIO_RING] = c;
	b->w++;
	return dropped;
}

/* Consumer side of the transmit ring; false if empty. */
static inline bool fxs_bring_get(struct fxs_bring *b, u8 *c)
{
	if (b->r == b->w)
		return false;
	*c = b->buf[b->r % FXS_AUDIO_RING];
	b->r++;
	return true;
}

/* Copy up to @n bytes out of the ring; returns the number copied. */
static inline u32 fxs_bring_read(struct fxs_bring *b, u8 *dst, u32 n)
{
	u32 used = fxs_bring_used(b);
	u32 off = b->r % FXS_AUDIO_RING;
	u32 k, first;

	k = n < used ? n : used;
	first = FXS_AUDIO_RING - off;
	if (first > k)
		first = k;
	memcpy(dst, b->buf + off, first);
	memcpy(dst + first, b->buf, k - first);
	b->r += k;
	return k;
}

/* Copy up to @n bytes into the ring; returns the number copied. */
static inline u32 fxs_bring_write(struct fxs_bring *b, const u8 *src, u32 n)
{
	u32 space = fxs_bring_space(b);
	u32 off = b->w % FXS_AUDIO_RING;
	u32 k, first;

	k = n < space ? n : space;
	first = FXS_AUDIO_RING - off;
	if (first > k)
		first = k;
	memcpy(b->buf + off, src, first);
	memcpy(b->buf, src + first, k - first);
	b->w += k;
	return k;
}

static inline u32 fxs_evring_used(const struct fxs_evring *e)
{
	return e->w - e->r;
}

/* Queue a hook event, dropping the oldest when full; returns 1 if dropped. */
static inline u32 fxs_evring_put(struct fxs_evring *e, u64 t_ns, u8 offhook)
{
	struct avm_fon_event *ev;
	u32 dropped = 0;

	if (fxs_evring_used(e) >= FXS_EV_RING) {
		e->r++;
		dropped = 1;
	}
	ev = &e->ev[e->w % FXS_EV_RING];
	memset(ev, 0, sizeof(*ev));
	ev->t_ns = t_ns;
	ev->type = AVM_FON_EV_HOOK;
	ev->val = offhook;
	e->w++;
	return dropped;
}

/* Copy up to @n events out of the ring; returns the number copied. */
static inline u32 fxs_evring_read(struct fxs_evring *e, struct avm_fon_event *dst, u32 n)
{
	u32 used = fxs_evring_used(e);
	u32 i, k;

	k = n < used ? n : used;
	for (i = 0; i < k; i++)
		dst[i] = e->ev[(e->r + i) % FXS_EV_RING];
	e->r += k;
	return k;
}

#endif /* AVM_FON_FXS_LOGIC_H */
