// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Free firmware for the RT3352 used as a 2.4 GHz radio behind an Ethernet
 * link. It polls and uses no interrupts. 802.11 is up to the host.
 *
 * Register names follow the RT305x Ethernet driver of OpenWrt.
 *
 * Copyright (C) 2026 Josef H.B. Schneider <git@netpage.dk>
 */
#include <stdint.h>
#include <stddef.h>
#include "proto.h"

#define ETH_DATA	1500		/* what every link can do */
#define KSEG1(p)	((void *)((uintptr_t)(p) | 0x20000000))
#define PHYS(p)		((uint32_t)(uintptr_t)(p) & 0x1fffffff)
#define REG(a)		(*(volatile uint32_t *)(0xa0000000u | (a)))

#define SYSC		0x10000000
#define FE		0x10100000
#define ESW		0x10110000
#define WMAC		0x10180000

/* names as in rt2800.h and rt2800mmio.h of the Linux rt2x00 driver */
#define INT_SOURCE_CSR	(WMAC + 0x200)
#define INT_TBTT	0x00000800
#define INT_PRE_TBTT	0x00001000
#define WLAN_TX_BASE(q)	(WMAC + 0x230 + 16 * (q))
#define WLAN_TX_CNT(q)	(WMAC + 0x234 + 16 * (q))
#define WLAN_TX_CTX(q)	(WMAC + 0x238 + 16 * (q))
#define WLAN_TX_DTX(q)	(WMAC + 0x23c + 16 * (q))
#define WLAN_RX_BASE	(WMAC + 0x290)
#define WLAN_RX_CNT	(WMAC + 0x294)
#define WLAN_RX_CRX	(WMAC + 0x298)
#define WLAN_RX_DRX	(WMAC + 0x29c)
#define DELAY_INT_CFG	(WMAC + 0x210)
#define RX_FILTER_CFG	(WMAC + 0x1400)
#define DROP_ACK	0x00000400
#define TX_STA_FIFO	(WMAC + 0x1718)
#define TXRXQ_PCNT	(WMAC + 0x438)
#define STA_VALID	0x00000001
#define STA_QUEUE(v)	(((v) >> 1) & 3)
#define STA_PID		0x0000001e
#define STA_OK		0x00000020
#define STA_AGG		0x00000040	/* sent as an A-MPDU, also if it had one frame */
#define STA_ACK		0x00000080	/* it needs an ACK */
#define STA_WHO		0x0000ff80	/* WCID and STA_ACK, as in the TXWI */
#define STA_UNKNOWN(q)	((q) << 1)	/* no result, see T_STATUS */
#define STA_DEPTH	16		/* what TX_STA_FIFO can hold */
#define TXWI_SIZE	16
#define TXWI_AMPDU	0x00000010
#define RXWI_SIZE	16
#define TXD_LAST_SEC1	0x00004000
#define TXD_BURST	0x00008000
#define TXD_WIV		0x01000000
#define TXD_QSEL_EDCA	0x04000000
#define RXD_TO_ME	0x00000010
#define RXD_CRC_ERROR	0x00000100
#define RXD_L2PAD	0x00004000
#define FC_QOS		0x88
#define FC_BAR		0x84
#define FC_BA		0x94
#define BA_SIZE		28

#define GDMA1_FWD_CFG	(FE + 0x20)
#define GDM1_JUMBO	(2u << 28 | 1u << 19)	/* up to 2 KB */
#define PDMA_GLO_CFG	(FE + 0x100)
#define PDMA_RST_CFG	(FE + 0x104)
#define TX_BASE_PTR0	(FE + 0x110)
#define TX_MAX_CNT0	(FE + 0x114)
#define TX_CTX_IDX0	(FE + 0x118)
#define RX_BASE_PTR0	(FE + 0x130)
#define RX_MAX_CNT0	(FE + 0x134)
#define RX_CALC_IDX0	(FE + 0x138)

#define GLO_TX_EN	(1u << 0)
#define GLO_TX_BUSY	(1u << 1)
#define GLO_RX_EN	(1u << 2)
#define GLO_RX_BUSY	(1u << 3)
#define GLO_BURST8	(1u << 4)
#define GLO_WB_DONE	(1u << 6)
#define DMA_DONE	(1u << 31)
#define DMA_LS0		(1u << 30)

/* us, see take_result() */
#define ACK_US		50u		/* from a result to the block ack in memory; seen: 20 */

#ifdef AIRTIME_PERCENT
#if AIRTIME_PERCENT < 1 || AIRTIME_PERCENT > 99
#error "AIRTIME_PERCENT must be between 1 and 99"
#endif
/* See limit_airtime(). Account in counter ticks weighted by percentage. */
#define MAC_STATUS_CFG	(WMAC + 0x1200)
#define MAC_TX_BUSY	0x00000001
#define SAMPLE_US	40u
#define AIR_BURST	(150000LL * US * (100 - AIRTIME_PERCENT))
#define AIR_WAIT	(100000LL * US * AIRTIME_PERCENT)
#define SLOW_AHEAD	3		/* includes frames already fetched */
#define CALM_US		300000u		/* slow_tx ends after this long without a backlog, */
#define CALM_LOSS	3		/* time with one counts this many times against it */
#endif

/* us, see radio_sync() */
#define PROOF_US	100000u		/* the results of a ring may be unproven this long */
#define SETTLE_US	2000u		/* with an empty radio: no result can come any more */
#define OLD_US		1000000u	/* no result for a ring; one frame can take 527 ms */
#define PAUSE_US	1500000u	/* the longest pause; the host gives up after 2 s */
#define STUCK_US	700000u		/* the same if there is no result at all */
#define PAUSE_GAP_US	20000u		/* until the next one, at least */
#define PAUSE_RETRY_US	5000000u	/* the same if the radio did not get empty */

#define NRX		128		/* Ethernet */
#define NTX		256
#define WNTX		128		/* radio, per queue; the host uses up to 126 */
#define WNRX		128
/* so many frames can wait for the radio to fetch them, see radio_kick() */
#define AHEAD		16
#define AHEAD_RETRY	2		/* after a pause that was too short */
#define EBUFS		(NRX + 4 * WNTX + 8)
#define WBUFS		(WNRX + NTX)
#define EBUFSZ		2112
#define START_OFFSET	2048		/* in the buffer, see host_tx_short() */
#define WBUFSZ		4128		/* the longest frame (4095), RXWI and pad */
#define TXBSZ		1536
#define NONE		0xffff

struct desc { volatile uint32_t w1, w2, w3, w4; };

/*
 * DMA memory. It is not part of .bss, never cleared and only ever used
 * through its uncached alias.
 */
#define DMAMEM __attribute__((section(".dma"), aligned(32)))
static struct desc rxr_[NRX] DMAMEM;
static struct desc txr_[NTX] DMAMEM;
static struct desc wtx_[4][WNTX] DMAMEM;
static struct desc wrx_[WNRX] DMAMEM;
static uint8_t ebuf_[EBUFS][EBUFSZ] DMAMEM;
static uint8_t wbuf_[WBUFS][WBUFSZ] DMAMEM;
static uint8_t txb_[NTX][TXBSZ] DMAMEM;
#define rxr ((struct desc *)KSEG1(rxr_))
#define txr ((struct desc *)KSEG1(txr_))
#define WTX(q) ((struct desc *)KSEG1(wtx_[q]))
#define wrx ((struct desc *)KSEG1(wrx_))
#define EBUF(i) ((uint8_t *)KSEG1(ebuf_[i]))
#define WBUF(i) ((uint8_t *)KSEG1(wbuf_[i]))
#define TXB(i) ((uint8_t *)KSEG1(txb_[i]))

/* which buffer each descriptor holds, and the free ones */
static uint16_t rx_buf[NRX], tx_buf[NTX], wrx_buf[WNRX];
static uint16_t efree[EBUFS], wfree[WBUFS];
static unsigned int nefree, nwfree, txc;

static struct txring {
	unsigned int put, get;
	unsigned int sent;		/* the radio may go up to here */
	uint16_t buf[WNTX];
	uint16_t part;			/* waiting for its TX_SECOND */
	uint16_t part_len, part_total;
	uint32_t part_id;		/* seq << 16, FRAME_LATE */
	uint16_t last;			/* the newest frame of the host */
	uint32_t seen;			/* bit n: last - n was here, 0: none yet */
} ring[4];
static unsigned int wrxi;
static unsigned int scanned;		/* scan_acks() did this many, from wrxi on */
static uint32_t running;		/* FW_CTRL, 0: rings are off */

enum {
	S_TX, S_RX, S_TXDROP, S_RXDROP, S_RXBAD, S_PARTIAL, S_STATUS, S_MAXLOOP, S_STAFULL,
	S_RXSHORT, S_STALOST, S_STALATE,
	/*
	 * results that did not fit, rings that had none for OLD_US, pauses, longest pause
	 * (like S_MAXLOOP, see US), rings that were held for a proof, results
	 * that contradict the block acks
	 */
	S_NOMATCH, S_OLD, S_PAUSE, S_PAUSEMAX, S_PROOF, S_MISFIT, S_NUM
};
static uint32_t stats[S_NUM];

/* starts of frames that the host will not send again, see T_TX_SHORT */
static struct {
	uint32_t w[TX_START_MAX / 4];
	uint16_t seq;
	uint16_t valid;
} start[4][TX_SLOTS];

/* the start of the last T_RX, see rx_same_start() */
static struct {
	uint32_t w[RX_START / 4 + 1], info;
	unsigned int uses;		/* left, then the host gets a new one */
} rx_start;

/*
 * The frames that the host waits for, in their order: seq << 16, and below what
 * TX_STA_FIFO will say about them (STA_WHO and STA_PID) and these flags.
 */
#define FRAME_DONE	0x01		/* sta is its result */
#define FRAME_LATE	0x20		/* the host does not wait for it any more */
#define FRAME_ACKED	0x40		/* in a block ack */
#define SN_AMPDU	0x1000		/* it may be sent in an A-MPDU */
static struct {
	uint32_t frame[256];
	uint32_t sta[256];		/* until FRAME_DONE: sequence number, SN_AMPDU */
	uint8_t put, get;
	unsigned int open;		/* how many of these without FRAME_DONE */
	uint32_t since;			/* the last result, or proof */
	uint32_t proof;			/* all frames in the radio had their result */
} expect[4];

#ifdef AIRTIME_PERCENT
static uint32_t last_sample;
static int64_t debt;
static int slow_tx;
static uint32_t calm;			/* ticks with slow_tx, but without a need for it */
#endif

/* see take_result() and radio_sync() */
#define MISSING(q)	(0x01u << (q))	/* some results may have got lost */
#define STRAY(q)	(0x10u << (q))	/* there was one that belongs to no frame */
static uint32_t doubt;
static uint32_t uncertain;		/* rings with an unmatched block ack */
static uint32_t held;			/* rings whose new frames have to wait */
static int paused;			/* all of them, until the radio is empty */
static int failed;			/* the last pause was too short for that */
static uint32_t pause_since, pause_end, pause_wait;
static uint32_t sta_time;		/* of the last value from TX_STA_FIFO */

/* for the next T_STATUS */
static struct {
	uint32_t sta, seq;
} result[MAX_STATUS];
static unsigned int nresult;
static uint32_t ints, no_start, dirty_since;
static int dirty;

/* rt2x00 wants block acks only as the answer to its own requests, or all */
static uint32_t bar_time;
static int bar;
/* since when the radio has had nothing to send */
static uint32_t idle_since;
static int idle;

static unsigned int rxi, txi;
static uint32_t snap[HELLO_REGS], ram_end;
static uint8_t host[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static uint8_t self[6] = { 0x02, 0x0c, 0x43, 0x33, 0x52, 0x01 };
static int attached;
static uint32_t reply[366];
static uint16_t reply_seq, reply_len, reply_done, reply_st;
static int have_reply;

/* gcc may emit calls to these */
void *memset(void *d, int c, size_t n)
{
	volatile uint8_t *p = d;

	while (n--)
		*p++ = c;
	return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
	volatile uint8_t *p = d;
	const uint8_t *q = s;

	while (n--)
		*p++ = *q++;
	return d;
}

static inline uint32_t count(void)
{
	uint32_t v;

	asm volatile("mfc0 %0, $9" : "=r"(v));
	return v;
}

/* Count runs at half the CPU clock (384 or 400 MHz): 200 ticks per us */
#define US	200u

static uint32_t get32(const uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t get16(const uint8_t *p) { return p[0] | p[1] << 8; }

static void eth_init(void)
{
	uint32_t t;
	int i;

	for (nefree = 0; nefree < EBUFS; nefree++)
		efree[nefree] = nefree;
	for (nwfree = 0; nwfree < WBUFS; nwfree++)
		wfree[nwfree] = nwfree;
	/* the ROM's rings live in memory that now belongs to us */
	REG(PDMA_GLO_CFG) &= ~(GLO_TX_EN | GLO_RX_EN);
	t = count();
	while ((REG(PDMA_GLO_CFG) & (GLO_TX_BUSY | GLO_RX_BUSY)) &&
	       count() - t < 20000 * US)
		;
	for (i = 0; i < NRX; i++) {
		rx_buf[i] = efree[--nefree];
		rxr[i].w1 = PHYS(ebuf_[rx_buf[i]]);
		rxr[i].w2 = DMA_LS0;
		rxr[i].w3 = 0;
		rxr[i].w4 = 0;
	}
	for (i = 0; i < NTX; i++) {
		tx_buf[i] = NONE;
		txr[i].w1 = 0;
		txr[i].w2 = DMA_DONE | DMA_LS0;
		txr[i].w3 = 0;
		txr[i].w4 = 1u << 24;		/* to the switch (GDMA1) */
	}
	REG(TX_BASE_PTR0) = PHYS(txr_);
	REG(TX_MAX_CNT0) = NTX;
	REG(TX_CTX_IDX0) = 0;
	REG(RX_BASE_PTR0) = PHYS(rxr_);
	REG(RX_MAX_CNT0) = NRX;
	REG(PDMA_RST_CFG) = 1u << 16 | 1;
	REG(RX_CALC_IDX0) = NRX - 1;
	rxi = txi = txc = 0;
	/* the ROM leaves all frames on "drop" (7); 0 is the CPU */
	REG(GDMA1_FWD_CFG) = (REG(GDMA1_FWD_CFG) & 0x0fff0000) | GDM1_JUMBO;
	REG(PDMA_GLO_CFG) = GLO_TX_EN | GLO_RX_EN | GLO_BURST8 | GLO_WB_DONE;
}

static void tx_reclaim(void)
{
	while (txc != txi && (txr[txc].w2 & DMA_DONE)) {
		if (tx_buf[txc] != NONE) {
			wfree[nwfree++] = tx_buf[txc];
			tx_buf[txc] = NONE;
		}
		txc = (txc + 1) % NTX;
	}
}

static unsigned int tx_room(void)
{
	return (txc - txi - 1) % NTX;
}

/* returns the buffer for the payload or NULL if the ring stays full */
static uint8_t *tx_begin(void)
{
	uint32_t t = count();

	for (;;) {
		tx_reclaim();
		if (tx_room())
			return TXB(txi) + 14 + INIC_HDR;
		if (count() - t > 10000 * US)
			return NULL;
	}
}

/* the first 24 bytes as words: the memory is uncached, bytes are slow */
static uint32_t hdr_w[4];

static void set_peer(void)
{
	hdr_w[0] = host[0] | host[1] << 8 | host[2] << 16 | (uint32_t)host[3] << 24;
	hdr_w[1] = host[4] | host[5] << 8 | self[0] << 16 | (uint32_t)self[1] << 24;
	hdr_w[2] = self[2] | self[3] << 8 | self[4] << 16 | (uint32_t)self[5] << 24;
	hdr_w[3] = INIC_ETHERTYPE >> 8 | (INIC_ETHERTYPE & 0xff) << 8 | INIC_VERSION << 16;
}

/* is this packet for the address that the first request was sent to? */
static int for_us(const uint8_t *p)
{
	const volatile uint32_t *w = (const volatile uint32_t *)p;

	return w[0] == (hdr_w[1] >> 16 | hdr_w[2] << 16) &&
	       (w[1] & 0xffff) == hdr_w[2] >> 16;
}

static void tx_push(uint32_t w2, uint32_t data)
{
	txr[txi].w1 = PHYS(txb_[txi]);
	txr[txi].w3 = data;
	txr[txi].w4 = 1u << 24;
	txr[txi].w2 = w2;
	asm volatile("sync");
	txi = (txi + 1) % NTX;
	REG(TX_CTX_IDX0) = txi;
}

static void tx_header(uint8_t type, uint16_t seq, uint16_t len, uint16_t a, uint16_t b)
{
	volatile uint32_t *p = (volatile uint32_t *)TXB(txi);

	p[0] = hdr_w[0];
	p[1] = hdr_w[1];
	p[2] = hdr_w[2];
	p[3] = hdr_w[3] | (uint32_t)type << 24;
	p[4] = seq | (uint32_t)len << 16;
	p[5] = a | (uint32_t)b << 16;
}

static void tx_send(uint8_t type, uint16_t seq, uint16_t len, uint16_t a, uint16_t b)
{
	uint8_t *p = TXB(txi);
	uint32_t n = 14 + INIC_HDR + len;

	tx_header(type, seq, len, a, b);
	while (n < 60)
		p[n++] = 0;
	tx_push(DMA_LS0 | n << 16, 0);
}

static void copy_words(uint8_t *d, const uint32_t *s, unsigned int n)
{
	volatile uint32_t *q = (volatile uint32_t *)d;

	while (n--)
		*q++ = *s++;
}

static void hello(uint16_t seq)
{
	uint8_t *p = tx_begin();

	if (!p)
		return;
	copy_words(p, snap, HELLO_REGS);
	tx_send(T_HELLO, seq, HELLO_REGS * 4, 0, 0);
}

static void dma_reset(void)
{
	unsigned int i, q;

	for (q = 0; q < 4; q++) {
		struct txring *r = &ring[q];

		while (r->get != r->put) {
			efree[nefree++] = r->buf[r->get];
			r->get = (r->get + 1) % WNTX;
		}
		if (r->part != NONE)
			efree[nefree++] = r->part;
		r->part = NONE;
		r->put = r->get = r->sent = 0;
		r->seen = 0;
		expect[q].put = expect[q].get = 0;
		expect[q].open = 0;
		expect[q].since = expect[q].proof = count();
		for (i = 0; i < TX_SLOTS; i++)
			start[q][i].valid = 0;
	}
	for (i = 0; i < WNRX; i++)
		if (wrx_buf[i] != NONE) {
			wfree[nwfree++] = wrx_buf[i];
			wrx_buf[i] = NONE;
		}
	nresult = 0;
	ints = no_start = 0;
	dirty = 0;
	idle = 0;
#ifdef AIRTIME_PERCENT
	last_sample = count();
	debt = 0;
	slow_tx = 0;
#endif
	doubt = uncertain = held = pause_wait = 0;
	paused = failed = 0;
	bar = 0;
	rx_start.uses = 0;		/* the host has forgotten it as well */
}

/* The host has made sure that the DMA engine is off, except if the rings go on. */
static void radio_ctrl(uint32_t ctrl)
{
	unsigned int i, q;

	if (running && ctrl & FW_RUN) {
		running = ctrl;			/* only FW_LARGE, see radio_rx() */
		return;
	}
	running = 0;
	dma_reset();
	if (!(ctrl & FW_RUN))
		return;
	for (q = 0; q < 6; q++) {
		if (q < 4)
			for (i = 0; i < WNTX; i++) {
				WTX(q)[i].w1 = 0;
				WTX(q)[i].w2 = DMA_DONE;
				WTX(q)[i].w3 = 0;
				WTX(q)[i].w4 = 0;
			}
		REG(WLAN_TX_BASE(q)) = q < 4 ? PHYS(wtx_[q]) : 0;
		REG(WLAN_TX_CNT(q)) = q < 4 ? WNTX : 0;
		REG(WLAN_TX_CTX(q)) = 0;
		REG(WLAN_TX_DTX(q)) = 0;
	}
	for (i = 0; i < WNRX; i++) {
		if (!nwfree)		/* still on their way to the host */
			tx_reclaim();
		if (!nwfree)
			break;
		wrx_buf[i] = wfree[--nwfree];
		wrx[i].w1 = PHYS(wbuf_[wrx_buf[i]]);
		wrx[i].w2 = 0;
		wrx[i].w3 = 0;
		wrx[i].w4 = 0;
	}
	REG(WLAN_RX_BASE) = PHYS(wrx_);
	REG(WLAN_RX_CNT) = WNRX;
	REG(WLAN_RX_CRX) = WNRX - 1;
	REG(WLAN_RX_DRX) = 0;
	REG(DELAY_INT_CFG) = 0;
	wrxi = scanned = 0;
	running = i == WNRX ? ctrl : 0;
}

static uint32_t reg_read(uint32_t a)
{
	if (a == FW_CTRL)
		return running;
	if (a >= FW_STATS)
		return a < FW_STATS + sizeof(stats) ? stats[(a - FW_STATS) / 4] : 0;
	return REG(a);
}

static void reg_write(uint32_t a, uint32_t v)
{
	if (a == FW_CTRL)
		radio_ctrl(v);
	else if (a < 0x1f000000)
		REG(a) = v;
	else if (a >= FW_STATS && a < FW_STATS + sizeof(stats))
		stats[(a - FW_STATS) / 4] = v;
}

static int addr_ok(uint32_t a)
{
	a &= ~OP_MASK;
	return a < ram_end || (a >= FW_CTRL && a < FW_CTRL + 0x100) ||
	       (a >= 0x10000000 && a < 0x10200000) ||
	       (a >= 0x1fc00000 && a < 0x20000000);
}

static void do_ops(const uint8_t *p, uint16_t seq, unsigned int len, unsigned int n,
		   uint16_t flags)
{
	unsigned int i, st = ST_OK;
	uint8_t *q;

	if (have_reply && seq == reply_seq && !(flags & OPS_FRESH))
		goto send;		/* our answer was lost: never run twice */
	for (i = 0; i < n && i < sizeof(reply) / 4; i++) {
		uint32_t a, v, m, us, t, r = 0;

		if (len < 8) {
			st = ST_SHORT;
			break;
		}
		a = get32(p);
		v = get32(p + 4);
		p += 8;
		len -= 8;
		if (!addr_ok(a)) {
			st = ST_BADADDR;
			break;
		}
		switch (a & OP_MASK) {
		case OP_READ:
			r = reg_read(a & ~OP_MASK);
			break;
		case OP_WRITE:
			reg_write(a & ~OP_MASK, v);
			break;
		case OP_POLL:
			if (len < 8) {
				st = ST_SHORT;
				goto out;
			}
			m = get32(p);
			us = get32(p + 4);
			p += 8;
			len -= 8;
			if (us > 200000)
				us = 200000;
			t = count();
			while (((r = REG(a & ~OP_MASK)) & m) != v)
				if (count() - t > us * US) {
					st = ST_TIMEOUT;
					break;
				}
			break;
		default:
			st = ST_BADADDR;
			goto out;
		}
		reply[i] = r;
		if (st != ST_OK) {
			i++;
			break;
		}
	}
out:
	asm volatile("sync");
	have_reply = 1;
	reply_seq = seq;
	reply_done = i;
	reply_len = i * 4;
	reply_st = st;
send:
	q = tx_begin();
	if (!q)
		return;
	copy_words(q, reply, reply_done);
	tx_send(T_OPS_REPLY, seq, reply_len, reply_done, reply_st);
}

static void mark_dirty(void)
{
	if (!dirty) {
		dirty = 1;
		dirty_since = count();
	}
}

static int tx_full(unsigned int q)
{
	return (ring[q].put + 1) % WNTX == ring[q].get ||
	       (uint8_t)(expect[q].put + 1) == expect[q].get;
}

/*
 * The host gets a result for this frame too, when it is its turn. id is
 * seq << 16 with FRAME_LATE if the host has given it up.
 */
static void tx_drop(unsigned int q, uint32_t id)
{
	stats[S_TXDROP]++;
	if (!(id & FRAME_LATE) && (uint8_t)(expect[q].put + 1) != expect[q].get) {
		expect[q].sta[expect[q].put] = STA_UNKNOWN(q);
		expect[q].frame[expect[q].put++] = FRAME_DONE | id;
	}
}

/* the second part of a frame got lost */
static void tx_drop_part(unsigned int q)
{
	struct txring *r = &ring[q];

	if (r->part == NONE)
		return;
	efree[nefree++] = r->part;
	r->part = NONE;
	stats[S_PARTIAL]++;
	tx_drop(q, r->part_id);
}

/*
 * Results have to be in the order of seq, and only one for each. The link can
 * change the order of the packets. The host gives a frame up when a later one
 * has a result, so send a late one, but do not report it. Returns FRAME_LATE for
 * such a frame, 0 for one that is newer than all others, and -1 if it was here
 * before, or if that is not known any more.
 */
static int tx_order(struct txring *r, uint16_t seq)
{
	unsigned int newer = (uint16_t)(seq - r->last), older = (uint16_t)(r->last - seq);

	/* newer, or so far behind that the host must have started again */
	if (!r->seen || older >= 1024) {
		r->seen = r->seen && newer < 32 ? r->seen << newer | 1 : 1;
		r->last = seq;
		return 0;
	}
	if (older >= 32 || r->seen & 1u << older)
		return -1;
	r->seen |= 1u << older;
	return FRAME_LATE;
}

/* how many frames without a result the radio has or had */
static unsigned int tx_open(unsigned int q)
{
	return expect[q].open - (ring[q].put - ring[q].sent) % WNTX;
}

/*
 * Tell the radio about new frames, but only about a few more than it has fetched
 * already. There is no way to take them back, and with a slow station a pause
 * would have to wait too long for all of them.
 */
static void radio_kick(unsigned int q)
{
	struct txring *r = &ring[q];
	unsigned int n = (r->put - r->sent) % WNTX, ahead = (r->sent - r->get) % WNTX;
	unsigned int max = failed ? AHEAD_RETRY : AHEAD;

	if (!n || ahead >= max || held & 1u << q)
		return;
	if (n > max - ahead)
		n = max - ahead;
#ifdef AIRTIME_PERCENT
	if (slow_tx) {
		unsigned int open = tx_open(q);

		if (open >= SLOW_AHEAD)
			return;
		if (n > SLOW_AHEAD - open)
			n = SLOW_AHEAD - open;
	}
#endif
	r->sent = (r->sent + n) % WNTX;
	asm volatile("sync");
	REG(WLAN_TX_CTX(q)) = r->sent;
}

/* hands a complete frame to the radio; takes over the buffer */
static void radio_tx(unsigned int q, uint16_t buf, uint32_t p0, unsigned int len0,
		     uint32_t p1, unsigned int len1, uint16_t a, uint32_t id)
{
	struct txring *r = &ring[q];
	struct desc *d = &WTX(q)[r->put];
	uint32_t w1 = REG(p0 + 4);		/* of the TXWI */

	expect[q].sta[expect[q].put] = REG(p0 + TXWI_SIZE + 20) >> 20 |
				       (REG(p0) & TXWI_AMPDU ? SN_AMPDU : 0);
	/* the fields as in TX_STA_FIFO */
	expect[q].frame[expect[q].put++] = id | (w1 & 0xff00) | (w1 & 1) << 7 | w1 >> 28 << 1;
	expect[q].open++;
	d->w1 = p0;
	d->w3 = p1;
	d->w4 = TXD_QSEL_EDCA | (a & TX_WIV ? TXD_WIV : 0);
	d->w2 = len0 << 16 | len1 |
		(a & TX_MORE_FRAG ? 0 : TXD_LAST_SEC1) |
		(a & TX_BURST ? TXD_BURST : 0);
	r->buf[r->put] = buf;
	r->put = (r->put + 1) % WNTX;
	stats[S_TX]++;
	radio_kick(q);
}

static void radio_tx_full(unsigned int q, uint16_t buf, unsigned int total, uint16_t a,
			  uint32_t id)
{
	uint32_t p = PHYS(ebuf_[buf]) + 14 + INIC_HDR;

	radio_tx(q, buf, p, TXWI_SIZE, p + TXWI_SIZE, total - TXWI_SIZE, a, id);
}

/* The packet has the payload at offset 32, the start goes behind it. */
static int host_tx_short(uint16_t buf, uint8_t *p, unsigned int len)
{
	uint32_t w4 = *(volatile uint32_t *)(p + 16), w5 = *(volatile uint32_t *)(p + 20);
	unsigned int a = w5 & 0xffff, q = a & TX_RING, n = TX_START(a), i;
	unsigned int s = (a >> TX_SLOT_SHIFT) % TX_SLOTS;
	volatile uint32_t *d = (volatile uint32_t *)(p + START_OFFSET);
	int known = start[q][s].valid && start[q][s].seq == w5 >> 16, late;
	uint32_t id;

	if (!running)
		return 0;
	late = tx_order(&ring[q], w4);
	if (late < 0) {
		stats[S_TXDROP]++;
		return 0;
	}
	id = w4 << 16 | late;
	if (!late)
		tx_drop_part(q);
	if (!known && !late) {
		no_start |= 1u << (q * TX_SLOTS + s);
		mark_dirty();
	}
	if (!known || len <= TX_SHORT || len > START_OFFSET - 24 || n > TX_START_MAX ||
	    tx_full(q)) {
		tx_drop(q, id);
		return 0;
	}
	for (i = 0; i < n / 4; i++)
		d[i] = start[q][s].w[i];
	d[1] = *(volatile uint32_t *)(p + 24);
	/* sequence control, behind the end of the third address */
	d[9] = (start[q][s].w[9] & 0xffff) | *(volatile uint32_t *)(p + 28) << 16;
	radio_tx(q, buf, PHYS(ebuf_[buf]) + START_OFFSET, n,
		 PHYS(ebuf_[buf]) + 14 + INIC_HDR + TX_SHORT, len - TX_SHORT, a, id);
	return 1;
}

/* the rest of the frame that waits for it */
static void host_tx_second(unsigned int q, uint8_t *p, unsigned int len, unsigned int total,
			   uint16_t a)
{
	struct txring *r = &ring[q];
	uint16_t first = r->part;
	volatile uint32_t *d = (volatile uint32_t *)(EBUF(first) + 24 + r->part_len);
	const volatile uint32_t *s = (volatile uint32_t *)(p + 24);
	unsigned int n;

	/* a late frame can have taken the last place */
	if (total != r->part_total || len != total - r->part_len || tx_full(q)) {
		tx_drop_part(q);
		return;
	}
	r->part = NONE;
	for (n = 0; n < len; n += 4)
		*d++ = *s++;
	radio_tx_full(q, first, total, a, r->part_id);
}

/* returns 1 if the buffer now belongs to somebody else */
static int host_tx(uint16_t buf, uint8_t *p, unsigned int len)
{
	uint32_t w4 = *(volatile uint32_t *)(p + 16), w5 = *(volatile uint32_t *)(p + 20);
	unsigned int a = w5 & 0xffff, total = w5 >> 16, q = a & TX_RING;
	uint16_t seq = w4;
	struct txring *r = &ring[q];
	uint32_t id;
	int late;

	if (!running)
		return 0;
	if (a & TX_SECOND && r->part != NONE && r->part_id >> 16 == seq) {
		host_tx_second(q, p, len, total, a);
		return 0;
	}
	late = tx_order(r, seq);
	if (late < 0) {
		stats[S_TXDROP]++;
		return 0;
	}
	id = w4 << 16 | late;
	/* The rest of an older frame got lost. A late frame says nothing about it. */
	if (!late)
		tx_drop_part(q);
	if (a & TX_SECOND || total <= TXWI_SIZE || total > TX_MAX || len > total || tx_full(q) ||
	    (len < total && (len & 3 || r->part != NONE))) {
		tx_drop(q, id);
		return 0;
	}
	if (a & TX_SAVE && len >= TX_START_MAX) {
		unsigned int s = (a >> TX_SLOT_SHIFT) % TX_SLOTS, n;

		/* not over the one of a newer frame */
		if (!late || !start[q][s].valid || (int16_t)(start[q][s].seq - seq) < 0) {
			for (n = 0; n < TX_START_MAX / 4; n++)
				start[q][s].w[n] = ((volatile uint32_t *)(p + 24))[n];
			start[q][s].seq = seq;
			start[q][s].valid = 1;
		}
	}
	if (p[24 + TXWI_SIZE] == FC_BAR) {
		bar = 1;
		bar_time = count();
	}
	if (len < total) {
		r->part = buf;
		r->part_id = id;
		r->part_len = len;
		r->part_total = total;
	} else {
		radio_tx_full(q, buf, total, a, id);
	}
	return 1;
}

static int rx_poll(void)
{
	uint8_t *p;
	uint32_t w3;
	unsigned int n, len;
	uint16_t buf;

	if (!(rxr[rxi].w2 & DMA_DONE))
		return 0;
	n = (rxr[rxi].w2 >> 16) & 0x3fff;
	buf = rx_buf[rxi];
	p = EBUF(buf);
	w3 = *(volatile uint32_t *)(p + 12);
	if (n >= 14 + INIC_HDR && n <= EBUFSZ && (w3 & 0xffffff) == (hdr_w[3] & 0xffffff) &&
	    (!attached || for_us(p))) {
		len = get16(p + 18);
		if (len > n - 14 - INIC_HDR) {
			stats[S_RXBAD]++;
		} else if (w3 >> 24 == T_TX) {
			if (nefree && host_tx(buf, p, len)) {
				rx_buf[rxi] = efree[--nefree];
				rxr[rxi].w1 = PHYS(ebuf_[rx_buf[rxi]]);
			}
		} else if (w3 >> 24 == T_TX_SHORT) {
			if (nefree && host_tx_short(buf, p, len)) {
				rx_buf[rxi] = efree[--nefree];
				rxr[rxi].w1 = PHYS(ebuf_[rx_buf[rxi]]);
			}
		} else if (w3 >> 24 == T_OPS) {
			memcpy(host, p + 6, 6);
			memcpy(self, p, 6);
			set_peer();
			attached = 1;
			do_ops(p + 24, get16(p + 16), len, get16(p + 20), get16(p + 22));
		}
	}
	rxr[rxi].w2 = DMA_LS0;
	asm volatile("sync");
	REG(RX_CALC_IDX0) = rxi;
	rxi = (rxi + 1) % NRX;
	return 1;
}

/* is the start of this frame the same as that of the last T_RX? */
static int rx_same_start(volatile uint32_t *p, uint32_t info, unsigned int len)
{
	static const uint32_t mask[RX_START / 4 + 1] = {
		0xf000ffff, 0xffff0000, 0xffffffff, 0xffffffff,		/* RXWI */
		0xffff00ff, 0xffffffff, 0xffffffff, 0xffffffff,
		0xffffffff, 0x0000ffff, 0x0000ffff,			/* header, pad */
		0xffffffff, 0x0000ffff,					/* LLC */
	};
	unsigned int i;
	uint32_t v;
	int same;

	/* QoS data from or to an AP */
	v = p[RXWI_SIZE / 4];
	if (!(info & RXD_L2PAD) || (v & 0x80ff) != FC_QOS || (v & 0x0300) == 0x0300 ||
	    len < RX_START + 16) {
		rx_start.uses = 0;
		return 0;
	}
	same = rx_start.uses && info == rx_start.info;
	for (i = 0; i < RX_START / 4 + 1; i++) {
		v = p[i] & mask[i];
		if (v != rx_start.w[i]) {
			rx_start.w[i] = v;
			same = 0;
		}
	}
	rx_start.info = info;
	rx_start.uses = same ? rx_start.uses - 1 : 64;
	return same;
}

/* which frames in the radio does this block ack confirm? */
static void block_ack(const volatile uint16_t *p)
{
	static const uint8_t tid_ring[8] = { 0, 1, 1, 0, 2, 2, 3, 3 };
	unsigned int tid = p[16] >> 12, first = p[17] >> 4, q, left, n;
	uint16_t map[4] = { p[18], p[19], p[20], p[21] };
	uint32_t v;
	uint8_t i;

	/* only the compressed form is used with 802.11n */
	if ((p[16] & 6) != 4 || tid > 7)
		return;
	q = tid_ring[tid];
	/* see T_TX for the packet ID */
	v = (p[0] & 0xff) << 8 | STA_ACK | (1 + (tid & 1)) << 3 | q << 1;
	for (left = tx_open(q), i = expect[q].get; left; i++) {
		if (expect[q].frame[i] & FRAME_DONE)
			continue;
		left--;
		if ((expect[q].frame[i] ^ v) & (STA_WHO | STA_PID))
			continue;
		n = (expect[q].sta[i] - first) & 0xfff;
		if (n < 64 && map[n / 16] >> n % 16 & 1)
			expect[q].frame[i] |= FRAME_ACKED;
	}
}

/* Block acks are needed at once, not when it is their turn, see take_result(). */
static void scan_acks(void)
{
	const volatile uint16_t *p;
	unsigned int i;

	/* The DMA engine always leaves one free, but do not rely on that here. */
	for (; scanned < WNRX; scanned++) {
		i = (wrxi + scanned) % WNRX;
		if (!(wrx[i].w2 & DMA_DONE))
			break;
		p = (const volatile uint16_t *)WBUF(wrx_buf[i]);
		if ((p[RXWI_SIZE / 2] & 0xff) == FC_BA && (p[1] & 0xfff) >= BA_SIZE &&
		    (wrx[i].w4 & (RXD_TO_ME | RXD_CRC_ERROR)) == RXD_TO_ME)
			block_ack(p);
	}
}

static int radio_rx(void)
{
	static uint16_t seq;
	uint32_t info, wi;
	unsigned int len, off, size;
	uint16_t buf;

	if (!(wrx[wrxi].w2 & DMA_DONE))
		return 0;
	scan_acks();
	tx_reclaim();
	if (tx_room() < 3)
		return 0;			/* later, the ring can hold it */
	buf = wrx_buf[wrxi];
	info = wrx[wrxi].w4;
	wi = *(volatile uint32_t *)WBUF(buf);
	size = RXWI_SIZE + ((wi >> 16) & 0xfff) + (info & RXD_L2PAD ? 2 : 0);
	len = (size + 3) & ~3u;
	if (bar && !paused && count() - bar_time > 100000 * US)
		bar = 0;
	if (len <= RXWI_SIZE || len > WBUFSZ) {
		stats[S_RXBAD]++;
	} else if (WBUF(buf)[RXWI_SIZE] == FC_BA && !bar && (REG(RX_FILTER_CFG) & DROP_ACK)) {
		;				/* stays in its buffer */
	} else if (!nwfree) {
		stats[S_RXDROP]++;
	} else {
		if (rx_same_start((volatile uint32_t *)WBUF(buf), info, size) &&
		    size - RX_START <= (running & FW_LARGE ? INIC_MTU : ETH_DATA) - INIC_HDR) {
			unsigned int n = size - RX_START;

			/* seq is that of the frame with the start */
			tx_header(T_RX_SHORT, seq - 1, n, get16(WBUF(buf) + 38),
				  WBUF(buf)[RXWI_SIZE + 1]);
			tx_buf[txi] = buf;
			tx_push((14u + INIC_HDR) << 16 | n | 1u << 14,
				PHYS(wbuf_[buf]) + RX_START);
			stats[S_RXSHORT]++;
			len = 0;
			seq--;
		}
		for (off = 0; off < len; off += RX_CHUNK) {
			unsigned int n = len - off < RX_CHUNK ? len - off : RX_CHUNK;

			tx_header(T_RX, seq, n + RX_EXTRA, off, len);
			*(volatile uint32_t *)(TXB(txi) + 24) = (info & 0xffff) << 16;
			*(volatile uint32_t *)(TXB(txi) + 28) = info >> 16;
			/* the buffer is free when its last part has been sent */
			tx_buf[txi] = off + n == len ? buf : NONE;
			tx_push(30u << 16 | n | 1u << 14, PHYS(wbuf_[buf]) + off);
		}
		seq++;
		stats[S_RX]++;
		wrx_buf[wrxi] = wfree[--nwfree];
		wrx[wrxi].w1 = PHYS(wbuf_[wrx_buf[wrxi]]);
	}
	wrx[wrxi].w2 = 0;
	asm volatile("sync");
	REG(WLAN_RX_CRX) = wrxi;
	wrxi = (wrxi + 1) % WNRX;
	scanned--;
	return 1;
}

/* the result of a frame, or STA_UNKNOWN */
static void set_result(unsigned int q, uint8_t i, uint32_t v)
{
	expect[q].frame[i] |= FRAME_DONE;
	expect[q].sta[i] = v;
	expect[q].open--;
	expect[q].since = count();
}

/* The host gets the results in the order of the frames. */
static void report_results(unsigned int q)
{
	uint32_t f;
	uint8_t i;

	while (nresult < MAX_STATUS && expect[q].get != expect[q].put) {
		i = expect[q].get;
		f = expect[q].frame[i];
		if (!(f & FRAME_DONE))
			break;
		expect[q].get++;
		if (f & FRAME_LATE)
			continue;
		result[nresult].sta = expect[q].sta[i];
		result[nresult++].seq = f >> 16;
		mark_dirty();
	}
}

static int result_fits(unsigned int q, uint8_t i, uint32_t v)
{
	if (!(v & STA_AGG))
		return !(expect[q].sta[i] & SN_AMPDU);
	return !(expect[q].frame[i] & FRAME_ACKED) == !(v & STA_OK);
}

/*
 * A result has no number, and the radio does not keep to the order of the ring. It
 * looks for frames for an aggregate behind those of other stations and other TIDs.
 * Only frames with the same STA_WHO and STA_PID stay in their order, see T_TX. And
 * one that did not get through is sent again, so its result comes after newer ones.
 *
 * The block acks tell them apart. A good result of an A-MPDU belongs to the first
 * frame that a block ack has confirmed, a bad one to the first that is not confirmed.
 * The block ack can come a moment after the results.
 *
 * If results may be missing, a result counts only if there is just one frame that it
 * can belong to. If no frame fits, the block ack may have been lost. Consuming
 * the wrong slot can shift later results too. Drain that ring with unknown
 * results until all frames handed to the radio have been accounted for.
 */
static void take_result(unsigned int q, uint32_t v, int *wait)
{
	unsigned int max = doubt & MISSING(q) ? 2 : 1, left, n, others;
	int need_ack = v & STA_OK && v & STA_AGG;
	uint8_t i, first;

	for (;;) {
		scan_acks();
		left = doubt & STRAY(q) ? 0 : tx_open(q);
		n = others = first = 0;
		for (i = expect[q].get; left && n < max; i++) {
			if (expect[q].frame[i] & FRAME_DONE)
				continue;
			left--;
			if ((expect[q].frame[i] ^ v) & (STA_WHO | STA_PID))
				continue;
			if (result_fits(q, i, v) ? !n++ : !others++ && !n)
				first = i;
		}
		if (n || !others || !need_ack || !*wait)
			break;
		*wait = count() - sta_time < ACK_US * US;
	}
	if (n || others) {
		if (!n) {
			stats[S_MISFIT]++;
			uncertain |= 1u << q;
		}
		if ((uncertain & 1u << q) || (max > 1 && n + others > 1))
			v = STA_UNKNOWN(q);
		set_result(q, first, v);
		return;
	}
	if (!(doubt & STRAY(q)))
		stats[S_NOMATCH]++;
	stats[S_STALATE]++;
	doubt |= STRAY(q);
}

/*
 * One long A-MPDU can fill TX_STA_FIFO. What does not fit is lost, so this has to
 * run often.
 */
static void radio_status(void)
{
	unsigned int q, n = 0;
	int wait = 1;
	uint32_t v;

	while (n < MAX_STATUS && (v = REG(TX_STA_FIFO)) & STA_VALID) {
		sta_time = count();
		take_result(STA_QUEUE(v), v, &wait);
		if (++n < STA_DEPTH)
			continue;
		if (n == STA_DEPTH)
			stats[S_STAFULL]++;
		/* It may have been full. Then results are missing behind this one. */
		for (q = 0; q < 4; q++)
			if (tx_open(q))
				doubt |= MISSING(q);
	}
	for (q = 0; q < 4; q++)
		report_results(q);
}

#ifdef AIRTIME_PERCENT
/*
 * Under sustained transmission the RT-N65U loses signal in both directions
 * and can stop receiving even acks. Limit the time spent transmitting, since
 * the same number of bytes at a lower rate keeps the radio busy much longer.
 *
 * At a target of P percent, charge 100 - P per busy tick and return P per
 * idle tick. Allow a 150 ms burst and at most 100 ms of idle time to repay
 * the excess. If the backlog would take 50 ms to repay, count even the
 * frames already fetched against a smaller limit. Under load the debt stays
 * near the burst, so it cannot tell when to stop that. The excess can: with the
 * smaller limit, about a tenth of the frames is in the radio. If that mostly takes
 * less than a tenth of the 50 ms to repay, the normal limit is fine again. Retries
 * make it take longer now and then, so look at the share of the time: on the chip
 * it was 79 % with 2 Mbit/s, and 5 to 20 % after the rate went up.
 * A long poll tells us little about the preceding interval, so cap it too.
 * Only hold new descriptors. Keep servicing RX, status and beacon interrupts.
 */
static int limit_airtime(uint32_t now)
{
	uint32_t dt = now - last_sample;

	if (dt >= SAMPLE_US * US) {
		last_sample = now;
		if (dt > 1000 * US)
			dt = 1000 * US;
		if (REG(MAC_STATUS_CFG) & MAC_TX_BUSY)
			debt += (100 - AIRTIME_PERCENT) * dt;
		else
			debt -= AIRTIME_PERCENT * dt;
		if (debt < 0)
			debt = 0;
		if (debt > AIR_BURST + AIR_WAIT)
			debt = AIR_BURST + AIR_WAIT;
		if (debt < AIR_BURST + AIR_WAIT / 20)
			calm += dt;
		else
			calm = calm > CALM_LOSS * dt ? calm - CALM_LOSS * dt : 0;
		if (!slow_tx) {
			slow_tx = debt >= AIR_BURST + AIR_WAIT / 2;
			calm = 0;
		} else if (debt < AIR_BURST / 2 || calm > CALM_US * US) {
			slow_tx = 0;
		}
	}
	return debt >= AIR_BURST;
}
#endif

/*
 * Find out when all results are there. That is so for a ring if each frame that
 * the radio has fetched has one. With enough traffic it always fetches the next
 * ones too early for that, so hold new frames of the ring back for a moment from
 * time to time. This costs next to nothing, they have to wait for the others anyway.
 *
 * The other way is an empty radio: a frame that has no result then will not get one,
 * and nobody knows if it got through. The host has to know that, because it completes
 * the frames in their order. Nothing tells which ring the frames in the radio belong
 * to. So if there is any doubt, hold all rings until it is empty. If that takes too
 * long (nothing can be sent, or only very slowly), go on with fewer frames at once.
 * The results stay in doubt then, and it tries again later.
 */
static void radio_sync(void)
{
	uint32_t now = count(), hold = 0;
	unsigned int q;
	int busy = 0, missing = 0;
	uint8_t i;

	for (q = 0; q < 4; q++) {
		busy |= ring[q].get != ring[q].sent;
		if (expect[q].open == (ring[q].put - ring[q].get) % WNTX) {
			doubt &= ~MISSING(q);
			uncertain &= ~(1u << q);
			expect[q].since = expect[q].proof = now;
			continue;
		}
		missing = 1;
		if (doubt & MISSING(q))
			continue;
		if (now - expect[q].since > OLD_US * US) {
			doubt |= MISSING(q);
			stats[S_OLD]++;
		} else if ((uncertain & 1u << q) || now - expect[q].proof > PROOF_US * US) {
			hold |= 1u << q;
			stats[S_PROOF] += !(held & 1u << q);
		}
	}
	if ((!missing && !doubt) || busy || (REG(TXRXQ_PCNT) & 0x00ffffff)) {
		idle = 0;
	} else if (!idle) {
		idle = 1;
		idle_since = now;
	} else if (now - idle_since >= SETTLE_US * US) {
		doubt = uncertain = 0;
		idle = 0;
		for (q = 0; q < 4; q++)
			for (i = expect[q].get; tx_open(q); i++)
				if (!(expect[q].frame[i] & FRAME_DONE)) {
					set_result(q, i, STA_UNKNOWN(q));
					stats[S_STALOST]++;
				}
	}

	if (now - pause_end >= pause_wait)
		pause_wait = 0;
	if (!doubt)
		failed = 0;
	if (!paused && doubt && !pause_wait) {
		paused = 1;
		pause_since = now;
		stats[S_PAUSE]++;
	} else if (paused && (!doubt || now - pause_since > PAUSE_US * US ||
			      (now - pause_since > STUCK_US * US &&
			       now - sta_time > STUCK_US * US))) {
		paused = 0;
		failed = doubt != 0;
		pause_end = bar_time = now;
		pause_wait = (doubt ? PAUSE_RETRY_US : PAUSE_GAP_US) * US;
		if (now - pause_since > stats[S_PAUSEMAX])
			stats[S_PAUSEMAX] = now - pause_since;
	}
#ifdef AIRTIME_PERCENT
	if (limit_airtime(now))
		hold = 0xf;
#endif
	if (paused)
		hold = 0xf;
	held = hold;
	for (q = 0; q < 4; q++)
		radio_kick(q);
}

static void radio_events(void)
{
	static uint16_t seq;
	unsigned int q, i;
	uint32_t v;

	radio_status();
	for (q = 0; q < 4; q++) {
		struct txring *r = &ring[q];

		while (r->get != r->put && (WTX(q)[r->get].w2 & DMA_DONE)) {
			efree[nefree++] = r->buf[r->get];
			r->get = (r->get + 1) % WNTX;
		}
	}
	radio_sync();
	v = REG(INT_SOURCE_CSR) & (INT_TBTT | INT_PRE_TBTT);
	if (v) {
		REG(INT_SOURCE_CSR) = v;
		ints |= v;
		mark_dirty();
	}
	if (dirty && (ints || no_start || nresult >= MAX_STATUS / 2 ||
		      count() - dirty_since > 300 * US)) {
		volatile uint32_t *p;

		tx_reclaim();
		if (!tx_room())
			return;
		p = (volatile uint32_t *)(TXB(txi) + 24);
		p[0] = ints;
		p[1] = no_start;
		for (i = 0; i < nresult; i++) {
			p[2 + 2 * i] = result[i].sta;
			p[3 + 2 * i] = result[i].seq;
		}
		tx_send(T_STATUS, seq++, 8 + 8 * nresult, nresult, 0);
		stats[S_STATUS]++;
		nresult = 0;
		ints = no_start = 0;
		dirty = 0;
	}
}

/* Dirty lines from clearing .bss must not hit the DMA buffers later on. */
static void flush_dcache(uint32_t config1)
{
	uint32_t line = 2u << ((config1 >> 10) & 7);
	uint32_t size = line * (64u << ((config1 >> 13) & 7)) * (((config1 >> 7) & 7) + 1);
	uint32_t a;

	for (a = 0x80000000; a < 0x80000000 + size; a += line)
		asm volatile("cache 0x01, 0(%0)" : : "r"(a));
	asm volatile("sync");
}

/* smallest power of two at which addresses start to repeat */
static uint32_t ram_size(void)
{
	volatile uint32_t *base = (volatile uint32_t *)0xa07ffff0;
	uint32_t s, save = *base, old;

	/* 8 MB is certain, the ROM and the vendor image need it */
	for (s = 0x800000; s < 0x4000000; s <<= 1) {
		volatile uint32_t *hi = (volatile uint32_t *)(0xa07ffff0 + s);

		old = *hi;
		*base = 0x55aa1234;
		*hi = 0xaa55edcb;
		asm volatile("sync");
		if (*base != 0x55aa1234 || *hi != 0xaa55edcb)
			break;
		*hi = old;
	}
	*base = save;
	return s;
}

void crash(uint32_t cause, uint32_t epc, uint32_t bad)
{
	uint32_t t;

	set_peer();
	eth_init();
	snap[0] = 0xdead0000;
	snap[1] = cause;
	snap[2] = epc;
	snap[3] = bad;
	for (;;) {
		hello(0xffff);
		t = count();
		while (count() - t < 500000 * US)
			;
	}
}

int main(uint32_t config, uint32_t config1)
{
	static const uint32_t regs[] = {
		SYSC + 0x00, SYSC + 0x04, SYSC + 0x0c, SYSC + 0x10, SYSC + 0x14,
		SYSC + 0x2c, SYSC + 0x30, SYSC + 0x34, SYSC + 0x60,
		FE + 0x20, PDMA_GLO_CFG, ESW + 0x84, ESW + 0x8c, ESW + 0x90,
		ESW + 0x9c, ESW + 0xc8, ESW + 0x14, ESW + 0x98, WMAC + 0x1000,
	};
	uint32_t t;
	uint16_t seq = 0;
	unsigned int i;

	flush_dcache(config1);
	for (i = 0; i < 4; i++)
		ring[i].part = NONE;
	for (i = 0; i < WNRX; i++)
		wrx_buf[i] = NONE;
	set_peer();
	snap[1] = config;
	snap[2] = config1;
	for (i = 0; i < sizeof(regs) / sizeof(*regs) - 1; i++)
		snap[5 + i] = REG(regs[i]);
	ram_end = 0x800000;
	eth_init();
	ram_end = ram_size();
	snap[0] = 0x33520000 | INIC_VERSION;
	snap[3] = ram_end;
	snap[4] = (uint32_t)(uintptr_t)main;
	t = count();
	for (;;) {
		uint32_t t0 = count();

		for (i = 0; i < 4 && rx_poll(); i++)
			;
		if (running) {
			radio_status();
			for (i = 0; i < 4 && radio_rx(); i++)
				;
			radio_events();
		}
		t0 = count() - t0;
		if (t0 > stats[S_MAXLOOP])
			stats[S_MAXLOOP] = t0;
		if (!attached && count() - t > 250000 * US) {
			t = count();
			hello(seq++);
		}
	}
}
