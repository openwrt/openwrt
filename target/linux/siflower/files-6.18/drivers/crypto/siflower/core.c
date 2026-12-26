// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21A6826/SF21H8898 crypto engine
 *
 * The engine has four DMA channels with a TX ring (descriptors pointing at
 * key, IV, header and data buffers) and an RX ring (output buffers) each.
 * Every request carries its own key, IV or hash state, so a request can go
 * to any channel. The engine has one core each for SHA-1/SHA-2, AES and
 * MD5, which get channels 0, 1 and 2; channel 3 stays idle. With one
 * outstanding DMA read the engine still works on one packet at a time.
 *
 * All requests go through sfc_submit(), which writes their descriptors to
 * the rings, or queues them while the rings are full or the engine is being
 * reset.
 *
 * sf21-crypto-engine.md collects what testing showed about the engine:
 * its structure, what it needs from every packet, its DMA bus, its faults
 * and how they look.
 */

#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/seq_file.h>
#include <linux/delay.h>

#include "sf21-crypto.h"

struct sfc_dev *sfc_dev;

/*
 * Debugging the engine's packet checks: wb_check 0 ignores the length and CT
 * the engine writes back, 1 logs a mismatch and returns the output anyway (so
 * a stress test can tell whether it was wrong), 2 resets the engine.
 */
#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
bool sfc_sw_faster = true;
module_param_named(sw_faster, sfc_sw_faster, bool, 0644);
MODULE_PARM_DESC(sw_faster, "use software where it is faster (default); 0: the engine for those too");

static unsigned int sfc_wb_check = 2;
module_param_named(wb_check, sfc_wb_check, uint, 0644);
MODULE_PARM_DESC(wb_check, "writeback length/CT mismatch: 0 ignore, 1 log only, 2 reset (default)");

/* debugging: the largest RX buffer, to find the engine's limit; at load only */
static unsigned int sfc_rx_max = SFC_RX_MAX;
module_param_named(rx_max, sfc_rx_max, uint, 0444);
MODULE_PARM_DESC(rx_max, "largest RX buffer in bytes, a multiple of 64 (default 16320)");

/* debugging: the largest TX buffer, to find the engine's limit; at load only */
static unsigned int sfc_tx_max = SFC_TX_MAX;
module_param_named(tx_max, sfc_tx_max, uint, 0444);
MODULE_PARM_DESC(tx_max, "largest TX buffer in bytes, 1 to 8191 (default 4096)");

/*
 * On a fault, the descriptors and registers go to the log at debug level
 * (dynamic debug); test builds print them as errors, unless dump=0.
 */
static bool sfc_dump = true;
module_param_named(dump, sfc_dump, bool, 0644);
MODULE_PARM_DESC(dump, "print the descriptors and registers on a fault as errors (default); 0: at debug level");

static bool sfc_replay = true;
module_param_named(replay, sfc_replay, bool, 0644);
MODULE_PARM_DESC(replay, "send requests caught by an engine reset again where safe (default); 0: fail them");
#else
#define sfc_wb_check	2
#define sfc_replay	true
#define sfc_rx_max	SFC_RX_MAX
#define sfc_tx_max	SFC_TX_MAX
#endif

#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
#define sfc_dump_on()	READ_ONCE(sfc_dump)
#else
#define sfc_dump_on()	false
#endif

/* the detail of a fault: an error in test builds, else at debug level */
#define sfc_detail(dev, fmt, ...)					\
	do {								\
		if (sfc_dump_on())					\
			dev_err(dev, fmt, ##__VA_ARGS__);		\
		else							\
			dev_dbg(dev, fmt, ##__VA_ARGS__);		\
	} while (0)

static inline u32 sfc_read(struct sfc_dev *sdev, u32 reg)
{
	return readl(sdev->base + reg);
}

static inline void sfc_write(struct sfc_dev *sdev, u32 reg, u32 val)
{
	writel(val, sdev->base + reg);
}

static inline void sfc_rmw(struct sfc_dev *sdev, u32 reg, u32 clear, u32 set)
{
	sfc_write(sdev, reg, (sfc_read(sdev, reg) & ~clear) | set);
}

/* Descriptor writers */

void sfc_tx_init(struct sfc_txw *w, u32 ct, bool decrypt, u32 pl)
{
	w->des3 = FIELD_PREP(SFC_TDES3_CT, ct) |
		  FIELD_PREP(SFC_TDES3_CM, decrypt) |
		  FIELD_PREP(SFC_TDES3_PL, pl);
	w->first = true;
	w->half = false;
}

static void sfc_tx_emit(struct sfc_txw *w, u32 b2_addr, u32 b2_len, u32 b2_type)
{
	if (w->ch) {
		unsigned int idx = (w->idx + w->n) % SFC_RING_SIZE;
		struct sfc_desc *d = &w->ch->tx[idx];

		d->des0 = cpu_to_le32(w->b1_addr);
		d->des1 = cpu_to_le32(b2_addr);
		d->des2 = cpu_to_le32(SFC_TDES2_ED |
				      FIELD_PREP(SFC_TDES2_B1L, w->b1_len) |
				      FIELD_PREP(SFC_TDES2_B2L, b2_len) |
				      FIELD_PREP(SFC_TDES2_B2T, b2_type));
		d->des3 = cpu_to_le32(SFC_TDES3_OWN |
				      (w->first ? SFC_TDES3_FD : 0) |
				      (w->n + 1 == w->total ? SFC_TDES3_LD : 0) |
				      FIELD_PREP(SFC_TDES3_B1T, w->b1_type) |
				      w->des3);
		w->last = idx;
	}
	w->first = false;
	w->half = false;
	w->n++;
}

/* Add a buffer; each descriptor takes two, longer buffers are split */
void sfc_tx_buf(struct sfc_txw *w, dma_addr_t addr, u32 len, u32 type)
{
	while (len) {
		u32 piece = min_t(u32, len, sfc_tx_max);

#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
		if (piece > SFC_TX_MAX && w->ch)
			w->ch->sdev->tx_big++;
#endif
		if (w->half) {
			sfc_tx_emit(w, addr, piece, type);
		} else {
			w->b1_addr = addr;
			w->b1_len = piece;
			w->b1_type = type;
			w->half = true;
		}
		addr += piece;
		len -= piece;
	}
}

/*
 * Start the next buffer in a new descriptor. An empty second buffer gets the
 * first one's type, as the vendor driver does.
 */
void sfc_tx_flush(struct sfc_txw *w)
{
	if (w->half)
		sfc_tx_emit(w, 0, 0, w->b1_type);
}

/* Add @len bytes of a DMA-mapped scatterlist, starting @skip bytes in */
void sfc_tx_sg(struct sfc_txw *w, struct scatterlist *sgl, int nents,
	       u32 skip, u32 len, u32 type)
{
	struct scatterlist *sg;
	int i;

	for_each_sg(sgl, sg, nents, i) {
		u32 seg = sg_dma_len(sg);

		if (!len)
			break;
		if (skip >= seg) {
			skip -= seg;
			continue;
		}
		seg = min(seg - skip, len);
		sfc_tx_buf(w, sg_dma_address(sg) + skip, seg, type);
		len -= seg;
		skip = 0;
	}
	WARN_ON(len);
}

static void sfc_rx_emit(struct sfc_rxw *w, u32 b2_addr, u32 b2_len)
{
	if (w->ch) {
		unsigned int idx = (w->idx + w->n) % SFC_RING_SIZE;
		struct sfc_desc *d = &w->ch->rx[idx];

		d->des0 = cpu_to_le32(w->b1_addr);
		d->des1 = cpu_to_le32(b2_addr);
		d->des2 = cpu_to_le32(FIELD_PREP(SFC_RDES2_B1L, w->b1_len) |
				      FIELD_PREP(SFC_RDES2_B2L, b2_len));
		d->des3 = cpu_to_le32(SFC_RDES3_OWN | w->des3 |
				      (w->n + 1 == w->total ? SFC_RDES3_IOC : 0));
		w->last = idx;
	}
	w->half = false;
	w->n++;
}

void sfc_rx_buf(struct sfc_rxw *w, dma_addr_t addr, u32 len)
{
	while (len) {
		u32 piece = min_t(u32, len, sfc_rx_max);

		if (w->half) {
			sfc_rx_emit(w, addr, piece);
		} else {
			w->b1_addr = addr;
			w->b1_len = piece;
			w->half = true;
		}
		addr += piece;
		len -= piece;
	}
}

void sfc_rx_sg(struct sfc_rxw *w, struct scatterlist *sgl, int nents,
	       u32 skip, u32 len)
{
	struct scatterlist *sg;
	int i;

	for_each_sg(sgl, sg, nents, i) {
		u32 seg = sg_dma_len(sg);

		if (!len)
			break;
		if (skip >= seg) {
			skip -= seg;
			continue;
		}
		seg = min(seg - skip, len);
		sfc_rx_buf(w, sg_dma_address(sg) + skip, seg);
		len -= seg;
		skip = 0;
	}
	WARN_ON(len);
}

/*
 * Can the engine write @len bytes straight to a DMA-mapped scatterlist,
 * starting @skip bytes in? Every RX buffer must start and end aligned. This
 * looks at the DMA addresses: dma_map_sg() may have bounced an entry
 * through swiotlb and changed its alignment.
 */
bool sfc_out_aligned(struct scatterlist *sgl, int nents, u32 skip, u32 len)
{
	struct scatterlist *sg;
	int i;

	for_each_sg(sgl, sg, nents, i) {
		u32 seg = sg_dma_len(sg);

		if (skip >= seg) {
			skip -= seg;
			continue;
		}
		seg = min(seg - skip, len);
		if (!IS_ALIGNED(sg_dma_address(sg) + skip, SFC_RX_ALIGN) ||
		    !IS_ALIGNED(seg, SFC_RX_ALIGN))
			return false;
		len -= seg;
		skip = 0;
		if (!len)
			return true;
	}
	return false;
}

/*
 * While requests are in flight, the watchdog looks for lost completion
 * interrupts this often: a CCM encryption that aborts without writing its
 * last descriptor raises none (see sfc_watchdog()).
 */
#define SFC_WD_TICK		max(HZ / 50, 1)

/* Request queueing */

static void sfc_build(struct sfc_req *r, struct sfc_chan *ch,
		      struct sfc_txw *tw, struct sfc_rxw *rw)
{
	*tw = (struct sfc_txw){ .ch = ch, .idx = r->ch->tx_head,
				.total = ch ? r->ntx : 0 };
	*rw = (struct sfc_rxw){ .ch = ch, .idx = r->ch->rx_head,
				.total = ch ? r->nrx : 0 };
	r->ops->build(r, tw, rw);
	sfc_tx_flush(tw);
	if (rw->half)
		sfc_rx_emit(rw, 0, 0);
}

/* Whether the request's channel has room for it now */
static bool sfc_has_room(struct sfc_dev *sdev, struct sfc_req *r)
{
	struct sfc_chan *ch = r->ch;

	return !sdev->resetting &&
	       ch->tx_used + r->ntx < SFC_RING_SIZE &&
	       ch->rx_used + r->nrx < SFC_RING_SIZE;
}

static void sfc_post(struct sfc_dev *sdev, struct sfc_req *r)
{
	struct sfc_chan *ch = r->ch;
	struct sfc_txw tw;
	struct sfc_rxw rw;

	lockdep_assert_held(&sdev->lock);

	sfc_build(r, ch, &tw, &rw);
	WARN_ON(tw.n != r->ntx || rw.n != r->nrx);

	ch->reqs[rw.last] = r;
	r->tx_first = ch->tx_head;
	r->rx_first = ch->rx_head;
	ch->tx_head = (ch->tx_head + r->ntx) % SFC_RING_SIZE;
	ch->rx_head = (ch->rx_head + r->nrx) % SFC_RING_SIZE;
	ch->tx_used += r->ntx;
	ch->rx_used += r->nrx;
	sdev->inflight++;
	if (sdev->wd_slow) {
		sdev->wd_slow = false;
		mod_timer(&sdev->watchdog, jiffies + SFC_WD_TICK);
	}

	/* writel() orders the descriptor writes before the tail pointers */
	sfc_write(sdev, SFC_CH_RX_TAIL(ch->id),
		  ch->rx_dma + ch->rx_head * sizeof(struct sfc_desc));
	sfc_write(sdev, SFC_CH_TX_TAIL(ch->id),
		  ch->tx_dma + ch->tx_head * sizeof(struct sfc_desc));
}

/*
 * Start the requests waiting for a channel, in order, as far as they can
 * start. Each channel has a queue of its own, so that requests for one
 * channel never wait behind ones for another.
 */
static void sfc_drain_chan(struct sfc_dev *sdev, struct sfc_chan *ch)
{
	struct sfc_req *r, *tmp;

	list_for_each_entry_safe(r, tmp, &ch->queue, node) {
		if (!sfc_has_room(sdev, r))
			break;
		list_del(&r->node);
		ch->qlen--;
		sfc_post(sdev, r);
	}
}

/* Whether any request waits for a channel */
static bool sfc_waiting(struct sfc_dev *sdev)
{
	unsigned int i;

	for (i = 0; i < SFC_NUM_CH; i++)
		if (!list_empty(&sdev->chan[i].queue))
			return true;
	return false;
}

/*
 * After an engine reset: while it was in reset, requests for every channel
 * waited (sfc_has_room()).
 */
static void sfc_drain(struct sfc_dev *sdev)
{
	unsigned int i;

	for (i = 0; i < SFC_NUM_CH; i++)
		sfc_drain_chan(sdev, &sdev->chan[i]);
}

/*
 * Hand a request to the engine. Its ops->done() is called from the
 * completion tasklet once the engine is done with it, or with BH disabled
 * from the reset work if it fails then. Requests for channel @chan are
 * started in the order they were submitted.
 */
int sfc_submit(struct sfc_dev *sdev, struct sfc_req *r, unsigned int chan)
{
	struct sfc_txw tw;
	struct sfc_rxw rw;

	if (WARN_ON(chan >= SFC_NUM_CH))
		return -EINVAL;
	r->ch = &sdev->chan[chan];
	sfc_build(r, NULL, &tw, &rw);
	if (!tw.n || !rw.n || tw.n >= SFC_RING_SIZE || rw.n >= SFC_RING_SIZE)
		return -EINVAL;
	r->ntx = tw.n;
	r->nrx = rw.n;
	r->tries = 0;

	spin_lock_bh(&sdev->lock);
	if (r->ch->qlen >= SFC_QUEUE_MAX && !r->backlog) {
		sdev->refused++;
		spin_unlock_bh(&sdev->lock);
		return -ENOSPC;
	}
	sdev->submitted++;
	if (list_empty(&r->ch->queue) && sfc_has_room(sdev, r)) {
		sfc_post(sdev, r);
	} else {
		list_add_tail(&r->node, &r->ch->queue);
		r->ch->qlen++;
		sdev->queued++;
	}
	spin_unlock_bh(&sdev->lock);

	return -EINPROGRESS;
}

static bool sfc_rx_pending(struct sfc_chan *ch)
{
	u32 rdes3 = le32_to_cpu(READ_ONCE(ch->rx[READ_ONCE(ch->rx_tail)].des3));

	return READ_ONCE(ch->rx_used) && !(rdes3 & SFC_RDES3_OWN);
}

static void sfc_chan_init(struct sfc_dev *sdev, struct sfc_chan *ch);
static void sfc_chan_start(struct sfc_dev *sdev, struct sfc_chan *ch);
static void sfc_chan_stop(struct sfc_dev *sdev, struct sfc_chan *ch);

static void sfc_dump_chan(struct sfc_dev *sdev, struct sfc_chan *ch)
{
	unsigned int i = ch->id;

	sfc_detail(sdev->dev,
		"ch%u: status %08x debug %08x tx desc %08x buf %08x rx desc %08x buf %08x; global debug %08x %08x %08x %08x\n",
		i, sfc_read(sdev, SFC_CH_STATUS(i)),
		sfc_read(sdev, SFC_CH_DEBUG_STATUS(i)),
		sfc_read(sdev, SFC_CH_CUR_TX(i)), sfc_read(sdev, SFC_CH_CUR_TX_BUF(i)),
		sfc_read(sdev, SFC_CH_CUR_RX(i)), sfc_read(sdev, SFC_CH_CUR_RX_BUF(i)),
		sfc_read(sdev, SFC_DMA_DEBUG_STATUS(0)),
		sfc_read(sdev, SFC_DMA_DEBUG_STATUS(1)),
		sfc_read(sdev, SFC_DMA_DEBUG_STATUS(2)),
		sfc_read(sdev, SFC_DMA_DEBUG_STATUS(3)));
}

/* The request an RX descriptor belongs to: the next one ending at or after it */
static struct sfc_req *sfc_owner(struct sfc_chan *ch, unsigned int idx)
{
	unsigned int i;

	for (i = 0; i < ch->rx_used; i++) {
		struct sfc_req *r = ch->reqs[(idx + i) % SFC_RING_SIZE];

		if (r)
			return r;
	}
	return NULL;
}

static void sfc_dump_req(struct sfc_dev *sdev, struct sfc_chan *ch,
			 struct sfc_req *r)
{
	unsigned int i, idx;
	unsigned int tx_old = (ch->tx_head + SFC_RING_SIZE - ch->tx_used) %
			      SFC_RING_SIZE;

	if (!r)
		return;
	sfc_detail(sdev->dev, "ch%u: %s request, %u TX descriptors from %u, %u RX from %u\n",
		   ch->id, r->ops->name, r->ntx,
		   r->tx_first, r->nrx, r->rx_first);
	/* from the last descriptor of the packet before */
	for (i = SFC_RING_SIZE - 1; i != r->ntx; i = (i + 1) % SFC_RING_SIZE) {
		struct sfc_desc *d = &ch->tx[idx = (r->tx_first + i) % SFC_RING_SIZE];

		sfc_detail(sdev->dev, "  tx[%u] %08x %08x %08x %08x%s\n", idx,
			   le32_to_cpu(d->des0), le32_to_cpu(d->des1),
			   le32_to_cpu(d->des2), le32_to_cpu(d->des3),
			   (idx + SFC_RING_SIZE - tx_old) % SFC_RING_SIZE < ch->tx_used ?
			   "" : " (not in flight)");
	}
	/* and the RX descriptor after, which the packet may have run into */
	for (i = SFC_RING_SIZE - 1; i != r->nrx + 1; i = (i + 1) % SFC_RING_SIZE) {
		struct sfc_desc *d = &ch->rx[idx = (r->rx_first + i) % SFC_RING_SIZE];
		bool live = (idx + SFC_RING_SIZE - ch->rx_tail) % SFC_RING_SIZE <
			    ch->rx_used;
		struct sfc_req *o = live ? sfc_owner(ch, idx) : NULL;

		sfc_detail(sdev->dev, "  rx[%u] %08x %08x %08x %08x%s%s%s\n", idx,
			   le32_to_cpu(d->des0), le32_to_cpu(d->des1),
			   le32_to_cpu(d->des2), le32_to_cpu(d->des3),
			   live ? "" : " (not in flight)",
			   o && o != r ? " next: " : "",
			   o && o != r ? o->ops->name : "");
		if (o && o != r && o->wb_len)
			sfc_detail(sdev->dev, "    next expects ct %u len %u\n",
				   o->wb_ct, o->wb_len);
	}
}

/*
 * Whether an RX descriptor's writeback fits the request it belongs to (@r is
 * set on its last descriptor only): the first starts the packet, the last
 * ends it, with the length and CT of this request, and none in between
 * does either. This is what catches a packet run in the wrong mode or
 * without its tag ("How faults look" in sf21-crypto-engine.md).
 */
static bool sfc_wb_ok(struct sfc_chan *ch, struct sfc_req *r, u32 rdes3)
{
	if (!!(rdes3 & SFC_RDES3_WB_FD) == ch->rx_in_req)
		return false;
	if (!r)
		return !(rdes3 & SFC_RDES3_WB_LD);
	return !r->wb_len ||
	       (FIELD_GET(SFC_RDES3_WB_LEN, rdes3) == r->wb_len &&
		FIELD_GET(SFC_RDES3_WB_CT, rdes3) == r->wb_ct);
}

/* Only the length and CT of a request's last descriptor are optional */
static bool sfc_wb_soft(struct sfc_chan *ch, struct sfc_req *r, u32 rdes3)
{
	return r && sfc_wb_check < 2 &&
	       !!(rdes3 & SFC_RDES3_WB_FD) != ch->rx_in_req;
}

static void sfc_hw_init(struct sfc_dev *sdev);
static void sfc_hw_start(struct sfc_dev *sdev);
static void sfc_hw_stop(struct sfc_dev *sdev);

/* How long a reset waits for the DMA to finish its bus transfers */
#define SFC_BUS_IDLE_US		1000

static const char *const sfc_fatal_str[] = {
	[SFC_FATAL_FBE]		= "fatal bus error",
	[SFC_FATAL_PACKET]	= "malformed packet",
	[SFC_FATAL_STALL]	= "stall",
	[SFC_FATAL_FORCED]	= "reset requested",
};

/*
 * How long a reset waits for the other channels to finish their requests,
 * and how long it goes on waiting without any of them completing one: a
 * faulty packet can hold up every channel.
 */
#define SFC_QUIESCE_US		20000
#define SFC_QUIESCE_IDLE_US	2000

/* Times a request is sent again after resets before it fails */
#define SFC_REPLAY_MAX		2

/*
 * Whether a request caught by a reset can go back on the engine, once the
 * engine is quiet: requests whose input the engine may have written (an
 * in-place request with its output written straight to the destination)
 * fail instead. The engine has been seen to write a packet's output into
 * the next request's buffers ("CCM encryption" in sf21-crypto-engine.md).
 */
static bool sfc_replay_ok(struct sfc_req *r)
{
	if (!sfc_replay || !r->ops->replay || r->tries >= SFC_REPLAY_MAX ||
	    !r->ops->replay(r))
		return false;
	r->tries++;
	return true;
}

/*
 * After a fatal bus error, a malformed packet or a stall, reset the engine:
 * one stuck packet can hold up all the channels, and resetting a channel's
 * registers does not reset its DMA pointers. The other channels first get a
 * moment to finish what they have. Requests still on the engine then go
 * back to the front of their queues where that is safe, and fail otherwise.
 */
static void sfc_reset_work(struct work_struct *work)
{
	struct sfc_dev *sdev = container_of(work, struct sfc_dev, reset_work);
	struct list_head replay[SFC_NUM_CH];
	struct sfc_req *r, *tmp;
	unsigned int i, failed = 0, resent = 0, idle = 0;
	unsigned long progress = 0, now;
	const char *why = "?";
	unsigned int wait;
	bool quiet = false;
	int who = -1;
	u32 bus = 0;
	LIST_HEAD(done);

	/*
	 * Two causes found close together can queue the work again while it
	 * runs; the first run handles both, so a later one finds nothing to do.
	 */
	for (i = 0; i < SFC_NUM_CH && !READ_ONCE(sdev->chan[i].fatal); i++)
		;
	if (i == SFC_NUM_CH)
		return;

	/*
	 * Start nothing new, and let the channels without a fault complete
	 * what they have, as long as the engine lets them: their completion
	 * tasklets keep running until below.
	 */
	spin_lock_bh(&sdev->lock);
	sdev->resetting = true;
	spin_unlock_bh(&sdev->lock);
	for (wait = 0; wait < SFC_QUIESCE_US && idle < SFC_QUIESCE_IDLE_US;
	     wait += 200) {
		for (i = 0, now = 0; i < SFC_NUM_CH; i++)
			now += READ_ONCE(sdev->chan[i].completed);
		idle = now == progress ? idle + 200 : 0;
		progress = now;
		for (i = 0; i < SFC_NUM_CH; i++)
			if (!READ_ONCE(sdev->chan[i].fatal) &&
			    READ_ONCE(sdev->chan[i].rx_used))
				break;
		if (i == SFC_NUM_CH)
			break;
		usleep_range(200, 300);
	}

	/*
	 * Nothing may touch the registers while the engine is in reset: an
	 * access then can hang the bus. The status and sysbus_mode files check
	 * resetting.
	 */
	timer_delete_sync(&sdev->watchdog);
	for (i = 0; i < SFC_NUM_CH; i++) {
		disable_irq(sdev->chan[i].irq);
		tasklet_disable(&sdev->chan[i].done_task);
	}

	spin_lock_bh(&sdev->lock);
	sfc_hw_stop(sdev);
	for (i = 0; i < SFC_NUM_CH; i++) {
		struct sfc_chan *ch = &sdev->chan[i];
		u8 fatal = READ_ONCE(ch->fatal);

		INIT_LIST_HEAD(&replay[i]);

		if (fatal) {
			if (who < 0) {
				who = i;
				why = sfc_fatal_str[fatal];
				quiet = fatal == SFC_FATAL_FORCED;
			}
			if (fatal == SFC_FATAL_FBE)
				ch->fbe++;
			WRITE_ONCE(ch->fatal, 0);
		}
		if (ch->rx_used && !quiet)
			sfc_dump_chan(sdev, ch);
		while (ch->rx_used) {
			unsigned int idx = ch->rx_tail;

			r = ch->reqs[idx];
			ch->reqs[idx] = NULL;
			ch->rx_tail = (idx + 1) % SFC_RING_SIZE;
			ch->rx_used--;
			if (r)
				list_add_tail(&r->node, &replay[i]);
		}
		ch->tx_used = 0;
	}
	sdev->inflight = 0;
	spin_unlock_bh(&sdev->lock);

	/*
	 * Let the DMA finish the bus reads and writes it has started before
	 * resetting it: a reset with one outstanding may hang the SoC's bus
	 * (a silent reboot after about 300 resets forced under load). A stuck
	 * engine may never finish, so after a while reset it anyway.
	 */
	for (wait = 0; wait < SFC_BUS_IDLE_US; wait += 10) {
		bus = sfc_read(sdev, SFC_DMA_DEBUG_STATUS(0));
		if (!(bus & SFC_AXI_BUSY))
			break;
		udelay(10);
	}
	if (wait)
		sdev->reset_busy++;
	if (wait >= SFC_BUS_IDLE_US)
		sdev->reset_stuck++;

	sfc_detail(sdev->dev, "%s on ch%d: resetting the engine\n", why, who);
	if (wait)
		sfc_detail(sdev->dev, "bus %s after %u us (%08x)\n",
			   wait < SFC_BUS_IDLE_US ? "idle" : "still busy",
			   wait, bus);

	reset_control_assert(sdev->app_rst);
	reset_control_assert(sdev->csr_rst);
	usleep_range(10, 20);
	reset_control_deassert(sdev->csr_rst);
	reset_control_deassert(sdev->app_rst);

	/* the engine writes nothing now: get the requests ready to go again */
	for (i = 0; i < SFC_NUM_CH; i++) {
		list_for_each_entry_safe(r, tmp, &replay[i], node) {
			if (sfc_replay_ok(r)) {
				resent++;
				continue;
			}
			list_move_tail(&r->node, &done);
			failed++;
		}
	}

	spin_lock_bh(&sdev->lock);
	sfc_hw_init(sdev);
	sfc_hw_start(sdev);
	sdev->resets++;
	sdev->replayed += resent;
	sdev->resetting = false;
	/* in their order, ahead of the requests that were waiting */
	for (i = 0; i < SFC_NUM_CH; i++) {
		sdev->chan[i].qlen += list_count_nodes(&replay[i]);
		list_splice(&replay[i], &sdev->chan[i].queue);
	}
	sfc_drain(sdev);
	spin_unlock_bh(&sdev->lock);

	for (i = 0; i < SFC_NUM_CH; i++) {
		tasklet_enable(&sdev->chan[i].done_task);
		enable_irq(sdev->chan[i].irq);
		/*
		 * A completion of a request started by sfc_drain() above can
		 * raise its interrupt while it is still disabled, and that
		 * interrupt is lost: look for completions once.
		 */
		tasklet_schedule(&sdev->chan[i].done_task);
	}
	mod_timer(&sdev->watchdog, jiffies + SFC_WD_TICK);

	/* one line per reset, whatever the detail above */
	if (failed)
		dev_err_ratelimited(sdev->dev,
				    "%s on ch%d: engine reset, failed %u requests, sent %u again\n",
				    why, who, failed, resent);
	else
		dev_warn_ratelimited(sdev->dev,
				     "%s on ch%d: engine reset, sent %u requests again\n",
				     why, who, resent);
	/* callers such as ESP expect their completions in softirq context */
	local_bh_disable();
	list_for_each_entry_safe(r, tmp, &done, node) {
		list_del_init(&r->node);
		r->ops->done(r, 0, -EIO);
	}
	local_bh_enable();
}

static void sfc_done_task(struct tasklet_struct *t)
{
	struct sfc_chan *ch = from_tasklet(ch, t, done_task);
	struct sfc_dev *sdev = ch->sdev;
	struct sfc_req *r, *tmp;
	LIST_HEAD(done);

	if (unlikely(READ_ONCE(ch->fatal))) {
		schedule_work(&sdev->reset_work);
		return;
	}

	spin_lock(&sdev->lock);
	while (ch->rx_used) {
		unsigned int idx = ch->rx_tail;
		u32 rdes3 = le32_to_cpu(READ_ONCE(ch->rx[idx].des3));

		if (rdes3 & SFC_RDES3_OWN)
			break;
		dma_rmb();

		r = ch->reqs[idx];
		if (unlikely(r && !(rdes3 & SFC_RDES3_WB_LD))) {
			/*
			 * The packet runs on into the next request's buffers,
			 * and the engine will stall when it runs out of them.
			 * Reset the channel before freeing anything it may
			 * still read.
			 */
			sfc_detail(sdev->dev,
				   "ch%u: packet did not end in its last RX descriptor (%08x)\n",
				   ch->id, rdes3);
			sfc_dump_req(sdev, ch, sfc_owner(ch, idx));
			WRITE_ONCE(ch->fatal, SFC_FATAL_PACKET);
			break;
		}
		if (unlikely(!sfc_wb_ok(ch, r, rdes3)) &&
		    !sfc_wb_soft(ch, r, rdes3)) {
			/*
			 * The engine's packets and our requests are out of
			 * step, or the engine ran the packet in another mode
			 * (it has run a GCM decryption as CTR: wrong text, and
			 * no tag check): the output in these buffers is wrong.
			 * Fail them all rather than return it.
			 */
			sfc_detail(sdev->dev,
				   "ch%u: packet does not match its request (%08x)\n",
				   ch->id, rdes3);
			sfc_dump_req(sdev, ch, sfc_owner(ch, idx));
			WRITE_ONCE(ch->fatal, SFC_FATAL_PACKET);
			break;
		}
		if (unlikely(!sfc_wb_ok(ch, r, rdes3)) && sfc_wb_check) {
			ch->wb_bad++;
			dev_err(sdev->dev,
				"ch%u: packet does not match its request (%08x), returning it anyway\n",
				ch->id, rdes3);
			sfc_dump_req(sdev, ch, r);
		}
		ch->rx_in_req = !r;
		ch->reqs[idx] = NULL;
		ch->rx_tail = (idx + 1) % SFC_RING_SIZE;
		ch->rx_used--;
		if (!r)		/* not the last RX descriptor of its request */
			continue;

		ch->tx_used -= r->ntx;
		sdev->inflight--;
		sdev->completed++;
		WRITE_ONCE(ch->completed, ch->completed + 1);
		r->rdes3 = rdes3;
		list_add_tail(&r->node, &done);
	}
	if (likely(!READ_ONCE(ch->fatal)))
		sfc_drain_chan(sdev, ch);
	spin_unlock(&sdev->lock);

	list_for_each_entry_safe(r, tmp, &done, node) {
		list_del_init(&r->node);
		r->ops->done(r, r->rdes3, 0);
	}

	if (unlikely(READ_ONCE(ch->fatal))) {
		schedule_work(&sdev->reset_work);
		return;
	}

	sfc_write(sdev, SFC_CH_INT_EN(ch->id), SFC_INT_EN);
	/* a packet may have completed while the interrupt was masked */
	if (sfc_rx_pending(ch) || READ_ONCE(ch->fatal))
		tasklet_schedule(&ch->done_task);
}

static irqreturn_t sfc_irq(int irq, void *data)
{
	struct sfc_chan *ch = data;
	struct sfc_dev *sdev = ch->sdev;
	u32 status = sfc_read(sdev, SFC_CH_STATUS(ch->id));

	if (!(status & (SFC_RI | SFC_FBE)))
		return IRQ_NONE;

	if (status & SFC_FBE)
		WRITE_ONCE(ch->fatal, SFC_FATAL_FBE);
	sfc_write(sdev, SFC_CH_STATUS(ch->id),
		  status & (SFC_RI | SFC_RBU | SFC_FBE | SFC_AIS | SFC_NIS));
	sfc_write(sdev, SFC_CH_INT_EN(ch->id), 0);
	tasklet_schedule(&ch->done_task);

	return IRQ_HANDLED;
}

/*
 * Look for channels that made no progress: a fatal bus error whose
 * interrupt did not reach us, a lost completion interrupt, or a hung
 * engine. While requests are in flight this runs every SFC_WD_TICK, so that
 * a lost interrupt costs milliseconds; when the engine is idle, once a
 * second, and sfc_post() brings it forward.
 */
#define SFC_WD_STALL_SECS	5

static void sfc_watchdog(struct timer_list *t)
{
	struct sfc_dev *sdev = timer_container_of(sdev, t, watchdog);
	bool busy = false;
	unsigned int i;

	spin_lock(&sdev->lock);
	for (i = 0; i < SFC_NUM_CH && !sdev->resetting; i++) {
		struct sfc_chan *ch = &sdev->chan[i];
		unsigned long completed = READ_ONCE(ch->completed);
		bool pending;

		if (sfc_read(sdev, SFC_CH_STATUS(i)) & SFC_FBE) {
			WRITE_ONCE(ch->fatal, SFC_FATAL_FBE);
			tasklet_schedule(&ch->done_task);
			continue;
		}
		if (!READ_ONCE(ch->rx_used))
			ch->wd_pending = false;
		if (!READ_ONCE(ch->rx_used) || completed != ch->wd_completed) {
			ch->wd_completed = completed;
			ch->wd_since = jiffies;
			ch->wd_pending = false;
			busy |= !!READ_ONCE(ch->rx_used);
			continue;
		}
		busy = true;
		/*
		 * A completion waiting through two checks lost its interrupt
		 * (one waiting through one may just not have been handled yet)
		 */
		pending = sfc_rx_pending(ch);
		if (pending && ch->wd_pending) {
			ch->missed++;
			sfc_detail(sdev->dev, "ch%u: missed completion interrupt\n", i);
			tasklet_schedule(&ch->done_task);
		}
		ch->wd_pending = pending;
		if (pending)
			continue;
		if (time_after(jiffies, ch->wd_since + SFC_WD_STALL_SECS * HZ)) {
			sfc_detail(sdev->dev,
				   "ch%u: no progress for %u s with %u RX descriptors in flight\n",
				   i, SFC_WD_STALL_SECS, READ_ONCE(ch->rx_used));
			/* the oldest packet on the channel is the one stuck */
			sfc_dump_req(sdev, ch, sfc_owner(ch, ch->rx_tail));
			WRITE_ONCE(ch->fatal, SFC_FATAL_STALL);
			schedule_work(&sdev->reset_work);
			ch->wd_since = jiffies;
		}
	}
	sdev->wd_slow = !busy && !sdev->resetting;
	spin_unlock(&sdev->lock);
	mod_timer(&sdev->watchdog, jiffies + (busy ? SFC_WD_TICK : HZ));
}

/* Hardware setup */

static int sfc_init_rings(struct sfc_dev *sdev)
{
	size_t size = SFC_RING_SIZE * sizeof(struct sfc_desc);
	unsigned int i;

	for (i = 0; i < SFC_NUM_CH; i++) {
		struct sfc_chan *ch = &sdev->chan[i];

		ch->tx = dmam_alloc_coherent(sdev->dev, size, &ch->tx_dma, GFP_KERNEL);
		ch->rx = dmam_alloc_coherent(sdev->dev, size, &ch->rx_dma, GFP_KERNEL);
		ch->reqs = devm_kcalloc(sdev->dev, SFC_RING_SIZE, sizeof(*ch->reqs),
					GFP_KERNEL);
		if (!ch->tx || !ch->rx || !ch->reqs)
			return -ENOMEM;
	}
	return 0;
}

/* Reset a channel's rings and point the hardware at them; it must be stopped */
static void sfc_chan_init(struct sfc_dev *sdev, struct sfc_chan *ch)
{
	size_t size = SFC_RING_SIZE * sizeof(struct sfc_desc);
	unsigned int i = ch->id;

	sfc_rmw(sdev, SFC_CH_RX_CONTROL(i), SFC_RXPBL | SFC_RBSZ,
		FIELD_PREP(SFC_RXPBL, 8));
	sfc_rmw(sdev, SFC_CH_TX_CONTROL(i), SFC_TXPBL, FIELD_PREP(SFC_TXPBL, 4));

	memset(ch->tx, 0, size);
	memset(ch->rx, 0, size);
	memset(ch->reqs, 0, SFC_RING_SIZE * sizeof(*ch->reqs));
	ch->tx_head = ch->rx_head = ch->rx_tail = 0;
	ch->tx_used = ch->rx_used = 0;
	ch->rx_in_req = false;

	sfc_write(sdev, SFC_CH_TX_BASE(i), ch->tx_dma);
	sfc_write(sdev, SFC_CH_TX_TAIL(i), ch->tx_dma + size);
	sfc_write(sdev, SFC_CH_TX_RING_LEN(i), SFC_RING_SIZE - 1);
	sfc_write(sdev, SFC_CH_RX_BASE(i), ch->rx_dma);
	sfc_write(sdev, SFC_CH_RX_TAIL(i), ch->rx_dma + size);
	sfc_write(sdev, SFC_CH_RX_RING_LEN(i), SFC_RING_SIZE - 1);

	sfc_write(sdev, SFC_CH_INT_EN(i), 0);
	sfc_write(sdev, SFC_CH_STATUS(i), SFC_STATUS_ALL);
}

static void sfc_chan_start(struct sfc_dev *sdev, struct sfc_chan *ch)
{
	sfc_rmw(sdev, SFC_CH_RX_CONTROL(ch->id), 0, SFC_RXST);
	sfc_rmw(sdev, SFC_CH_TX_CONTROL(ch->id), 0, SFC_TXST);
	sfc_write(sdev, SFC_CH_INT_EN(ch->id), SFC_INT_EN);
}

static void sfc_chan_stop(struct sfc_dev *sdev, struct sfc_chan *ch)
{
	sfc_write(sdev, SFC_CH_INT_EN(ch->id), 0);
	sfc_rmw(sdev, SFC_CH_TX_CONTROL(ch->id), SFC_TXST, 0);
	sfc_rmw(sdev, SFC_CH_RX_CONTROL(ch->id), SFC_RXST, 0);
}

static void sfc_hw_init(struct sfc_dev *sdev)
{
	unsigned int i;

	sfc_write(sdev, SFC_US_ENDIAN_CFG, SFC_US_ENDIAN_BIG);
	sfc_write(sdev, SFC_SYSBUS_MODE, sdev->sysbus_mode);
	sfc_write(sdev, SFC_TX_EDMA_CTRL, SFC_TEDM);
	sfc_write(sdev, SFC_RX_EDMA_CTRL, SFC_REDM);
	for (i = 0; i < SFC_NUM_CH; i++)
		sfc_chan_init(sdev, &sdev->chan[i]);
}

static void sfc_hw_start(struct sfc_dev *sdev)
{
	unsigned int i;

	for (i = 0; i < SFC_NUM_CH; i++)
		sfc_chan_start(sdev, &sdev->chan[i]);
}

static void sfc_hw_stop(struct sfc_dev *sdev)
{
	unsigned int i;

	for (i = 0; i < SFC_NUM_CH; i++)
		sfc_chan_stop(sdev, &sdev->chan[i]);
}

static int sfc_power_on(struct sfc_dev *sdev)
{
	int ret;

	ret = clk_prepare_enable(sdev->csr_clk);
	if (ret)
		return ret;
	ret = clk_prepare_enable(sdev->app_clk);
	if (ret)
		goto err_csr;

	ret = reset_control_assert(sdev->csr_rst) ?:
	      reset_control_assert(sdev->app_rst) ?:
	      reset_control_deassert(sdev->csr_rst) ?:
	      reset_control_deassert(sdev->app_rst);
	if (ret)
		goto err_app;
	return 0;

err_app:
	clk_disable_unprepare(sdev->app_clk);
err_csr:
	clk_disable_unprepare(sdev->csr_clk);
	return ret;
}

static void sfc_power_off(struct sfc_dev *sdev)
{
	reset_control_assert(sdev->app_rst);
	reset_control_assert(sdev->csr_rst);
	clk_disable_unprepare(sdev->app_clk);
	clk_disable_unprepare(sdev->csr_clk);
}

/* debugfs */

static int sfc_status_show(struct seq_file *s, void *unused)
{
	struct sfc_dev *sdev = s->private;
	unsigned int i, queued = 0;
	struct sfc_req *r;

	spin_lock_bh(&sdev->lock);
	for (i = 0; i < SFC_NUM_CH; i++)
		list_for_each_entry(r, &sdev->chan[i].queue, node)
			queued++;
	seq_printf(s, "inflight %u waiting %u submitted %lu completed %lu queued %lu resets %lu (bus busy %lu, stuck %lu) sent again %lu refused %lu\n",
		   sdev->inflight, queued, sdev->submitted,
		   sdev->completed, sdev->queued, sdev->resets,
		   sdev->reset_busy, sdev->reset_stuck, sdev->replayed, sdev->refused);
#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
	seq_printf(s, "tx buffers over %u bytes %lu\n", SFC_TX_MAX, sdev->tx_big);
#endif
	if (sdev->resetting) {
		/* the registers must not be touched while the engine is in reset */
		seq_puts(s, "resetting\n");
		goto out;
	}
	seq_printf(s, "sysbus %08x dma debug %08x %08x %08x %08x\n",
		   sfc_read(sdev, SFC_SYSBUS_MODE),
		   sfc_read(sdev, SFC_DMA_DEBUG_STATUS(0)),
		   sfc_read(sdev, SFC_DMA_DEBUG_STATUS(1)),
		   sfc_read(sdev, SFC_DMA_DEBUG_STATUS(2)),
		   sfc_read(sdev, SFC_DMA_DEBUG_STATUS(3)));
	for (i = 0; i < SFC_NUM_CH; i++) {
		struct sfc_chan *ch = &sdev->chan[i];
		u32 cur_tx = sfc_read(sdev, SFC_CH_CUR_TX(i)) - ch->tx_dma;
		u32 cur_rx = sfc_read(sdev, SFC_CH_CUR_RX(i)) - ch->rx_dma;

		seq_printf(s, "ch%u: tx head %u used %u hw %u | rx head %u tail %u used %u hw %u | status %08x int_en %08x\n",
			   i, ch->tx_head, ch->tx_used,
			   cur_tx / (u32)sizeof(struct sfc_desc),
			   ch->rx_head, ch->rx_tail, ch->rx_used,
			   cur_rx / (u32)sizeof(struct sfc_desc),
			   sfc_read(sdev, SFC_CH_STATUS(i)),
			   sfc_read(sdev, SFC_CH_INT_EN(i)));
		seq_printf(s, "  debug %08x tx buf %08x rx buf %08x | completed %lu fbe %lu wb_bad %lu missed %lu\n",
			   sfc_read(sdev, SFC_CH_DEBUG_STATUS(i)),
			   sfc_read(sdev, SFC_CH_CUR_TX_BUF(i)),
			   sfc_read(sdev, SFC_CH_CUR_RX_BUF(i)),
			   ch->completed, ch->fbe, ch->wb_bad, ch->missed);
		if (ch->rx_used) {
			struct sfc_desc *d = &ch->rx[ch->rx_tail];

			seq_printf(s, "  oldest rx[%u] %08x %08x %08x %08x\n",
				   ch->rx_tail, le32_to_cpu(d->des0),
				   le32_to_cpu(d->des1), le32_to_cpu(d->des2),
				   le32_to_cpu(d->des3));
		}
	}
out:
	spin_unlock_bh(&sdev->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(sfc_status);

/*
 * DMA bus settings: one outstanding read and write, bursts of 4 or 8 beats
 * as in the vendor driver, plus undefined-length bursts. More outstanding
 * writes lose writebacks and stall the channels; more reads return wrong
 * hashes with no error and stall, and with 3 or more can reset the board.
 * Undefined-length bursts ran 10 hours of the stress test clean (1.07
 * billion requests) and make AES up to 11% faster at some sizes from 256
 * to 1420 bytes, CTR of 128 bytes 6 to 8% slower. Longer bursts make no
 * difference ("DMA bus" in sf21-crypto-engine.md).
 */
#define SFC_SYSBUS_DEFAULT	(FIELD_PREP_CONST(SFC_WR_OSR_LMT, 1) | \
				 FIELD_PREP_CONST(SFC_RD_OSR_LMT, 1) | \
				 SFC_BLEN8 | SFC_BLEN4 | SFC_UNDEF)
#define SFC_SYSBUS_MASK		(SFC_WR_OSR_LMT | SFC_RD_OSR_LMT | SFC_AAL | \
				 SFC_BLEN | SFC_UNDEF)

#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
static unsigned int sfc_sysbus_param = SFC_SYSBUS_DEFAULT;
module_param_named(sysbus_mode, sfc_sysbus_param, uint, 0444);
MODULE_PARM_DESC(sysbus_mode, "DMA SYSBUS_MODE register value (some values corrupt data)");
#else
#define sfc_sysbus_param	SFC_SYSBUS_DEFAULT
#endif

/* Debugging: change the DMA bus settings while the engine is idle */
static int sfc_sysbus_get(void *data, u64 *val)
{
	struct sfc_dev *sdev = data;

	*val = sdev->sysbus_mode;
	return 0;
}

static int sfc_sysbus_set(void *data, u64 val)
{
	struct sfc_dev *sdev = data;
	int ret = 0;

	if (val & ~(u64)SFC_SYSBUS_MASK)
		return -EINVAL;

	spin_lock_bh(&sdev->lock);
	/* a reset in progress has set inflight to 0 with the engine in reset */
	if (sdev->resetting || sdev->inflight || sfc_waiting(sdev)) {
		ret = -EBUSY;
	} else {
		sdev->sysbus_mode = val;
		sfc_write(sdev, SFC_SYSBUS_MODE, val);
	}
	spin_unlock_bh(&sdev->lock);
	return ret;
}

DEFINE_DEBUGFS_ATTRIBUTE(sfc_sysbus_fops, sfc_sysbus_get, sfc_sysbus_set, "0x%08llx\n");

/*
 * Debugging: reset the engine now, failing the requests in flight as after
 * a fault, to test the reset path under load
 */
static int sfc_reset_set(void *data, u64 val)
{
	struct sfc_dev *sdev = data;

	WRITE_ONCE(sdev->chan[0].fatal, SFC_FATAL_FORCED);
	schedule_work(&sdev->reset_work);
	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(sfc_reset_fops, NULL, sfc_reset_set, "%llu\n");

/* Platform driver */

static int sfc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sfc_dev *sdev;
	unsigned int i;
	int ret;

	if (sfc_dev)
		return -EBUSY;

	sdev = devm_kzalloc(dev, sizeof(*sdev), GFP_KERNEL);
	if (!sdev)
		return -ENOMEM;
	sdev->dev = dev;
	spin_lock_init(&sdev->lock);
	for (i = 0; i < SFC_NUM_CH; i++)
		INIT_LIST_HEAD(&sdev->chan[i].queue);
	INIT_WORK(&sdev->reset_work, sfc_reset_work);
	sdev->sysbus_mode = sfc_sysbus_param & SFC_SYSBUS_MASK;
	platform_set_drvdata(pdev, sdev);
#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
	sfc_rx_max = clamp(ALIGN_DOWN(sfc_rx_max, SFC_RX_ALIGN), SFC_RX_ALIGN,
			   ALIGN_DOWN(U16_MAX, SFC_RX_ALIGN));
	sfc_tx_max = clamp(sfc_tx_max, 1U, FIELD_MAX(SFC_TDES2_B1L));
#endif

	sdev->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(sdev->base))
		return PTR_ERR(sdev->base);

	/* descriptors hold 32-bit buffer addresses */
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	/* the descriptor writers split buffers of any length */
	dma_set_max_seg_size(dev, UINT_MAX);

	sdev->csr_clk = devm_clk_get(dev, "csr");
	if (IS_ERR(sdev->csr_clk))
		return PTR_ERR(sdev->csr_clk);
	sdev->app_clk = devm_clk_get(dev, "app");
	if (IS_ERR(sdev->app_clk))
		return PTR_ERR(sdev->app_clk);
	sdev->csr_rst = devm_reset_control_get_exclusive(dev, "csr");
	if (IS_ERR(sdev->csr_rst))
		return PTR_ERR(sdev->csr_rst);
	sdev->app_rst = devm_reset_control_get_exclusive(dev, "app");
	if (IS_ERR(sdev->app_rst))
		return PTR_ERR(sdev->app_rst);

	for (i = 0; i < SFC_NUM_CH; i++) {
		struct sfc_chan *ch = &sdev->chan[i];
		char name[] = "rx0";

		name[2] += i;
		ch->sdev = sdev;
		ch->id = i;
		ch->irq = platform_get_irq_byname(pdev, name);
		if (ch->irq < 0)
			return ch->irq;
		tasklet_setup(&ch->done_task, sfc_done_task);
	}

	ret = sfc_init_rings(sdev);
	if (ret)
		return ret;

	sdev->zero_dma = dma_map_page(dev, ZERO_PAGE(0), 0, PAGE_SIZE, DMA_TO_DEVICE);
	if (dma_mapping_error(dev, sdev->zero_dma))
		return -ENOMEM;

	ret = sfc_power_on(sdev);
	if (ret)
		goto err_unmap;
	sfc_hw_init(sdev);

	/*
	 * Request the interrupts only now: the handler reads a channel
	 * register, which hangs the bus while the block is in reset or
	 * unclocked, and an interrupt may still be pending from before the
	 * driver was last unbound.
	 */
	for (i = 0; i < SFC_NUM_CH; i++) {
		ret = request_irq(sdev->chan[i].irq, sfc_irq, 0, dev_name(dev),
				  &sdev->chan[i]);
		if (ret)
			goto err_irq;
	}
	sfc_hw_start(sdev);
	timer_setup(&sdev->watchdog, sfc_watchdog, 0);
	sdev->wd_slow = true;
	mod_timer(&sdev->watchdog, jiffies + HZ);

	sfc_dev = sdev;
	ret = sfc_aes_register();
	if (ret)
		goto err_aes;
	ret = sfc_hash_register();
	if (ret)
		goto err_hash;

	sdev->debugfs = debugfs_create_dir("sf21-crypto", NULL);
	debugfs_create_file("status", 0400, sdev->debugfs, sdev, &sfc_status_fops);
	if (IS_ENABLED(CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG)) {
		debugfs_create_file_unsafe("sysbus_mode", 0600, sdev->debugfs,
					   sdev, &sfc_sysbus_fops);
		debugfs_create_file_unsafe("reset", 0200, sdev->debugfs,
					   sdev, &sfc_reset_fops);
	}
	return 0;

err_hash:
	sfc_aes_unregister();
err_aes:
	sfc_dev = NULL;
	disable_work_sync(&sdev->reset_work);
	timer_delete_sync(&sdev->watchdog);
	sfc_hw_stop(sdev);
	i = SFC_NUM_CH;
err_irq:
	while (i--)
		free_irq(sdev->chan[i].irq, &sdev->chan[i]);
	for (i = 0; i < SFC_NUM_CH; i++)
		tasklet_kill(&sdev->chan[i].done_task);
	sfc_power_off(sdev);
err_unmap:
	dma_unmap_page(dev, sdev->zero_dma, PAGE_SIZE, DMA_TO_DEVICE);
	return ret;
}

static void sfc_remove(struct platform_device *pdev)
{
	struct sfc_dev *sdev = platform_get_drvdata(pdev);
	unsigned int i;

	debugfs_remove_recursive(sdev->debugfs);
	sfc_hash_unregister();
	sfc_aes_unregister();
	sfc_dev = NULL;

	/* the reset work re-arms the watchdog, which may queue the work */
	disable_work_sync(&sdev->reset_work);
	timer_delete_sync(&sdev->watchdog);
	sfc_hw_stop(sdev);
	for (i = 0; i < SFC_NUM_CH; i++) {
		free_irq(sdev->chan[i].irq, &sdev->chan[i]);
		tasklet_kill(&sdev->chan[i].done_task);
	}
	sfc_power_off(sdev);
	dma_unmap_page(sdev->dev, sdev->zero_dma, PAGE_SIZE, DMA_TO_DEVICE);
}

static const struct of_device_id sfc_of_match[] = {
	{ .compatible = "siflower,sf21a6826-crypto" },
	{ }
};
MODULE_DEVICE_TABLE(of, sfc_of_match);

static struct platform_driver sfc_driver = {
	.probe = sfc_probe,
	.remove = sfc_remove,
	.driver = {
		.name = "sf21-crypto",
		.of_match_table = sfc_of_match,
		/*
		 * Transforms hold the device and pin only the module, so
		 * rmmod waits for them but an unbind would not: allow none.
		 */
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(sfc_driver);

MODULE_DESCRIPTION("Siflower SF21 crypto engine driver");
MODULE_LICENSE("GPL");
