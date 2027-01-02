// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 crypto engine: AES-CTR, AES-GCM and AES-CCM
 */

#include <linux/unaligned.h>
#include <crypto/aes.h>
#include <crypto/gcm.h>
#include <crypto/hash.h>
#include <crypto/scatterwalk.h>
#include <crypto/internal/aead.h>
#include <crypto/internal/skcipher.h>

#include "sf21-crypto.h"

/*
 * Requests go to software for one of two reasons, marked where they are
 * checked: the engine cannot do them ("engine cannot"), or software does
 * them faster ("faster in software"). The speed limits below come from
 * tcrypt, 8 requests in flight. sf21-crypto-engine.md describes what the
 * engine gets wrong, and how that was found, in the sections named below.
 */

/* the engine always produces and checks a 16-byte tag */
#define SFC_AEAD_TAG_SIZE	16

/*
 * Faster in software (tcrypt, 8 requests in flight, operations a second,
 * software against the engine; "Speed" in sf21-crypto-engine.md):
 *
 * CTR below 128 bytes: 381,000 against 232,000 at 64 bytes, 199,000
 * against 230,000 at 128. They cross near 96 bytes; the margin is for
 * requests sent one at a time, which wait for the engine's round trip.
 */
#define SFC_CTR_MIN_LEN		128

/*
 * GCM text below 48 bytes: 229,000 against 183,000 at 16 bytes, 138,000
 * against 168,000 at 64. They cross near 37 bytes.
 */
#define SFC_GCM_MIN_LEN		48

/*
 * CCM text below 32 bytes: 178,000 against 168,000 at 16 bytes, 108,000
 * against 161,000 at 64. They cross near 25 bytes. Software CCM is slower
 * than software GCM.
 * Only decryption: CCM encryption stays in software.
 */
#define SFC_CCM_MIN_LEN		32

/*
 * Output that is not a whole number of 64-byte pieces goes straight to the
 * destination up to its last partial block, which goes to the tail buffer,
 * as long as every piece of the destination starts aligned. Faster bounced
 * whole: output below 128 bytes, where mapping the destination costs more
 * than copying it (GCM encryption at 64 bytes: 121,000 operations a second
 * against 134,000 bounced whole; at 256 bytes the tail buffer wins,
 * 163,000 against 137,000).
 */
#define SFC_TAIL_MIN_LEN	128

/*
 * Debugging: send CCM encryption to the engine anyway, to measure how often
 * it aborts and what sending the requests again costs (see
 * sfc_aead_crypt()). Can be changed at any time. With undefined-length
 * bursts (the default bus setting) most aborts become wrong output with no
 * error, so use it with sysbus_mode=0x01010006 ("CCM encryption" in
 * sf21-crypto-engine.md).
 */
static bool sfc_ccm_enc_hw;
#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
module_param_named(ccm_encrypt, sfc_ccm_enc_hw, bool, 0644);
MODULE_PARM_DESC(ccm_encrypt, "send CCM encryption to the engine, which now and then aborts, gives wrong output (mostly unless sysbus_mode=0x01010006) or resets the board");
#endif

/*
 * Debugging: with the engine's queue full, run AES requests in software
 * instead of failing them with -ENOSPC (and IPsec dropping the packet), to
 * compare under overload. CCM encryption is checked before its CBC-MAC
 * (sfc_aead_split()). Can be changed at any time.
 */
static bool sfc_sw_overflow;
#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
module_param_named(sw_overflow, sfc_sw_overflow, bool, 0644);
MODULE_PARM_DESC(sw_overflow, "AES requests the full queue refuses: run in software instead of failing (0 by default)");
#endif

/*
 * Debugging: run CCM encryption all in software instead of with the
 * engine's CTR (sfc_aead_split()), to compare. Can be changed at any time.
 */
static bool sfc_ccm_split = true;
#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
module_param_named(ccm_split, sfc_ccm_split, bool, 0644);
MODULE_PARM_DESC(ccm_split, "CCM encryption: CTR on the engine, CBC-MAC in software (default); 0 for all in software");
#endif

/*
 * Debugging: run GCM and CCM decryption with tags shorter than 16 bytes all
 * in software instead of with the engine's CTR (sfc_aead_split()), to
 * compare. Can be changed at any time.
 */
static bool sfc_tag_split = true;
#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
module_param_named(tag_split, sfc_tag_split, bool, 0644);
MODULE_PARM_DESC(tag_split, "GCM/CCM decryption with short tags: CTR on the engine, tag in software (default); 0 for all in software");
#endif

/*
 * Debugging: send AES packets past the length limit (SFC_AES_OUT_MAX) to the
 * engine anyway, to find where it lies. Can be changed at any time.
 */
static bool sfc_long_hw;
#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
module_param_named(long_aes, sfc_long_hw, bool, 0644);
MODULE_PARM_DESC(long_aes, "send AES packets past the tested length limits to the engine, which fails them");
#endif

/*
 * Debugging: send GCM encryptions of 145 to 152 and decryptions of 161 to
 * 168 bytes of text to the engine anyway (see sfc_gcm_window()). Can be
 * changed at any time.
 */
static bool sfc_gcm_window_hw;
#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
module_param_named(gcm_window, sfc_gcm_window_hw, bool, 0644);
MODULE_PARM_DESC(gcm_window, "send GCM encryptions of 145-152 and decryptions of 161-168 bytes of text to the engine, which fails now and then");
#endif

/*
 * CTR input is padded with zeroes to whole blocks, as the packet's length
 * field counts: when the input stops at the end of the text, the engine
 * now and then encrypts zeroes in place of its last bytes and spoils the
 * next packet ("Short CTR input" in sf21-crypto-engine.md). The engine
 * counts the zeroes as output too. Debugging: ctr_pad=0 turns the padding
 * off; it can be changed at any time.
 */
#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
static bool sfc_ctr_pad = true;
module_param_named(ctr_pad, sfc_ctr_pad, bool, 0644);
MODULE_PARM_DESC(ctr_pad, "pad the input of a CTR packet to whole blocks with zeroes (default on)");
#define sfc_ctr_pad_on()	READ_ONCE(sfc_ctr_pad)
#else
#define sfc_ctr_pad_on()	true
#endif

#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
/*
 * Debugging: the channels AES requests take in turn, as a mask (any time),
 * to time AES spread over several channels. The CCM split's early check for
 * a full queue looks at channel 1 only; with other channels, a CTR refused
 * there wastes its CBC-MAC.
 */
static unsigned int sfc_aes_chans = BIT(SFC_CH_AES);
module_param_named(aes_chans, sfc_aes_chans, uint, 0644);
MODULE_PARM_DESC(aes_chans, "mask of channels AES requests take in turn (default 0x2, channel 1; the CCM split checks only channel 1 for a full queue)");

static unsigned int sfc_aes_chan(void)
{
	static atomic_t next;
	unsigned int mask = READ_ONCE(sfc_aes_chans) & GENMASK(SFC_NUM_CH - 1, 0);
	unsigned int ch, k;

	if (!mask)
		return SFC_CH_AES;
	k = (unsigned int)atomic_inc_return(&next) % hweight32(mask);
	for (ch = 0; ch < SFC_NUM_CH; ch++)
		if ((mask & BIT(ch)) && !k--)
			return ch;
	return SFC_CH_AES;
}
#else
#define sfc_aes_chan()	SFC_CH_AES
#endif

struct sfc_aes_ctx {
	/* DMA-mapped: the key, followed by the GCM hash subkey */
	u8 key[AES_MAX_KEY_SIZE];
	u8 k0[AES_BLOCK_SIZE];
	dma_addr_t key_dma;
	unsigned int keylen;
	struct sfc_dev *sdev;
	union {
		struct crypto_sync_skcipher *skcipher;
		struct crypto_aead *aead;
	} fb;
	/*
	 * The engine's CTR with the tag in software: for CCM encryption, and
	 * for GCM and CCM decryption with short tags
	 */
	struct crypto_aead *split;
};

#define SFC_K0_OFFSET	offsetof(struct sfc_aes_ctx, k0)

/* Source and destination of a request, and the bounce buffer if needed */
struct sfc_io {
	struct scatterlist *src, *dst;
	/*
	 * Out of place, only the output part of @dst is mapped: its start
	 * may be a separate small buffer (the associated data), which
	 * mapping for the device to write would bounce through swiotlb.
	 */
	struct scatterlist *out, out_sg[2];
	int src_nents, dst_nents;	/* as mapped, for unmapping */
	int src_mapped, dst_mapped;	/* as returned by dma_map_sg() */
	enum dma_data_direction src_dir;
	void *buf;
	dma_addr_t buf_dma;
	u32 buf_len;
	/* output written straight to the destination, then... */
	u32 direct_len;
	/* ...the rest, through the tail buffer: one whole cache line */
	u32 tail_len;
	/* AEAD: where the tag starts, which must not start an RX buffer */
	u32 tag_at;
	dma_addr_t tail_dma;
	u8 tail[SFC_RX_ALIGN] __aligned(SFC_RX_ALIGN);
};

/*
 * Whether @len bytes of the output, from @skip on, can be RX buffers: each
 * piece starts aligned, and each but the last also ends aligned. The engine
 * writes whole bus words, so a buffer that ends mid-word gets the rest of
 * the word written past its end, and the output stream goes wrong after
 * it. The last piece ends at @len, a whole number of blocks.
 */
static bool sfc_out_direct_ok(struct scatterlist *sgl, int nents, u32 skip,
			      u32 len)
{
	struct scatterlist *sg;
	int i;

	for_each_sg(sgl, sg, nents, i) {
		u32 seg = sg_dma_len(sg);

		if (skip >= seg) {
			skip -= seg;
			continue;
		}
		if (!IS_ALIGNED(sg_dma_address(sg) + skip, SFC_RX_ALIGN))
			return false;
		seg -= skip;
		if (seg >= len)
			return true;
		if (!IS_ALIGNED(seg, SFC_RX_ALIGN))
			return false;
		len -= seg;
		skip = 0;
	}
	return false;
}

/*
 * Whether the first whole blocks of the output, up to @direct_max
 * bytes, can go straight to the destination, with the rest of what the
 * engine writes (@eng_len bytes in all, rounded up to whole blocks) in the
 * tail buffer.
 */
static bool sfc_io_tail_ok(struct sfc_io *io, struct scatterlist *sgl,
			   int nents, u32 skip, u32 direct_max, u32 eng_len)
{
	u32 direct = ALIGN_DOWN(direct_max, AES_BLOCK_SIZE);
	u32 tail = ALIGN(eng_len, AES_BLOCK_SIZE) - direct;

	if (!direct || tail > sizeof(io->tail) ||
	    !sfc_out_direct_ok(sgl, nents, skip, direct))
		return false;
	io->direct_len = direct;
	io->tail_len = tail;
	return true;
}

struct sfc_ctr_reqctx {
	u8 iv[AES_BLOCK_SIZE];		/* DMA-mapped */
	dma_addr_t iv_dma;
	struct sfc_io io;
	struct sfc_req r;
	struct skcipher_request *req;
	bool decrypt;
	u8 pad;				/* zeroes after the text */
};

/*
 * Associated data up to this length is copied to the header. rfc4106() and
 * rfc4309() (IPsec) pass it in a separate buffer of 8 or 12 bytes: in place,
 * mapping that for the device to write takes a swiotlb slot per request, and
 * there are only 512.
 */
#define SFC_AAD_COPY	32

/* DMA-mapped parameters of an AEAD request */
struct sfc_aead_hdr {
	u8 iv[AES_BLOCK_SIZE];
	__be64 alen;			/* GCM: AAD and plaintext lengths, */
	__be64 plen;			/* in bytes */
	__be64 taglen;			/* decryption: tag length, */
	u8 tag[SFC_AEAD_TAG_SIZE];	/* and expected tag */
	u8 b0[AES_BLOCK_SIZE];		/* CCM: B0 block, */
	__be16 calen;			/* followed by the AAD length */
	u8 aad[SFC_AAD_COPY];		/* short AAD, copied */
};

struct sfc_aead_reqctx {
	struct sfc_aead_hdr hdr;
	dma_addr_t hdr_dma;
	struct sfc_io io;
	struct sfc_req r;
	struct aead_request *req;
	u32 ptext_len;
	u32 skip;			/* AAD in front of the text in io.src */
	struct scatterlist src_sg[2], dst_sg[2];
	bool decrypt, ccm;
	u8 authsize;
	u8 pad;				/* CCM encryption: zeroes after the text */
	/* must be last: the fallback's request context follows */
	struct aead_request fbreq;
};

static inline gfp_t sfc_gfp(struct crypto_async_request *base)
{
	return (base->flags & CRYPTO_TFM_REQ_MAY_SLEEP) ? GFP_KERNEL : GFP_ATOMIC;
}

/*
 * Whether mapping @sgl for the device to write is safe: unmapping it
 * invalidates every cache line it touches. In a line it shares with
 * something else, that drops what another CPU has written there since the
 * mapping, such as the end of the TLS record in front of this one. This
 * holds for an in-place source too, mapped whole.
 */
static bool sfc_sg_whole_lines(struct scatterlist *sgl, int nents)
{
	struct scatterlist *sg;
	int i;

	for_each_sg(sgl, sg, nents, i)
		if (!IS_ALIGNED(sg->offset | sg->length, SFC_RX_ALIGN))
			return false;
	return true;
}

/*
 * Map a request: the engine reads @in_len bytes from the start of @src and
 * writes @bounce_len bytes, of which the caller wants @out_len, to @dst from
 * @out_skip on. They go straight to @dst if every RX buffer is aligned there,
 * @force_bounce is not set and @direct_max covers them all; or the whole
 * blocks of the first @direct_max bytes do, and the rest goes to the tail
 * buffer; or else they go to a bounce buffer.
 */
static int sfc_io_map(struct device *dev, struct sfc_io *io,
		      struct scatterlist *src, struct scatterlist *dst,
		      u32 in_len, u32 out_skip, u32 out_len, u32 bounce_len,
		      u32 direct_max, bool force_bounce, gfp_t gfp)
{
	/* every RX buffer a multiple of 64 bytes needs a total that is too */
	bool direct = !force_bounce && direct_max >= out_len &&
		      IS_ALIGNED(out_len, SFC_RX_ALIGN);
	bool tail = out_len >= SFC_TAIL_MIN_LEN;
	int src_n, dst_n;

	*io = (struct sfc_io){ .src = src, .dst = dst, .out = dst };

	src_n = sg_nents_for_len(src, in_len);
	if (src_n < 0)
		return src_n;

	if (src == dst) {
		dst_n = sg_nents_for_len(dst, out_skip + out_len);
		if (dst_n < 0)
			return dst_n;
		io->src_nents = max(src_n, dst_n);
		/*
		 * In place, the engine writes into the source only if all of
		 * it covers whole cache lines; otherwise it only reads it, and
		 * writes to the bounce buffer.
		 */
		if (!(direct || tail) ||
		    !sfc_sg_whole_lines(src, io->src_nents)) {
			io->src_dir = DMA_TO_DEVICE;
			io->src_mapped = dma_map_sg(dev, src, io->src_nents,
						    DMA_TO_DEVICE);
			if (!io->src_mapped)
				return -ENOMEM;
			goto map_buf;
		}
		io->src_dir = DMA_BIDIRECTIONAL;
		io->src_mapped = dma_map_sg(dev, src, io->src_nents, DMA_BIDIRECTIONAL);
		if (!io->src_mapped)
			return -ENOMEM;
		if (direct &&
		    sfc_out_aligned(src, io->src_mapped, out_skip, out_len))
			return 0;
		if (tail && sfc_io_tail_ok(io, src, io->src_mapped, out_skip,
					   direct_max, bounce_len))
			goto map_tail;
	} else {
		if (out_skip)
			io->out = scatterwalk_ffwd(io->out_sg, dst, out_skip);
		dst_n = sg_nents_for_len(io->out, out_len);
		if (dst_n < 0)
			return dst_n;
		io->src_nents = src_n;
		io->src_dir = DMA_TO_DEVICE;
		io->src_mapped = dma_map_sg(dev, src, src_n, DMA_TO_DEVICE);
		if (!io->src_mapped)
			return -ENOMEM;
		if ((direct || tail) && sfc_sg_whole_lines(io->out, dst_n)) {
			io->dst_mapped = dma_map_sg(dev, io->out, dst_n,
						    DMA_FROM_DEVICE);
			if (io->dst_mapped && direct &&
			    sfc_out_aligned(io->out, io->dst_mapped, 0, out_len)) {
				io->dst_nents = dst_n;
				return 0;
			}
			if (io->dst_mapped && tail &&
			    sfc_io_tail_ok(io, io->out, io->dst_mapped, 0,
					   direct_max, bounce_len)) {
				io->dst_nents = dst_n;
				goto map_tail;
			}
			if (io->dst_mapped)
				dma_unmap_sg(dev, io->out, dst_n, DMA_FROM_DEVICE);
			io->dst_mapped = 0;
		}
	}

map_buf:
	io->buf_len = ALIGN(bounce_len, SFC_RX_ALIGN);
	io->buf = kmalloc(io->buf_len, gfp);
	if (!io->buf)
		goto err;
	io->buf_dma = dma_map_single(dev, io->buf, io->buf_len, DMA_FROM_DEVICE);
	if (dma_mapping_error(dev, io->buf_dma)) {
		kfree(io->buf);
		io->buf = NULL;
		goto err;
	}
	return 0;

map_tail:
	if (!io->tail_len)
		return 0;
	io->tail_dma = dma_map_single(dev, io->tail, sizeof(io->tail),
				      DMA_FROM_DEVICE);
	if (!dma_mapping_error(dev, io->tail_dma))
		return 0;
	if (io->dst_nents)
		dma_unmap_sg(dev, io->out, io->dst_nents, DMA_FROM_DEVICE);
err:
	dma_unmap_sg(dev, src, io->src_nents, io->src_dir);
	return -ENOMEM;
}

/* Undo sfc_io_map(), copying @copy_len bytes from the bounce buffer if used */
static void sfc_io_unmap(struct device *dev, struct sfc_io *io, u32 out_skip,
			 u32 copy_len)
{
	dma_unmap_sg(dev, io->src, io->src_nents, io->src_dir);
	if (io->dst_nents)
		dma_unmap_sg(dev, io->out, io->dst_nents, DMA_FROM_DEVICE);
	if (io->buf) {
		dma_unmap_single(dev, io->buf_dma, io->buf_len, DMA_FROM_DEVICE);
		if (copy_len)
			scatterwalk_map_and_copy(io->buf, io->dst, out_skip, copy_len, 1);
		/*
		 * Once copied, it only holds what is now in the destination,
		 * so only clear it when nothing was copied (a failed tag
		 * check leaves unverified plaintext in it). Clearing every
		 * time would cost the whole 2 KiB slab object of a 1420-byte
		 * packet, on every request.
		 */
		if (copy_len)
			kfree(io->buf);
		else
			kfree_sensitive(io->buf);
		io->buf = NULL;
	}
	if (io->tail_len) {
		dma_unmap_single(dev, io->tail_dma, sizeof(io->tail), DMA_FROM_DEVICE);
		if (copy_len > io->direct_len)
			scatterwalk_map_and_copy(io->tail, io->dst,
						 out_skip + io->direct_len,
						 copy_len - io->direct_len, 1);
		memzero_explicit(io->tail, sizeof(io->tail));
		io->tail_len = 0;
	}
}

/*
 * Add the output: @len bytes of the destination from @skip on, or the whole
 * bounce buffer, so that the engine's rounded-up output always fits.
 */
static void sfc_io_rx(struct sfc_rxw *rw, struct sfc_io *io, u32 skip, u32 len)
{
	if (io->buf) {
		/*
		 * Split where the tag cannot start a buffer: the bounce
		 * buffer goes in pieces of at most 16 KiB, and the text can
		 * fill a whole number of them.
		 */
		u32 cut = io->tag_at ? ALIGN_DOWN(io->tag_at - 1, SFC_RX_ALIGN) : 0;

		sfc_rx_buf(rw, io->buf_dma, cut);
		sfc_rx_buf(rw, io->buf_dma + cut, io->buf_len - cut);
		return;
	}
	if (io->direct_len)
		len = io->direct_len;
	if (io->src == io->dst)
		sfc_rx_sg(rw, io->src, io->src_mapped, skip, len);
	else
		sfc_rx_sg(rw, io->out, io->dst_mapped, 0, len);
	if (io->tail_len)
		sfc_rx_buf(rw, io->tail_dma, sizeof(io->tail));
}

/*
 * Whether the engine can have written the request's input: only when it
 * runs in place with its output, or some of it, going straight to the
 * destination (see sfc_req_ops.replay).
 */
static bool sfc_io_input_safe(const struct sfc_io *io)
{
	return io->src != io->dst || io->buf;
}

static int sfc_aes_init_key(struct sfc_aes_ctx *ctx)
{
	ctx->sdev = sfc_dev;
	ctx->key_dma = dma_map_single(ctx->sdev->dev, ctx->key,
				      sizeof(ctx->key) + sizeof(ctx->k0),
				      DMA_TO_DEVICE);
	return dma_mapping_error(ctx->sdev->dev, ctx->key_dma) ? -ENOMEM : 0;
}

static void sfc_aes_exit_key(struct sfc_aes_ctx *ctx)
{
	dma_unmap_single(ctx->sdev->dev, ctx->key_dma,
			 sizeof(ctx->key) + sizeof(ctx->k0), DMA_TO_DEVICE);
	memzero_explicit(ctx->key, sizeof(ctx->key) + sizeof(ctx->k0));
}

static int sfc_aes_set_key(struct sfc_aes_ctx *ctx, const u8 *key,
			   unsigned int keylen, bool gcm)
{
	struct crypto_aes_ctx aes;
	int ret;

	ret = aes_expandkey(&aes, key, keylen);
	if (ret)
		return ret;
	memcpy(ctx->key, key, keylen);
	ctx->keylen = keylen;
	if (gcm) {
		static const u8 zero[AES_BLOCK_SIZE];

		aes_encrypt(&aes, ctx->k0, zero);
	}
	memzero_explicit(&aes, sizeof(aes));
	dma_sync_single_for_device(ctx->sdev->dev, ctx->key_dma,
				   sizeof(ctx->key) + sizeof(ctx->k0),
				   DMA_TO_DEVICE);
	return 0;
}

/* AES-CTR */

static void sfc_ctr_build(struct sfc_req *r, struct sfc_txw *tw, struct sfc_rxw *rw)
{
	struct sfc_ctr_reqctx *rctx = container_of(r, struct sfc_ctr_reqctx, r);
	struct skcipher_request *req = rctx->req;
	struct sfc_aes_ctx *ctx = crypto_skcipher_ctx_dma(crypto_skcipher_reqtfm(req));
	u32 len = ALIGN(req->cryptlen, AES_BLOCK_SIZE);

	sfc_tx_init(tw, SFC_CT_AES_CTR, rctx->decrypt, len);
	sfc_tx_buf(tw, ctx->key_dma, ctx->keylen, SFC_BUF_AES_KEY);
	sfc_tx_buf(tw, rctx->iv_dma, AES_BLOCK_SIZE, SFC_BUF_AES_IV);
	sfc_tx_sg(tw, rctx->io.src, rctx->io.src_mapped, 0, req->cryptlen,
		  SFC_BUF_PAYLOAD);
	if (rctx->pad)
		sfc_tx_buf(tw, ctx->sdev->zero_dma, rctx->pad, SFC_BUF_PAYLOAD);

	sfc_io_rx(rw, &rctx->io, 0, req->cryptlen);
}

/* add @blocks to the 128-bit big-endian counter */
static void sfc_ctr_add(u8 *ctr, u32 blocks)
{
	u64 hi = get_unaligned_be64(ctr), lo = get_unaligned_be64(ctr + 8);

	if (lo + blocks < lo)
		hi++;
	put_unaligned_be64(hi, ctr);
	put_unaligned_be64(lo + blocks, ctr + 8);
}

static void sfc_ctr_done(struct sfc_req *r, u32 rdes3, int err)
{
	struct sfc_ctr_reqctx *rctx = container_of(r, struct sfc_ctr_reqctx, r);
	struct skcipher_request *req = rctx->req;
	struct device *dev = r->ch->sdev->dev;

	dma_unmap_single(dev, rctx->iv_dma, AES_BLOCK_SIZE, DMA_TO_DEVICE);
	sfc_io_unmap(dev, &rctx->io, 0, err ? 0 : req->cryptlen);
	if (!err)
		sfc_ctr_add(req->iv, DIV_ROUND_UP(req->cryptlen, AES_BLOCK_SIZE));
	skcipher_request_complete(req, err);
}

static bool sfc_ctr_replay(struct sfc_req *r)
{
	return sfc_io_input_safe(&container_of(r, struct sfc_ctr_reqctx, r)->io);
}

static const struct sfc_req_ops sfc_ctr_ops = {
	.name = "ctr",
	.build = sfc_ctr_build,
	.done = sfc_ctr_done,
	.replay = sfc_ctr_replay,
};

static int sfc_ctr_fallback(struct skcipher_request *req, bool decrypt)
{
	struct sfc_aes_ctx *ctx = crypto_skcipher_ctx_dma(crypto_skcipher_reqtfm(req));
	SYNC_SKCIPHER_REQUEST_ON_STACK(subreq, ctx->fb.skcipher);
	int ret;

	skcipher_request_set_sync_tfm(subreq, ctx->fb.skcipher);
	skcipher_request_set_callback(subreq, req->base.flags, NULL, NULL);
	skcipher_request_set_crypt(subreq, req->src, req->dst, req->cryptlen,
				   req->iv);
	ret = decrypt ? crypto_skcipher_decrypt(subreq) :
			crypto_skcipher_encrypt(subreq);
	skcipher_request_zero(subreq);
	return ret;
}

static int sfc_ctr_crypt(struct skcipher_request *req, bool decrypt)
{
	struct sfc_aes_ctx *ctx = crypto_skcipher_ctx_dma(crypto_skcipher_reqtfm(req));
	struct sfc_ctr_reqctx *rctx = skcipher_request_ctx_dma(req);
	struct device *dev = ctx->sdev->dev;
	u32 len = ALIGN(req->cryptlen, AES_BLOCK_SIZE);
	int ret;

	if (!req->cryptlen)
		return 0;
	/* faster in software */
	if (req->cryptlen < SFC_CTR_MIN_LEN && sfc_speed_fallback())
		return sfc_ctr_fallback(req, decrypt);
	/* engine cannot: see SFC_AES_OUT_MAX */
	if ((len > SFC_AES_OUT_MAX && !READ_ONCE(sfc_long_hw)) ||
	    len > SFC_TDES3_PL)
		return sfc_ctr_fallback(req, decrypt);

	rctx->req = req;
	rctx->decrypt = decrypt;
	rctx->pad = sfc_ctr_pad_on() ? len - req->cryptlen : 0;
	memcpy(rctx->iv, req->iv, AES_BLOCK_SIZE);

	ret = sfc_io_map(dev, &rctx->io, req->src, req->dst, req->cryptlen,
			 0, req->cryptlen, len, req->cryptlen, false,
			 sfc_gfp(&req->base));
	if (ret == -ENOMEM)
		return sfc_ctr_fallback(req, decrypt);
	if (ret)
		return ret;
	rctx->iv_dma = dma_map_single(dev, rctx->iv, AES_BLOCK_SIZE, DMA_TO_DEVICE);
	if (dma_mapping_error(dev, rctx->iv_dma)) {
		ret = -ENOMEM;
		goto err_io;
	}

	rctx->r.ops = &sfc_ctr_ops;
	/* the engine counts the zeroes as output too */
	rctx->r.wb_len = req->cryptlen + rctx->pad;
	rctx->r.wb_ct = SFC_CT_AES_CTR;
	rctx->r.backlog = req->base.flags & CRYPTO_TFM_REQ_MAY_BACKLOG;
	ret = sfc_submit(ctx->sdev, &rctx->r, sfc_aes_chan());
	if (ret == -EINPROGRESS)
		return ret;

	dma_unmap_single(dev, rctx->iv_dma, AES_BLOCK_SIZE, DMA_TO_DEVICE);
err_io:
	sfc_io_unmap(dev, &rctx->io, 0, 0);
	if (ret == -ENOSPC && READ_ONCE(sfc_sw_overflow))
		return sfc_ctr_fallback(req, decrypt);
	return ret;
}

static int sfc_ctr_encrypt(struct skcipher_request *req)
{
	return sfc_ctr_crypt(req, false);
}

static int sfc_ctr_decrypt(struct skcipher_request *req)
{
	return sfc_ctr_crypt(req, true);
}

static int sfc_ctr_setkey(struct crypto_skcipher *tfm, const u8 *key,
			  unsigned int keylen)
{
	struct sfc_aes_ctx *ctx = crypto_skcipher_ctx_dma(tfm);
	int ret;

	ret = sfc_aes_set_key(ctx, key, keylen, false);
	if (ret)
		return ret;
	crypto_sync_skcipher_clear_flags(ctx->fb.skcipher, CRYPTO_TFM_REQ_MASK);
	crypto_sync_skcipher_set_flags(ctx->fb.skcipher,
				       crypto_skcipher_get_flags(tfm) &
				       CRYPTO_TFM_REQ_MASK);
	return crypto_sync_skcipher_setkey(ctx->fb.skcipher, key, keylen);
}

static int sfc_ctr_init_tfm(struct crypto_skcipher *tfm)
{
	struct sfc_aes_ctx *ctx = crypto_skcipher_ctx_dma(tfm);
	int ret;

	ctx->fb.skcipher = crypto_alloc_sync_skcipher("ctr(aes)", 0,
						      CRYPTO_ALG_NEED_FALLBACK);
	if (IS_ERR(ctx->fb.skcipher))
		return PTR_ERR(ctx->fb.skcipher);

	ret = sfc_aes_init_key(ctx);
	if (ret) {
		crypto_free_sync_skcipher(ctx->fb.skcipher);
		return ret;
	}
	crypto_skcipher_set_reqsize_dma(tfm, sizeof(struct sfc_ctr_reqctx));
	return 0;
}

static void sfc_ctr_exit_tfm(struct crypto_skcipher *tfm)
{
	struct sfc_aes_ctx *ctx = crypto_skcipher_ctx_dma(tfm);

	sfc_aes_exit_key(ctx);
	crypto_free_sync_skcipher(ctx->fb.skcipher);
}

static struct skcipher_alg sfc_ctr_alg = {
	.base = {
		.cra_name		= "ctr(aes)",
		.cra_driver_name	= "siflower-ce-aes-ctr",
		.cra_priority		= 300,
		.cra_flags		= CRYPTO_ALG_ASYNC |
					  CRYPTO_ALG_KERN_DRIVER_ONLY |
					  CRYPTO_ALG_ALLOCATES_MEMORY |
					  CRYPTO_ALG_NEED_FALLBACK,
		.cra_blocksize		= 1,
		.cra_ctxsize		= sizeof(struct sfc_aes_ctx) + CRYPTO_DMA_PADDING,
		.cra_module		= THIS_MODULE,
	},
	.min_keysize	= AES_MIN_KEY_SIZE,
	.max_keysize	= AES_MAX_KEY_SIZE,
	.ivsize		= AES_BLOCK_SIZE,
	.chunksize	= AES_BLOCK_SIZE,
	.setkey		= sfc_ctr_setkey,
	.encrypt	= sfc_ctr_encrypt,
	.decrypt	= sfc_ctr_decrypt,
	.init		= sfc_ctr_init_tfm,
	.exit		= sfc_ctr_exit_tfm,
};

/* AES-GCM and AES-CCM */

static void sfc_aead_build(struct sfc_req *r, struct sfc_txw *tw, struct sfc_rxw *rw)
{
	struct sfc_aead_reqctx *rctx = container_of(r, struct sfc_aead_reqctx, r);
	struct aead_request *req = rctx->req;
	struct sfc_aes_ctx *ctx = crypto_aead_ctx_dma(crypto_aead_reqtfm(req));
	struct sfc_dev *sdev = ctx->sdev;
	dma_addr_t hdr = rctx->hdr_dma;
	u32 alen = req->assoclen, plen = rctx->ptext_len, pad;

#define HDR(field)	(hdr + offsetof(struct sfc_aead_hdr, field))

	if (!rctx->ccm) {
		sfc_tx_init(tw, SFC_CT_AES_GCM, rctx->decrypt,
			    plen + ALIGN(alen, AES_BLOCK_SIZE));
		sfc_tx_buf(tw, ctx->key_dma, ctx->keylen, SFC_BUF_AES_KEY);
		sfc_tx_buf(tw, HDR(iv), AES_BLOCK_SIZE, SFC_BUF_AES_IV);
		if (rctx->decrypt)
			sfc_tx_buf(tw, HDR(taglen),
				   sizeof(__be64) + SFC_AEAD_TAG_SIZE,
				   SFC_BUF_AEAD_TAG);
		sfc_tx_buf(tw, ctx->key_dma + SFC_K0_OFFSET, AES_BLOCK_SIZE,
			   SFC_BUF_AEAD_K0);
		sfc_tx_buf(tw, HDR(alen), 2 * sizeof(__be64), SFC_BUF_AEAD_EXTRA);
		pad = ALIGN(alen, AES_BLOCK_SIZE) - alen;
	} else {
		sfc_tx_init(tw, SFC_CT_AES_CCM, rctx->decrypt,
			    req->cryptlen + alen + rctx->pad);
		sfc_tx_buf(tw, ctx->key_dma, ctx->keylen, SFC_BUF_AES_KEY);
		sfc_tx_buf(tw, HDR(iv), AES_BLOCK_SIZE, SFC_BUF_AES_IV);
		if (rctx->decrypt) {
			sfc_tx_buf(tw, HDR(taglen), sizeof(__be64), SFC_BUF_AEAD_TAG);
			sfc_tx_buf(tw, HDR(tag), SFC_AEAD_TAG_SIZE, SFC_BUF_AEAD_TAG);
		}
		sfc_tx_buf(tw, HDR(b0), AES_BLOCK_SIZE + (alen ? sizeof(__be16) : 0),
			   SFC_BUF_AEAD_EXTRA);
		/* the AAD is preceded by its 16-bit length in B0's block */
		pad = ALIGN(alen + sizeof(__be16), AES_BLOCK_SIZE) -
		      (alen + sizeof(__be16));
	}
#undef HDR
	sfc_tx_flush(tw);

	if (alen) {
		if (rctx->skip)
			sfc_tx_sg(tw, rctx->io.src, rctx->io.src_mapped, 0, alen,
				  SFC_BUF_AEAD_HEADER);
		else
			sfc_tx_buf(tw, hdr + offsetof(struct sfc_aead_hdr, aad),
				   alen, SFC_BUF_AEAD_HEADER);
		if (pad)
			sfc_tx_buf(tw, sdev->zero_dma, pad, SFC_BUF_AEAD_HEADER);
		sfc_tx_flush(tw);
	}
	sfc_tx_sg(tw, rctx->io.src, rctx->io.src_mapped, rctx->skip, plen,
		  SFC_BUF_PAYLOAD);
	if (rctx->pad)
		sfc_tx_buf(tw, sdev->zero_dma, rctx->pad, SFC_BUF_PAYLOAD);

	/* the engine always writes the tag, after the plaintext on decryption */
	rw->des3 = FIELD_PREP(SFC_RDES3_TL, SFC_AEAD_TAG_SIZE);
	sfc_io_rx(rw, &rctx->io, rctx->skip, plen + SFC_AEAD_TAG_SIZE);
}

static void sfc_aead_done(struct sfc_req *r, u32 rdes3, int err)
{
	struct sfc_aead_reqctx *rctx = container_of(r, struct sfc_aead_reqctx, r);
	struct aead_request *req = rctx->req;
	struct device *dev = r->ch->sdev->dev;
	u32 out_len = rctx->ptext_len + (rctx->decrypt ? 0 : rctx->authsize);

	if (!err && rctx->decrypt && !(rdes3 & SFC_RDES3_WB_VERIFY))
		err = -EBADMSG;

	dma_unmap_single(dev, rctx->hdr_dma, sizeof(rctx->hdr), DMA_TO_DEVICE);
	sfc_io_unmap(dev, &rctx->io, rctx->skip, err ? 0 : out_len);
	aead_request_complete(req, err);
}

static bool sfc_aead_replay(struct sfc_req *r)
{
	return sfc_io_input_safe(&container_of(r, struct sfc_aead_reqctx, r)->io);
}

static const struct sfc_req_ops sfc_aead_ops = {
	.name = "aead",
	.build = sfc_aead_build,
	.done = sfc_aead_done,
	.replay = sfc_aead_replay,
};

static int sfc_aead_sub(struct aead_request *req, struct crypto_aead *tfm,
			bool decrypt)
{
	struct sfc_aead_reqctx *rctx = aead_request_ctx_dma(req);
	struct aead_request *sub = &rctx->fbreq;

	aead_request_set_tfm(sub, tfm);
	aead_request_set_callback(sub, req->base.flags, req->base.complete,
				  req->base.data);
	aead_request_set_crypt(sub, req->src, req->dst, req->cryptlen, req->iv);
	aead_request_set_ad(sub, req->assoclen);
	return decrypt ? crypto_aead_decrypt(sub) : crypto_aead_encrypt(sub);
}

static int sfc_aead_fallback(struct aead_request *req, bool decrypt)
{
	struct sfc_aes_ctx *ctx = crypto_aead_ctx_dma(crypto_aead_reqtfm(req));

	return sfc_aead_sub(req, ctx->fb.aead, decrypt);
}

/*
 * CCM encryption cannot run on the engine, and neither can GCM and CCM
 * decryption with short tags, but their CTR half can: the gcm_base() and
 * ccm_base() templates compute the tag in software and run the CTR through
 * this driver, which sends short ones to software.
 */
static int sfc_aead_split(struct aead_request *req, bool decrypt, bool use)
{
	struct crypto_aead *tfm = crypto_aead_reqtfm(req);
	struct sfc_aes_ctx *ctx = crypto_aead_ctx_dma(tfm);
	unsigned int authsize = decrypt ? crypto_aead_authsize(tfm) : 0;
	u32 plen;

	/* malformed: the software fallback returns the right error */
	if (req->cryptlen < authsize)
		return sfc_aead_fallback(req, decrypt);
	plen = req->cryptlen - authsize;

	/*
	 * Faster in software below CTR's limit (sw_faster=0 overrides): the
	 * CCM encryption split runs 112,752 against 173,600 a second at 16
	 * bytes, 92,448 against 106,640 at 64, and 54,136 against 41,784 at
	 * 256. They cross near 120 bytes.
	 */
	if (!ctx->split || !use ||
	    (plen < SFC_CTR_MIN_LEN && sfc_speed_fallback()))
		return sfc_aead_fallback(req, decrypt);

	/*
	 * With the queue full, a caller that cannot wait gets -ENOSPC, as for
	 * the other modes, or runs in software with sw_overflow. Either way,
	 * not before the tag: done first, it would be wasted on the refused
	 * CTR, which under a flood of IPsec packets halved the rate. Channel
	 * 1 only: the debug aes_chans may send the CTR elsewhere.
	 */
	if (sfc_queue_full(ctx->sdev, SFC_CH_AES) &&
	    !(req->base.flags & CRYPTO_TFM_REQ_MAY_BACKLOG))
		return READ_ONCE(sfc_sw_overflow) ? sfc_aead_fallback(req, decrypt) :
						-ENOSPC;
	return sfc_aead_sub(req, ctx->split, decrypt);
}

/*
 * Engine cannot: GCM text of nine (encryption) or ten (decryption) whole
 * blocks and up to half of one. Now and then an encryption of 145 to 152
 * bytes stalls every channel, and a decryption of 161 to 168 bytes loses
 * its tag and leaves the engine failing the next packets until a reset
 * ("GCM encryption of 145 to 152 bytes of text" and "GCM decryption of 161
 * to 168 bytes of text" in sf21-crypto-engine.md).
 */
static bool sfc_gcm_window(u32 plen, bool decrypt)
{
	u32 whole = (decrypt ? 10 : 9) * AES_BLOCK_SIZE;

	return plen > whole && plen <= whole + AES_BLOCK_SIZE / 2 &&
	       !READ_ONCE(sfc_gcm_window_hw);
}

/* B0 as built by crypto/ccm.c */
static int sfc_ccm_b0(struct aead_request *req, u32 plen, u8 *b0)
{
	unsigned int l = req->iv[0] + 1, msglen = plen;
	__be32 data;

	memcpy(b0, req->iv, AES_BLOCK_SIZE);
	b0[0] |= 8 * ((crypto_aead_authsize(crypto_aead_reqtfm(req)) - 2) / 2);
	if (req->assoclen)
		b0[0] |= BIT(6);

	memset(b0 + AES_BLOCK_SIZE - l, 0, l);
	if (l < 4 && msglen > (1U << (8 * l)))
		return -EOVERFLOW;
	data = cpu_to_be32(msglen);
	l = min(l, 4U);
	memcpy(b0 + AES_BLOCK_SIZE - l, (u8 *)&data + 4 - l, l);
	return 0;
}

static int sfc_aead_crypt(struct aead_request *req, bool decrypt, bool ccm)
{
	struct crypto_aead *tfm = crypto_aead_reqtfm(req);
	struct sfc_aes_ctx *ctx = crypto_aead_ctx_dma(tfm);
	struct sfc_aead_reqctx *rctx = aead_request_ctx_dma(req);
	struct sfc_aead_hdr *hdr = &rctx->hdr;
	struct device *dev = ctx->sdev->dev;
	unsigned int authsize = crypto_aead_authsize(tfm);
	struct scatterlist *src, *dst;
	bool enc_hw, bounce;
	u32 plen, total;
	int ret;

	if (ccm && (req->iv[0] < 1 || req->iv[0] > 7))
		return -EINVAL;

	/*
	 * Engine cannot: CCM encryption now and then aborts, even with nothing
	 * else on the engine ("CCM encryption"). CCM decryption has not, so
	 * it stays on the engine.
	 */
	enc_hw = ccm && !decrypt;
	if (enc_hw && !READ_ONCE(sfc_ccm_enc_hw))
		return sfc_aead_split(req, false, READ_ONCE(sfc_ccm_split));

	/*
	 * Shorter tags are the first bytes of the full one (CCM's B0 gives
	 * the length): on encryption the engine writes all 16 and the driver
	 * keeps only these. It checks only full-size tags, and what it writes
	 * on decryption is not the tag to compare ("What the engine needs from
	 * every packet"): shorter ones go through the split, which decrypts
	 * with the engine's CTR and computes the tag in software.
	 */
	if (decrypt && authsize != SFC_AEAD_TAG_SIZE)
		return sfc_aead_split(req, true, READ_ONCE(sfc_tag_split));
	/* malformed: the software fallback returns the right error */
	if (decrypt && req->cryptlen < authsize)
		return sfc_aead_fallback(req, decrypt);
	plen = req->cryptlen - (decrypt ? authsize : 0);
	/*
	 * Engine cannot: 1 to 8 bytes of text stall the channel every time
	 * ("GCM and CCM text of 1 to 8 bytes"). No text at all is not tried.
	 */
	if (plen <= AES_BLOCK_SIZE / 2)
		return sfc_aead_fallback(req, decrypt);
	/* faster in software */
	if (plen < (ccm ? SFC_CCM_MIN_LEN : SFC_GCM_MIN_LEN) &&
	    sfc_speed_fallback())
		return sfc_aead_fallback(req, decrypt);
	/* engine cannot: see sfc_gcm_window() */
	if (!ccm && sfc_gcm_window(plen, decrypt))
		return sfc_aead_fallback(req, decrypt);
	/* engine cannot: see SFC_AES_OUT_MAX, and the 20-bit packet length */
	total = req->assoclen + plen + 2 * AES_BLOCK_SIZE;
	if ((plen + SFC_AEAD_TAG_SIZE > SFC_AES_OUT_MAX &&
	     !READ_ONCE(sfc_long_hw)) ||
	    total > SFC_TDES3_PL || total < req->assoclen)
		return sfc_aead_fallback(req, decrypt);
	/*
	 * Not supported here: the CCM header carries only the two-byte form
	 * of the associated data length (RFC 3610), which ends below 0xff00.
	 */
	if (ccm && req->assoclen >= 0xff00)
		return sfc_aead_fallback(req, decrypt);

	rctx->req = req;
	rctx->decrypt = decrypt;
	rctx->ccm = ccm;
	rctx->authsize = authsize;
	rctx->ptext_len = plen;
	/*
	 * CCM encryption: the text padded with zeroes to whole blocks, as for
	 * CTR. Unpadded, the engine now and then stalls, or writes a wrong
	 * last partial block. It takes the text length from B0: it reads the
	 * zeroes but writes and reports only the text and the tag.
	 */
	rctx->pad = enc_hw ? ALIGN(plen, AES_BLOCK_SIZE) - plen : 0;
	memset(hdr, 0, sizeof(*hdr));

	if (ccm) {
		ret = sfc_ccm_b0(req, plen, hdr->b0);
		if (ret)
			return ret;
		hdr->calen = cpu_to_be16(req->assoclen);
		memcpy(hdr->iv, req->iv, AES_BLOCK_SIZE);
		/* the counter starts at zero, as in crypto/ccm.c */
		memset(hdr->iv + AES_BLOCK_SIZE - 1 - req->iv[0], 0, req->iv[0] + 1);
	} else {
		memcpy(hdr->iv, req->iv, GCM_AES_IV_SIZE);
		hdr->alen = cpu_to_be64(req->assoclen);
		hdr->plen = cpu_to_be64(plen);
	}
	if (decrypt) {
		hdr->taglen = cpu_to_be64(authsize);
		scatterwalk_map_and_copy(hdr->tag, req->src, req->assoclen + plen,
					 authsize, 0);
	}

	/*
	 * The engine writes the tag after the output on decryption too, so
	 * the destination has no room for it: bounce then, or send the tag to
	 * the tail buffer. The tag must not start an RX buffer: when the text
	 * exactly filled a descriptor, the engine wrote the tag past the end
	 * of that descriptor's buffers and ended the packet there. So the
	 * tail buffer always gets the last byte of text (and the whole block
	 * it is in) too, and a bounce buffer is split around it (tag_at).
	 *
	 * An aborted CCM encryption writes its output into the next request's
	 * buffers: in place, that would be the next request's input. So in
	 * place, CCM encryption bounces whole, and a reset can send every
	 * request it catches again.
	 */
	bounce = enc_hw && req->src == req->dst;
	src = req->src;
	dst = req->dst;
	rctx->skip = req->assoclen;
	if (req->assoclen && req->assoclen <= SFC_AAD_COPY) {
		scatterwalk_map_and_copy(hdr->aad, req->src, 0, req->assoclen, 0);
		src = scatterwalk_ffwd(rctx->src_sg, req->src, req->assoclen);
		dst = req->src == req->dst ? src :
		      scatterwalk_ffwd(rctx->dst_sg, req->dst, req->assoclen);
		rctx->skip = 0;
	}
	ret = sfc_io_map(dev, &rctx->io, src, dst,
			 rctx->skip + plen, rctx->skip,
			 plen + (decrypt ? 0 : authsize), plen + SFC_AEAD_TAG_SIZE,
			 bounce ? 0 : plen - 1, decrypt || bounce,
			 sfc_gfp(&req->base));
	/* out of swiotlb or memory: the software needs neither */
	if (ret == -ENOMEM)
		return sfc_aead_fallback(req, decrypt);
	if (ret)
		return ret;
	rctx->io.tag_at = plen;
	rctx->hdr_dma = dma_map_single(dev, hdr, sizeof(*hdr), DMA_TO_DEVICE);
	if (dma_mapping_error(dev, rctx->hdr_dma)) {
		ret = -ENOMEM;
		goto err_io;
	}

	rctx->r.ops = &sfc_aead_ops;
	rctx->r.wb_len = plen + SFC_AEAD_TAG_SIZE;	/* the tag is written either way */
	rctx->r.wb_ct = ccm ? SFC_CT_AES_CCM : SFC_CT_AES_GCM;
	rctx->r.backlog = req->base.flags & CRYPTO_TFM_REQ_MAY_BACKLOG;
	ret = sfc_submit(ctx->sdev, &rctx->r, sfc_aes_chan());
	if (ret == -EINPROGRESS)
		return ret;

	dma_unmap_single(dev, rctx->hdr_dma, sizeof(*hdr), DMA_TO_DEVICE);
err_io:
	sfc_io_unmap(dev, &rctx->io, 0, 0);
	if (ret == -ENOSPC && READ_ONCE(sfc_sw_overflow))
		return sfc_aead_fallback(req, decrypt);
	return ret;
}

static int sfc_gcm_encrypt(struct aead_request *req)
{
	return sfc_aead_crypt(req, false, false);
}

static int sfc_gcm_decrypt(struct aead_request *req)
{
	return sfc_aead_crypt(req, true, false);
}

static int sfc_ccm_encrypt(struct aead_request *req)
{
	return sfc_aead_crypt(req, false, true);
}

static int sfc_ccm_decrypt(struct aead_request *req)
{
	return sfc_aead_crypt(req, true, true);
}

static int sfc_aead_setkey(struct crypto_aead *tfm, const u8 *key,
			   unsigned int keylen, bool gcm)
{
	struct sfc_aes_ctx *ctx = crypto_aead_ctx_dma(tfm);
	int ret;

	ret = sfc_aes_set_key(ctx, key, keylen, gcm);
	if (ret)
		return ret;
	crypto_aead_clear_flags(ctx->fb.aead, CRYPTO_TFM_REQ_MASK);
	crypto_aead_set_flags(ctx->fb.aead,
			      crypto_aead_get_flags(tfm) & CRYPTO_TFM_REQ_MASK);
	ret = crypto_aead_setkey(ctx->fb.aead, key, keylen);
	if (ret || !ctx->split)
		return ret;
	crypto_aead_clear_flags(ctx->split, CRYPTO_TFM_REQ_MASK);
	crypto_aead_set_flags(ctx->split,
			      crypto_aead_get_flags(tfm) & CRYPTO_TFM_REQ_MASK);
	return crypto_aead_setkey(ctx->split, key, keylen);
}

static int sfc_gcm_setkey(struct crypto_aead *tfm, const u8 *key,
			  unsigned int keylen)
{
	return sfc_aead_setkey(tfm, key, keylen, true);
}

static int sfc_ccm_setkey(struct crypto_aead *tfm, const u8 *key,
			  unsigned int keylen)
{
	return sfc_aead_setkey(tfm, key, keylen, false);
}

static int sfc_aead_setauthsize(struct crypto_aead *tfm, unsigned int authsize)
{
	struct sfc_aes_ctx *ctx = crypto_aead_ctx_dma(tfm);
	int ret;

	ret = crypto_aead_setauthsize(ctx->fb.aead, authsize);
	if (ret || !ctx->split)
		return ret;
	return crypto_aead_setauthsize(ctx->split, authsize);
}

/*
 * gcm_base() and ccm_base() are found only by their driver names, which
 * name the driver of each part: "ccm_base(siflower-ce-aes-ctr,cbcmac(aes))"
 * would match no instance, and its creation would fail as a duplicate of
 * the first one.
 */
static void sfc_split_init(struct sfc_aes_ctx *ctx, bool gcm,
			   unsigned int *reqsize)
{
	char name[CRYPTO_MAX_ALG_NAME];
	struct crypto_ahash *mac;
	struct crypto_aead *split;
	int n;

	mac = crypto_alloc_ahash(gcm ? "ghash" : "cbcmac(aes)", 0,
				 CRYPTO_ALG_ASYNC);
	if (IS_ERR(mac))
		return;
	n = snprintf(name, sizeof(name), "%s(%s,%s)",
		     gcm ? "gcm_base" : "ccm_base",
		     sfc_ctr_alg.base.cra_driver_name,
		     crypto_ahash_driver_name(mac));
	crypto_free_ahash(mac);
	if (n >= sizeof(name))
		return;

	split = crypto_alloc_aead(name, 0, 0);
	if (IS_ERR(split))
		return;
	ctx->split = split;
	*reqsize = max(*reqsize, crypto_aead_reqsize(split));
}

static int sfc_aead_init_tfm(struct crypto_aead *tfm)
{
	struct sfc_aes_ctx *ctx = crypto_aead_ctx_dma(tfm);
	unsigned int reqsize;
	int ret;

	ctx->fb.aead = crypto_alloc_aead(crypto_tfm_alg_name(crypto_aead_tfm(tfm)), 0,
					 CRYPTO_ALG_NEED_FALLBACK | CRYPTO_ALG_ASYNC);
	if (IS_ERR(ctx->fb.aead))
		return PTR_ERR(ctx->fb.aead);

	reqsize = crypto_aead_reqsize(ctx->fb.aead);

	/* without it, what would use it runs all in software */
	ctx->split = NULL;
	if (!strcmp(crypto_tfm_alg_name(crypto_aead_tfm(tfm)), "ccm(aes)"))
		sfc_split_init(ctx, false, &reqsize);
	else if (!strcmp(crypto_tfm_alg_name(crypto_aead_tfm(tfm)), "gcm(aes)"))
		sfc_split_init(ctx, true, &reqsize);

	ret = sfc_aes_init_key(ctx);
	if (ret) {
		if (ctx->split)
			crypto_free_aead(ctx->split);
		crypto_free_aead(ctx->fb.aead);
		return ret;
	}
	crypto_aead_set_reqsize_dma(tfm, sizeof(struct sfc_aead_reqctx) + reqsize);
	return 0;
}

static void sfc_aead_exit_tfm(struct crypto_aead *tfm)
{
	struct sfc_aes_ctx *ctx = crypto_aead_ctx_dma(tfm);

	sfc_aes_exit_key(ctx);
	if (ctx->split)
		crypto_free_aead(ctx->split);
	crypto_free_aead(ctx->fb.aead);
}

#define SFC_AEAD_ALG(_name, _driver, _ivsize, _mode)				\
{										\
	.base = {								\
		.cra_name		= _name,				\
		.cra_driver_name	= _driver,				\
		.cra_priority		= 300,					\
		.cra_flags		= CRYPTO_ALG_ASYNC |			\
					  CRYPTO_ALG_KERN_DRIVER_ONLY |		\
					  CRYPTO_ALG_ALLOCATES_MEMORY |		\
					  CRYPTO_ALG_NEED_FALLBACK,		\
		.cra_blocksize		= 1,					\
		.cra_ctxsize		= sizeof(struct sfc_aes_ctx) +		\
					  CRYPTO_DMA_PADDING,			\
		.cra_module		= THIS_MODULE,				\
	},									\
	.ivsize		= _ivsize,						\
	.maxauthsize	= SFC_AEAD_TAG_SIZE,					\
	.setkey		= sfc_##_mode##_setkey,					\
	.setauthsize	= sfc_aead_setauthsize,					\
	.encrypt	= sfc_##_mode##_encrypt,				\
	.decrypt	= sfc_##_mode##_decrypt,				\
	.init		= sfc_aead_init_tfm,					\
	.exit		= sfc_aead_exit_tfm,					\
}

static struct aead_alg sfc_aead_algs[] = {
	SFC_AEAD_ALG("gcm(aes)", "siflower-ce-aes-gcm", GCM_AES_IV_SIZE, gcm),
	SFC_AEAD_ALG("ccm(aes)", "siflower-ce-aes-ccm", AES_BLOCK_SIZE, ccm),
};

int sfc_aes_register(void)
{
	int ret;

	BUILD_BUG_ON(offsetof(struct sfc_aead_hdr, plen) !=
		     offsetof(struct sfc_aead_hdr, alen) + sizeof(__be64));
	BUILD_BUG_ON(offsetof(struct sfc_aead_hdr, tag) !=
		     offsetof(struct sfc_aead_hdr, taglen) + sizeof(__be64));
	BUILD_BUG_ON(offsetof(struct sfc_aead_hdr, calen) !=
		     offsetof(struct sfc_aead_hdr, b0) + AES_BLOCK_SIZE);
	BUILD_BUG_ON(SFC_K0_OFFSET != offsetof(struct sfc_aes_ctx, key) +
		     AES_MAX_KEY_SIZE);

	ret = crypto_register_skcipher(&sfc_ctr_alg);
	if (ret)
		return ret;
	ret = crypto_register_aeads(sfc_aead_algs, ARRAY_SIZE(sfc_aead_algs));
	if (ret)
		crypto_unregister_skcipher(&sfc_ctr_alg);
	return ret;
}

void sfc_aes_unregister(void)
{
	crypto_unregister_aeads(sfc_aead_algs, ARRAY_SIZE(sfc_aead_algs));
	crypto_unregister_skcipher(&sfc_ctr_alg);
}
