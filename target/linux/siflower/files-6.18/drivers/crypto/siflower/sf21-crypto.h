/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Siflower SF21A6826/SF21H8898 crypto engine
 */
#ifndef _SF21_CRYPTO_H
#define _SF21_CRYPTO_H

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/list.h>
#include <linux/scatterlist.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <crypto/algapi.h>

/* DMA engine registers */
#define SFC_SYSBUS_MODE			0x3004
/* 4 bits each: the vendor header's 6 keep nothing above bits 27 and 19 */
#define  SFC_WR_OSR_LMT			GENMASK(27, 24)
#define  SFC_RD_OSR_LMT			GENMASK(19, 16)
/* address-aligned beats: bursts split at their own size (XGMAC) */
#define  SFC_AAL			BIT(12)
#define  SFC_BLEN			GENMASK(7, 1)
#define  SFC_BLEN16			BIT(3)
#define  SFC_BLEN8			BIT(2)
#define  SFC_BLEN4			BIT(1)
#define  SFC_UNDEF			BIT(0)
#define SFC_DMA_DEBUG_STATUS(n)		(0x3020 + 4 * (n))
/* in DMA_DEBUG_STATUS(0): AXI write and read channels busy (XGMAC) */
#define  SFC_AXI_BUSY			GENMASK(1, 0)
#define SFC_TX_EDMA_CTRL		0x3040
#define  SFC_TEDM			GENMASK(31, 30)
#define SFC_RX_EDMA_CTRL		0x3044
#define  SFC_REDM			GENMASK(31, 30)
#define SFC_CH_TX_CONTROL(c)		(0x3104 + 0x80 * (c))
#define  SFC_TXPBL			GENMASK(21, 16)
#define  SFC_TXST			BIT(0)
#define SFC_CH_RX_CONTROL(c)		(0x3108 + 0x80 * (c))
#define  SFC_RXPBL			GENMASK(21, 16)
#define  SFC_RBSZ			GENMASK(14, 1)
#define  SFC_RXST			BIT(0)
#define SFC_CH_TX_BASE(c)		(0x3114 + 0x80 * (c))
#define SFC_CH_RX_BASE(c)		(0x311c + 0x80 * (c))
#define SFC_CH_TX_TAIL(c)		(0x3124 + 0x80 * (c))
#define SFC_CH_RX_TAIL(c)		(0x312c + 0x80 * (c))
#define SFC_CH_TX_RING_LEN(c)		(0x3130 + 0x80 * (c))
#define SFC_CH_RX_RING_LEN(c)		(0x3134 + 0x80 * (c))
#define SFC_CH_INT_EN(c)		(0x3138 + 0x80 * (c))
#define  SFC_AIE			BIT(14)
#define  SFC_FBEE			BIT(12)
#define  SFC_RIE			BIT(6)
#define  SFC_INT_EN			(SFC_AIE | SFC_FBEE | SFC_RIE)
#define SFC_CH_CUR_TX(c)		(0x3144 + 0x80 * (c))
#define SFC_CH_CUR_RX(c)		(0x314c + 0x80 * (c))
#define SFC_CH_CUR_TX_BUF(c)		(0x3154 + 0x80 * (c))
#define SFC_CH_CUR_RX_BUF(c)		(0x315c + 0x80 * (c))
#define SFC_CH_STATUS(c)		(0x3160 + 0x80 * (c))
#define  SFC_NIS			BIT(15)
#define  SFC_AIS			BIT(14)
#define  SFC_FBE			BIT(12)
#define  SFC_RPS			BIT(8)
#define  SFC_RBU			BIT(7)
#define  SFC_RI				BIT(6)
#define  SFC_TBU			BIT(2)
#define  SFC_TPS			BIT(1)
#define  SFC_TI				BIT(0)
#define  SFC_STATUS_ALL			(SFC_NIS | SFC_AIS | SFC_FBE | SFC_RPS | \
					 SFC_RBU | SFC_RI | SFC_TBU | SFC_TPS | \
					 SFC_TI)
#define SFC_CH_DEBUG_STATUS(c)		(0x3164 + 0x80 * (c))
#define SFC_US_ENDIAN_CFG		0x1092c
#define  SFC_US_ENDIAN_BIG		BIT(0)

/* TX descriptor */
#define SFC_TDES2_ED			BIT(29)		/* big endian */
#define SFC_TDES2_B2T			GENMASK(28, 26)
#define SFC_TDES2_B2L			GENMASK(25, 13)
#define SFC_TDES2_B1L			GENMASK(12, 0)
#define SFC_TDES3_OWN			BIT(31)
#define SFC_TDES3_FD			BIT(30)
#define SFC_TDES3_LD			BIT(29)
#define SFC_TDES3_B1T			GENMASK(27, 25)
#define SFC_TDES3_CM			BIT(24)		/* decrypt */
#define SFC_TDES3_CT			GENMASK(23, 20)
#define SFC_TDES3_PL			GENMASK(19, 0)

/* RX descriptor, as written by the driver */
#define SFC_RDES2_B2L			GENMASK(31, 16)
#define SFC_RDES2_B1L			GENMASK(15, 0)
#define SFC_RDES3_OWN			BIT(31)
#define SFC_RDES3_IOC			BIT(30)
#define SFC_RDES3_TL			GENMASK(7, 0)
/* RX descriptor, as written back by the engine */
#define SFC_RDES3_WB_CM			BIT(28)
#define SFC_RDES3_WB_CT			GENMASK(27, 24)
#define SFC_RDES3_WB_VERIFY		BIT(23)
#define SFC_RDES3_WB_FD			BIT(21)
#define SFC_RDES3_WB_LD			BIT(20)
#define SFC_RDES3_WB_LEN		GENMASK(19, 0)

/* buffer types (B1T/B2T) */
enum sfc_buf_type {
	SFC_BUF_HASH_INIT = 0,		/* hash state */
	SFC_BUF_AEAD_EXTRA = 0,		/* GCM lengths, CCM B0 + AAD length */
	SFC_BUF_AEAD_TAG = 1,		/* tag length and expected tag */
	SFC_BUF_AEAD_K0 = 3,		/* GCM hash subkey */
	SFC_BUF_AES_KEY = 4,
	SFC_BUF_AES_IV = 5,
	SFC_BUF_PAYLOAD = 6,
	SFC_BUF_AEAD_HEADER = 7,	/* associated data */
};

/* algorithm (CT) */
enum sfc_algo {
	SFC_CT_MD5 = 0,
	SFC_CT_SHA1 = 1,
	SFC_CT_SHA256 = 2,
	SFC_CT_SHA512 = 3,
	SFC_CT_AES_CTR = 7,
	SFC_CT_AES_CCM = 8,
	SFC_CT_AES_GCM = 9,
};

/*
 * The descriptor's CT field picks the operation, so any kind of request
 * runs on any channel. The engine has one core each for AES, SHA-1/SHA-2
 * and MD5, so each kind gets one channel and the last one stays idle.
 */
enum {
	SFC_CH_SHA,
	SFC_CH_AES,
	SFC_CH_MD5,
	SFC_NUM_CH = 4,
};

#define SFC_RING_SIZE		1024
/*
 * Requests waiting for room in the rings, per channel. Users that cannot be
 * told to wait, such as IPsec, get -ENOSPC beyond it and drop the packet:
 * they submit from softirq faster than the engine runs, and an endless queue
 * takes all memory.
 */
#define SFC_QUEUE_MAX		256
/*
 * Largest buffer in a TX descriptor: the page size. The length field has
 * 13 bits (vendor header), and buffers of up to 8191 bytes work, but
 * larger pieces would save little.
 */
#define SFC_TX_MAX		4096
/*
 * Largest buffer in an RX descriptor. The descriptor has 16 bits for it, but
 * the engine reads only 14: a buffer of 16,320 bytes works and one of 16,384
 * fails ("What the engine needs from every packet" in
 * sf21-crypto-engine.md).
 */
#define SFC_RX_MAX		(16384 - SFC_RX_ALIGN)
/*
 * Largest AES output, the text and any tag: the AES core counts it in 16
 * bits. CTR of 65,520 bytes and GCM or CCM of 65,504 bytes of text work, and
 * 16 bytes more does not, whatever the associated data ("What the engine
 * needs from every packet" in sf21-crypto-engine.md). Hashes go in packets
 * of at most 64 KiB (see SFC_HASH_CHUNK).
 */
#define SFC_AES_OUT_MAX		0xffff
/*
 * RX buffers must start and end on this alignment: the engine does not
 * complete the packet when an RX buffer starts unaligned, it rounds its
 * output up to whole AES blocks, and the buffers must not share cache
 * lines with other data on this non-coherent SoC.
 */
#define SFC_RX_ALIGN		ARCH_DMA_MINALIGN

struct sfc_desc {
	__le32 des0;
	__le32 des1;
	__le32 des2;
	__le32 des3;
};

struct sfc_dev;
struct sfc_req;

#define SFC_FATAL_FBE		1	/* fatal bus error */
#define SFC_FATAL_PACKET	2	/* packet overran its RX buffers */
#define SFC_FATAL_STALL		3	/* no progress */
#define SFC_FATAL_FORCED	4	/* debugfs reset */


struct sfc_chan {
	struct sfc_dev *sdev;
	unsigned int id;
	int irq;
	struct sfc_desc *tx, *rx;
	dma_addr_t tx_dma, rx_dma;
	unsigned int tx_head, rx_head;	/* next free descriptor */
	unsigned int rx_tail;		/* oldest RX descriptor in flight */
	bool rx_in_req;			/* rx_tail is not a request's first */
	unsigned int tx_used, rx_used;	/* descriptors in flight */
	struct sfc_req **reqs;		/* by index of a request's last RX desc */
	struct tasklet_struct done_task;
	unsigned long completed;	/* requests completed on this channel */
	unsigned long fbe;		/* fatal bus errors */
	unsigned long wb_bad;		/* writebacks not matching, logged only */
	unsigned long missed;		/* completions that raised no interrupt */
	struct list_head queue;		/* requests waiting for this channel */
	unsigned int qlen;		/* how many, see SFC_QUEUE_MAX */
	unsigned long wd_completed;	/* watchdog: completed at its last check */
	unsigned long wd_since;		/* watchdog: jiffies of the last progress */
	bool wd_pending;		/* watchdog: a completion was waiting */
	u8 fatal;			/* SFC_FATAL_*: engine reset pending */
};

struct sfc_dev {
	struct device *dev;
	void __iomem *base;
	struct clk *csr_clk, *app_clk;
	struct reset_control *csr_rst, *app_rst;
	dma_addr_t zero_dma;		/* zeroes, for AAD padding */
	struct sfc_chan chan[SFC_NUM_CH];

	spinlock_t lock;		/* protects the fields below and the rings */
	unsigned int inflight;		/* requests on the engine, all channels */
	unsigned long submitted, completed, queued, refused;
	u32 sysbus_mode;		/* SYSBUS_MODE register value */
	bool resetting;			/* no new requests start while set */
	unsigned long resets;
	unsigned long replayed;		/* requests sent again after a reset */
	unsigned long tx_big;		/* test builds: TX buffers over SFC_TX_MAX */
	unsigned long reset_busy;	/* resets that waited for the bus */
	unsigned long reset_stuck;	/* ... and gave up waiting */
	struct timer_list watchdog;
	bool wd_slow;			/* the watchdog runs once a second */
	struct work_struct reset_work;
	struct dentry *debugfs;
};

/*
 * Descriptor writers. With @ch NULL they only count; otherwise @total is the
 * count, so that the last descriptor gets its flags in its one and only
 * write: the rings are uncached, and reading them back is slow.
 */
struct sfc_txw {
	struct sfc_chan *ch;
	unsigned int idx, n, last, total;
	u32 des3;			/* CM, CT and PL for every descriptor */
	bool first, half;
	u32 b1_addr, b1_len, b1_type;
};

struct sfc_rxw {
	struct sfc_chan *ch;
	unsigned int idx, n, last, total;
	u32 des3;			/* TL for every descriptor */
	bool half;
	u32 b1_addr, b1_len;
};

struct sfc_req_ops {
	const char *name;
	/* write the request's descriptors; called twice: to count, then for real */
	void (*build)(struct sfc_req *r, struct sfc_txw *tw, struct sfc_rxw *rw);
	/* the engine is done with the request; @err is -EIO if it misbehaved */
	void (*done)(struct sfc_req *r, u32 rdes3, int err);
	/*
	 * After an engine reset caught the request on the engine: whether it
	 * can be sent again as it is, its descriptors built anew. The engine
	 * writes only the RX buffers, so this holds when none of them is also
	 * an input. NULL: never.
	 */
	bool (*replay)(struct sfc_req *r);
};

struct sfc_req {
	struct list_head node;
	const struct sfc_req_ops *ops;
	struct sfc_chan *ch;		/* the channel it runs on */
	u32 rdes3;
	/*
	 * What the engine must report in the writeback of the last RX
	 * descriptor: the output length and the CT (wb_len 0: not checked).
	 */
	u32 wb_len;
	u8 wb_ct;
	u16 ntx, nrx;
	u16 tx_first, rx_first;		/* where its descriptors start */
	u8 tries;			/* times sent again after a reset */
	bool backlog;			/* CRYPTO_TFM_REQ_MAY_BACKLOG */
};

int sfc_submit(struct sfc_dev *sdev, struct sfc_req *r, unsigned int chan);

/* whether sfc_submit() would refuse a request that cannot wait; unlocked */
static inline bool sfc_queue_full(struct sfc_dev *sdev, unsigned int chan)
{
	return READ_ONCE(sdev->chan[chan].qlen) >= SFC_QUEUE_MAX;
}

void sfc_tx_init(struct sfc_txw *w, u32 ct, bool decrypt, u32 pl);
void sfc_tx_buf(struct sfc_txw *w, dma_addr_t addr, u32 len, u32 type);
void sfc_tx_sg(struct sfc_txw *w, struct scatterlist *sgl, int nents,
	       u32 skip, u32 len, u32 type);
void sfc_tx_flush(struct sfc_txw *w);
void sfc_rx_buf(struct sfc_rxw *w, dma_addr_t addr, u32 len);
void sfc_rx_sg(struct sfc_rxw *w, struct scatterlist *sgl, int nents,
	       u32 skip, u32 len);

bool sfc_out_aligned(struct scatterlist *sgl, int nents, u32 skip, u32 len);

extern struct sfc_dev *sfc_dev;

/*
 * Whether to send requests that software does faster to software (checks
 * marked "faster in software"). The debug parameter sw_faster=0 sends them
 * to the engine too, to check those limits.
 */
#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
extern bool sfc_sw_faster;
#define sfc_speed_fallback()	READ_ONCE(sfc_sw_faster)
#else
#define sfc_speed_fallback()	true
#endif

int sfc_aes_register(void);
void sfc_aes_unregister(void);
int sfc_hash_register(void);
void sfc_hash_unregister(void);

#endif
