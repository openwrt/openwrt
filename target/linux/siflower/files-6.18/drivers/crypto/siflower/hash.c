// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 crypto engine: MD5, SHA-1 and SHA-2
 *
 * The crypto API keeps partial blocks (CRYPTO_AHASH_ALG_BLOCK_ONLY), so
 * update() only sees whole blocks, and the driver only keeps the hash state
 * in the format the engine reads and writes it in.
 *
 * Every request to the engine costs a round trip of about 16 us, so short
 * ones are faster in software: they go to the software implementation, on
 * the same state, through the generic core state format.
 */

#include <linux/unaligned.h>
#include <crypto/md5.h>
#include <crypto/sha1.h>
#include <crypto/sha2.h>
#include <crypto/internal/hash.h>

#include "sf21-crypto.h"

/*
 * Longest stretch of data in one packet, leaving room for the padding. The
 * PL field has 20 bits, but only packets of up to 64 KiB have been tested
 * (AF_ALG hands a hash over in pieces of 16 pages); longer requests go as
 * several packets, at about 2% of the speed.
 */
#define SFC_HASH_CHUNK		(64 * 1024)

/* largest exported state (SHA-512: 8 words and a 128-bit byte count) */
#define SFC_HASH_STATE_MAX	96

struct sfc_hash_alg {
	struct ahash_alg alg;
	u8 ct;			/* engine algorithm */
	u8 chan;		/* the channel it runs on */
	u8 words;		/* state words */
	u8 word_size;		/* 4 or 8 bytes */
	u8 offset;		/* state offset in the engine's buffer */
	bool le;		/* MD5: little-endian words and length */
	u16 sw_max;		/* shorter requests go to software */
	const void *iv;		/* initial state words */
};

struct sfc_hash_reqctx {
	/* the engine reads and writes the state here; one whole cache line */
	u8 state[SFC_RX_ALIGN];
	/* the state the current packet starts from, to send it again */
	u8 start[SFC_RX_ALIGN];
	/* final padding, read by the engine */
	u8 pad[2 * SHA512_BLOCK_SIZE];
	u64 count_lo, count_hi;		/* bytes hashed before this request */
	dma_addr_t state_dma, pad_dma;
	struct ahash_request *req;
	int src_nents, src_mapped;
	u32 total;			/* bytes to hash in this request */
	u32 off, chunk;			/* progress, bytes in the current packet */
	u32 rem;			/* update(): bytes left to the crypto API */
	u32 padlen;
	bool final;
	struct sfc_req r;
};

struct sfc_hash_ctx {
	struct sfc_dev *sdev;
	struct crypto_shash *sw;
};

static const struct sfc_hash_alg *sfc_hash_alg(struct crypto_ahash *tfm)
{
	return container_of(crypto_ahash_alg(tfm), struct sfc_hash_alg, alg);
}

static u32 sfc_hash_state_len(const struct sfc_hash_alg *ha)
{
	return ha->offset + ha->words * ha->word_size;
}

/* length of the message length field in the padding */
static u32 sfc_hash_len_size(const struct sfc_hash_alg *ha)
{
	return ha->word_size * 2;
}

static u64 sfc_hash_get_word(const struct sfc_hash_alg *ha, const u8 *p)
{
	if (ha->word_size == 8)
		return get_unaligned_be64(p);
	return ha->le ? get_unaligned_le32(p) : get_unaligned_be32(p);
}

static void sfc_hash_put_word(const struct sfc_hash_alg *ha, u8 *p, u64 v)
{
	if (ha->word_size == 8)
		put_unaligned_be64(v, p);
	else if (ha->le)
		put_unaligned_le32(v, p);
	else
		put_unaligned_be32(v, p);
}

static int sfc_hash_init(struct ahash_request *req)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	const struct sfc_hash_alg *ha = sfc_hash_alg(tfm);
	struct sfc_hash_reqctx *rctx = ahash_request_ctx_dma(req);
	unsigned int i;

	memset(rctx->state, 0, sizeof(rctx->state));
	for (i = 0; i < ha->words; i++) {
		u64 v = ha->word_size == 8 ? ((const u64 *)ha->iv)[i] :
					     ((const u32 *)ha->iv)[i];

		sfc_hash_put_word(ha, rctx->state + ha->offset + i * ha->word_size, v);
	}
	rctx->count_lo = rctx->count_hi = 0;
	return 0;
}

/*
 * Exported state: the state words in CPU byte order followed by the byte
 * count, as the generic implementations export their core state
 * (struct md5_ctx, sha1_ctx, __sha256_ctx and __sha512_ctx up to buf).
 */
static unsigned int sfc_hash_statesize(const struct sfc_hash_alg *ha)
{
	return ALIGN(ha->words * ha->word_size, 8) +
	       (ha->word_size == 8 ? 2 : 1) * sizeof(u64);
}

static int sfc_hash_export(struct ahash_request *req, void *out)
{
	const struct sfc_hash_alg *ha = sfc_hash_alg(crypto_ahash_reqtfm(req));
	struct sfc_hash_reqctx *rctx = ahash_request_ctx_dma(req);
	u8 *p = out;
	unsigned int i;

	for (i = 0; i < ha->words; i++) {
		u64 v = sfc_hash_get_word(ha, rctx->state + ha->offset +
					  i * ha->word_size);

		if (ha->word_size == 8)
			put_unaligned(v, (u64 *)p);
		else
			put_unaligned((u32)v, (u32 *)p);
		p += ha->word_size;
	}
	p = (u8 *)out + ALIGN(ha->words * ha->word_size, 8);
	put_unaligned(rctx->count_lo, (u64 *)p);
	if (ha->word_size == 8)
		put_unaligned(rctx->count_hi, (u64 *)(p + sizeof(u64)));
	return 0;
}

static int sfc_hash_import(struct ahash_request *req, const void *in)
{
	const struct sfc_hash_alg *ha = sfc_hash_alg(crypto_ahash_reqtfm(req));
	struct sfc_hash_reqctx *rctx = ahash_request_ctx_dma(req);
	const u8 *p = in;
	unsigned int i;

	memset(rctx->state, 0, sizeof(rctx->state));
	for (i = 0; i < ha->words; i++) {
		u64 v = ha->word_size == 8 ? get_unaligned((const u64 *)p) :
					     get_unaligned((const u32 *)p);

		sfc_hash_put_word(ha, rctx->state + ha->offset + i * ha->word_size, v);
		p += ha->word_size;
	}
	p = (const u8 *)in + ALIGN(ha->words * ha->word_size, 8);
	rctx->count_lo = get_unaligned((const u64 *)p);
	rctx->count_hi = ha->word_size == 8 ?
			 get_unaligned((const u64 *)(p + sizeof(u64))) : 0;
	return 0;
}

static void sfc_hash_build(struct sfc_req *r, struct sfc_txw *tw, struct sfc_rxw *rw)
{
	struct sfc_hash_reqctx *rctx = container_of(r, struct sfc_hash_reqctx, r);
	struct ahash_request *req = rctx->req;
	const struct sfc_hash_alg *ha = sfc_hash_alg(crypto_ahash_reqtfm(req));
	bool pad = rctx->final && rctx->off + rctx->chunk == rctx->total;

	sfc_tx_init(tw, ha->ct, false, rctx->chunk + (pad ? rctx->padlen : 0));
	sfc_tx_buf(tw, rctx->state_dma, sfc_hash_state_len(ha), SFC_BUF_HASH_INIT);
	if (rctx->chunk)
		sfc_tx_sg(tw, req->src, rctx->src_mapped, rctx->off, rctx->chunk,
			  SFC_BUF_PAYLOAD);
	if (pad)
		sfc_tx_buf(tw, rctx->pad_dma, rctx->padlen, SFC_BUF_PAYLOAD);

	sfc_rx_buf(rw, rctx->state_dma, sfc_hash_state_len(ha));
}

#ifdef CONFIG_CRYPTO_DEV_SIFLOWER_DEBUG
/*
 * Debugging: run SHA-1 or SHA-384/512 on another channel, to time the
 * engine with two channels busy.
 */
static unsigned int sfc_sha1_chan = SFC_CH_SHA;
module_param_named(sha1_chan, sfc_sha1_chan, uint, 0644);
MODULE_PARM_DESC(sha1_chan, "channel for SHA-1 (0 to 3, default 0)");

static unsigned int sfc_sha512_chan = SFC_CH_SHA;
module_param_named(sha512_chan, sfc_sha512_chan, uint, 0644);
MODULE_PARM_DESC(sha512_chan, "channel for SHA-384 and SHA-512 (0 to 3, default 0)");

static unsigned int sfc_hash_chan(const struct sfc_hash_alg *ha)
{
	unsigned int chan = ha->chan;

	if (ha->ct == SFC_CT_SHA1)
		chan = READ_ONCE(sfc_sha1_chan);
	else if (ha->ct == SFC_CT_SHA512)
		chan = READ_ONCE(sfc_sha512_chan);
	return chan < SFC_NUM_CH ? chan : ha->chan;
}
#else
#define sfc_hash_chan(ha)	((ha)->chan)
#endif

static int sfc_hash_next(struct sfc_hash_reqctx *rctx)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(rctx->req);
	struct sfc_hash_ctx *ctx = crypto_ahash_ctx(tfm);
	const struct sfc_hash_alg *ha = sfc_hash_alg(tfm);

	rctx->chunk = min_t(u32, rctx->total - rctx->off, SFC_HASH_CHUNK);
	rctx->r.wb_len = 0;	/* only the packet boundaries are checked */
	/* never refuse the rest of a request already started */
	rctx->r.backlog = rctx->off ||
			  (rctx->req->base.flags & CRYPTO_TFM_REQ_MAY_BACKLOG);
	return sfc_submit(ctx->sdev, &rctx->r, sfc_hash_chan(ha));
}

static void sfc_hash_unmap(struct device *dev, struct sfc_hash_reqctx *rctx)
{
	dma_unmap_single(dev, rctx->state_dma, sizeof(rctx->state),
			 DMA_BIDIRECTIONAL);
	if (rctx->src_nents)
		dma_unmap_sg(dev, rctx->req->src, rctx->src_nents, DMA_TO_DEVICE);
	if (rctx->final)
		dma_unmap_single(dev, rctx->pad_dma, rctx->padlen, DMA_TO_DEVICE);
}

static void sfc_hash_done(struct sfc_req *r, u32 rdes3, int err)
{
	struct sfc_hash_reqctx *rctx = container_of(r, struct sfc_hash_reqctx, r);
	struct ahash_request *req = rctx->req;
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	const struct sfc_hash_alg *ha = sfc_hash_alg(tfm);

	if (!err) {
		rctx->off += rctx->chunk;
		if (rctx->off < rctx->total) {
			struct device *dev = r->ch->sdev->dev;

			/* the state stays mapped for the next packet */
			dma_sync_single_for_cpu(dev, rctx->state_dma,
						sizeof(rctx->state),
						DMA_BIDIRECTIONAL);
			memcpy(rctx->start, rctx->state, sizeof(rctx->start));
			dma_sync_single_for_device(dev, rctx->state_dma,
						   sizeof(rctx->state),
						   DMA_BIDIRECTIONAL);
			err = sfc_hash_next(rctx);
			if (err == -EINPROGRESS)
				return;
		}
	}

	sfc_hash_unmap(r->ch->sdev->dev, rctx);
	if (!err) {
		rctx->count_lo += rctx->total;
		if (rctx->count_lo < rctx->total)
			rctx->count_hi++;
		if (rctx->final)
			memcpy(req->result, rctx->state + ha->offset,
			       crypto_ahash_digestsize(tfm));
	}
	/* update() returns the number of bytes it left to the crypto API */
	ahash_request_complete(req, err ?: (rctx->final ? 0 : rctx->rem));
}

/*
 * The engine writes the new state over the one it read: put back the state
 * the packet started from. The engine is quiet by now (sfc_req_ops.replay).
 */
static bool sfc_hash_replay(struct sfc_req *r)
{
	struct sfc_hash_reqctx *rctx = container_of(r, struct sfc_hash_reqctx, r);
	struct device *dev = r->ch->sdev->dev;

	dma_sync_single_for_cpu(dev, rctx->state_dma, sizeof(rctx->state),
				DMA_BIDIRECTIONAL);
	memcpy(rctx->state, rctx->start, sizeof(rctx->state));
	dma_sync_single_for_device(dev, rctx->state_dma, sizeof(rctx->state),
				   DMA_BIDIRECTIONAL);
	return true;
}

static const struct sfc_req_ops sfc_hash_ops = {
	.name = "hash",
	.build = sfc_hash_build,
	.done = sfc_hash_done,
	.replay = sfc_hash_replay,
};

static void sfc_hash_make_pad(const struct sfc_hash_alg *ha,
			      struct sfc_hash_reqctx *rctx, unsigned int bs)
{
	u32 lsize = sfc_hash_len_size(ha);
	u64 lo = rctx->count_lo + rctx->total;
	u64 hi = rctx->count_hi + (lo < rctx->total);
	u32 index = lo & (bs - 1);
	u32 n = index < bs - lsize ? bs - lsize - index : 2 * bs - lsize - index;

	/* message length in bits */
	hi = (hi << 3) | (lo >> 61);
	lo <<= 3;

	memset(rctx->pad, 0, n);
	rctx->pad[0] = 0x80;
	if (ha->le) {
		put_unaligned_le64(lo, rctx->pad + n);
	} else if (lsize == 16) {
		put_unaligned_be64(hi, rctx->pad + n);
		put_unaligned_be64(lo, rctx->pad + n + 8);
	} else {
		put_unaligned_be64(lo, rctx->pad + n);
	}
	rctx->padlen = n + lsize;
}

static int sfc_hash_start(struct ahash_request *req, u32 total, u32 rem, bool final)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	const struct sfc_hash_alg *ha = sfc_hash_alg(tfm);
	struct sfc_hash_ctx *ctx = crypto_ahash_ctx(tfm);
	struct sfc_hash_reqctx *rctx = ahash_request_ctx_dma(req);
	struct device *dev = ctx->sdev->dev;
	int ret;

	rctx->req = req;
	rctx->total = total;
	rctx->rem = rem;
	rctx->off = 0;
	rctx->final = final;
	rctx->src_nents = 0;

	if (total) {
		ret = sg_nents_for_len(req->src, total);
		if (ret < 0)
			return ret;
		rctx->src_nents = ret;
		rctx->src_mapped = dma_map_sg(dev, req->src, ret, DMA_TO_DEVICE);
		if (!rctx->src_mapped)
			return -ENOMEM;
	}

	memcpy(rctx->start, rctx->state, sizeof(rctx->start));
	rctx->state_dma = dma_map_single(dev, rctx->state, sizeof(rctx->state),
					 DMA_BIDIRECTIONAL);
	if (dma_mapping_error(dev, rctx->state_dma)) {
		ret = -ENOMEM;
		goto err_src;
	}

	if (final) {
		sfc_hash_make_pad(ha, rctx, crypto_ahash_blocksize(tfm));
		rctx->pad_dma = dma_map_single(dev, rctx->pad, rctx->padlen,
					       DMA_TO_DEVICE);
		if (dma_mapping_error(dev, rctx->pad_dma)) {
			ret = -ENOMEM;
			goto err_state;
		}
	}

	rctx->r.ops = &sfc_hash_ops;
	ret = sfc_hash_next(rctx);
	if (ret == -EINPROGRESS)
		return ret;

	if (final)
		dma_unmap_single(dev, rctx->pad_dma, rctx->padlen, DMA_TO_DEVICE);
err_state:
	dma_unmap_single(dev, rctx->state_dma, sizeof(rctx->state),
			 DMA_BIDIRECTIONAL);
err_src:
	if (rctx->src_nents)
		dma_unmap_sg(dev, req->src, rctx->src_nents, DMA_TO_DEVICE);
	return ret;
}

/*
 * Hash the first @n bytes of the request in software, or all of them and
 * finish if @final, continuing from and updating the request's state.
 */
static int sfc_hash_sw(struct ahash_request *req, u32 n, bool final)
{
	struct sfc_hash_ctx *ctx = crypto_ahash_ctx(crypto_ahash_reqtfm(req));
	SHASH_DESC_ON_STACK(desc, ctx->sw);
	unsigned int nbytes = req->nbytes;
	u8 state[SFC_HASH_STATE_MAX];
	int ret;

	desc->tfm = ctx->sw;
	sfc_hash_export(req, state);
	ret = crypto_shash_import_core(desc, state);
	if (ret)
		goto out;

	if (final) {
		ret = shash_ahash_finup(req, desc);
	} else {
		req->nbytes = n;
		ret = shash_ahash_update(req, desc);
		req->nbytes = nbytes;
		if (!ret)
			ret = crypto_shash_export_core(desc, state);
		if (!ret)
			ret = sfc_hash_import(req, state);
		/* update() returns the number of bytes it left to the crypto API */
		if (!ret)
			ret = nbytes - n;
	}
out:
	shash_desc_zero(desc);
	memzero_explicit(state, sizeof(state));
	return ret;
}

static int sfc_hash_update(struct ahash_request *req)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	u32 n = round_down(req->nbytes, crypto_ahash_blocksize(tfm));

	if (n < sfc_hash_alg(tfm)->sw_max && (!n || sfc_speed_fallback()))
		return sfc_hash_sw(req, n, false);
	return sfc_hash_start(req, n, req->nbytes - n, false);
}

static int sfc_hash_finup(struct ahash_request *req)
{
	if (req->nbytes < sfc_hash_alg(crypto_ahash_reqtfm(req))->sw_max &&
	    sfc_speed_fallback())
		return sfc_hash_sw(req, 0, true);
	return sfc_hash_start(req, req->nbytes, 0, true);
}

static int sfc_hash_digest(struct ahash_request *req)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);

	if (req->nbytes < sfc_hash_alg(tfm)->sw_max && sfc_speed_fallback()) {
		struct sfc_hash_ctx *ctx = crypto_ahash_ctx(tfm);
		SHASH_DESC_ON_STACK(desc, ctx->sw);
		int ret;

		desc->tfm = ctx->sw;
		ret = shash_ahash_digest(req, desc);
		shash_desc_zero(desc);
		return ret;
	}
	return sfc_hash_init(req) ?: sfc_hash_finup(req);
}

static int sfc_hash_init_tfm(struct crypto_ahash *tfm)
{
	struct sfc_hash_ctx *ctx = crypto_ahash_ctx(tfm);

	ctx->sdev = sfc_dev;
	ctx->sw = crypto_alloc_shash(crypto_ahash_alg_name(tfm), 0, 0);
	return PTR_ERR_OR_ZERO(ctx->sw);
}

static void sfc_hash_exit_tfm(struct crypto_ahash *tfm)
{
	struct sfc_hash_ctx *ctx = crypto_ahash_ctx(tfm);

	crypto_free_shash(ctx->sw);
}

static const u32 sfc_md5_iv[] = { MD5_H0, MD5_H1, MD5_H2, MD5_H3 };
static const u32 sfc_sha1_iv[] = { SHA1_H0, SHA1_H1, SHA1_H2, SHA1_H3, SHA1_H4 };
static const u32 sfc_sha224_iv[] = {
	SHA224_H0, SHA224_H1, SHA224_H2, SHA224_H3,
	SHA224_H4, SHA224_H5, SHA224_H6, SHA224_H7,
};
static const u32 sfc_sha256_iv[] = {
	SHA256_H0, SHA256_H1, SHA256_H2, SHA256_H3,
	SHA256_H4, SHA256_H5, SHA256_H6, SHA256_H7,
};
static const u64 sfc_sha384_iv[] = {
	SHA384_H0, SHA384_H1, SHA384_H2, SHA384_H3,
	SHA384_H4, SHA384_H5, SHA384_H6, SHA384_H7,
};
static const u64 sfc_sha512_iv[] = {
	SHA512_H0, SHA512_H1, SHA512_H2, SHA512_H3,
	SHA512_H4, SHA512_H5, SHA512_H6, SHA512_H7,
};

#define SFC_HASH_ALG(_name, _ds, _bs, _ct, _chan, _words, _wsize, _off, _le, _iv, _sw) \
{										\
	.alg = {								\
		.init	= sfc_hash_init,					\
		.update	= sfc_hash_update,					\
		.finup	= sfc_hash_finup,					\
		.digest	= sfc_hash_digest,					\
		.export	= sfc_hash_export,					\
		.import	= sfc_hash_import,					\
		.init_tfm = sfc_hash_init_tfm,					\
		.exit_tfm = sfc_hash_exit_tfm,					\
		.halg = {							\
			.digestsize = _ds,					\
			.base = {						\
				.cra_name	 = #_name,			\
				.cra_driver_name = "siflower-ce-" #_name,	\
				.cra_priority	 = 300,				\
				.cra_flags	 = CRYPTO_ALG_ASYNC |		\
						   CRYPTO_ALG_KERN_DRIVER_ONLY | \
						   CRYPTO_ALG_ALLOCATES_MEMORY | \
						   CRYPTO_AHASH_ALG_BLOCK_ONLY,	\
				.cra_blocksize	 = _bs,				\
				.cra_ctxsize	 = sizeof(struct sfc_hash_ctx),	\
				.cra_module	 = THIS_MODULE,			\
			},						\
		},							\
	},									\
	.ct = _ct, .chan = _chan, .words = _words, .word_size = _wsize,		\
	.offset = _off, .le = _le, .iv = _iv, .sw_max = _sw,			\
}

/*
 * The last argument: faster in software below it (tcrypt, one request at
 * a time). The engine takes about 16 us a request whatever its length:
 * SHA-256 at 256 bytes runs at 28 MB/s in software and 16 MB/s on the
 * engine, at 1 KiB 34 MB/s in software and 55 MB/s on the engine.
 * Software MD5 is quick: 136 MB/s at 2 KiB against 97 MB/s on the engine,
 * and 139 against 149 MB/s at 4 KiB.
 */
static struct sfc_hash_alg sfc_hash_algs[] = {
	SFC_HASH_ALG(md5, MD5_DIGEST_SIZE, MD5_BLOCK_SIZE, SFC_CT_MD5,
		     SFC_CH_MD5, 4, 4, 0, true, sfc_md5_iv, 4096),
	/* the engine keeps the SHA-1 state 4 bytes into an 8-byte aligned buffer */
	SFC_HASH_ALG(sha1, SHA1_DIGEST_SIZE, SHA1_BLOCK_SIZE, SFC_CT_SHA1,
		     SFC_CH_SHA, 5, 4, 4, false, sfc_sha1_iv, 512),
	SFC_HASH_ALG(sha224, SHA224_DIGEST_SIZE, SHA224_BLOCK_SIZE, SFC_CT_SHA256,
		     SFC_CH_SHA, 8, 4, 0, false, sfc_sha224_iv, 512),
	SFC_HASH_ALG(sha256, SHA256_DIGEST_SIZE, SHA256_BLOCK_SIZE, SFC_CT_SHA256,
		     SFC_CH_SHA, 8, 4, 0, false, sfc_sha256_iv, 512),
	SFC_HASH_ALG(sha384, SHA384_DIGEST_SIZE, SHA384_BLOCK_SIZE, SFC_CT_SHA512,
		     SFC_CH_SHA, 8, 8, 0, false, sfc_sha384_iv, 512),
	SFC_HASH_ALG(sha512, SHA512_DIGEST_SIZE, SHA512_BLOCK_SIZE, SFC_CT_SHA512,
		     SFC_CH_SHA, 8, 8, 0, false, sfc_sha512_iv, 512),
};

int sfc_hash_register(void)
{
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(sfc_hash_algs); i++) {
		struct sfc_hash_alg *ha = &sfc_hash_algs[i];

		/* the crypto API adds room for the partial block to both */
		ha->alg.halg.statesize = sfc_hash_statesize(ha);
		if (WARN_ON(ha->alg.halg.statesize > SFC_HASH_STATE_MAX)) {
			ret = -EINVAL;
			goto err;
		}
		ha->alg.halg.base.cra_reqsize = sizeof(struct sfc_hash_reqctx) +
						CRYPTO_DMA_PADDING;
		ret = crypto_register_ahash(&ha->alg);
		if (ret)
			goto err;
	}
	return 0;

err:
	while (i--)
		crypto_unregister_ahash(&sfc_hash_algs[i].alg);
	return ret;
}

void sfc_hash_unregister(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(sfc_hash_algs); i++)
		crypto_unregister_ahash(&sfc_hash_algs[i].alg);
}
