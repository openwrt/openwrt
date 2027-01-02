// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * avm_fon_fw_cutter - extract single files from an AVM FRITZ!OS image
 *
 * FRITZ!OS update images for the FRITZ!Box 7360 SL are tar archives. The
 * member var/tmp/kernel.image holds the kernel followed by the root file
 * system, a big-endian SquashFS 3 whose data and metadata blocks are
 * compressed with raw LZMA (lc=3, lp=0, pb=2, no header).
 *
 * The tool scans the input for such a SquashFS superblock, so it accepts
 * the update image, the bare kernel.image or a dump of the flash
 * partition. It then looks up the requested paths and writes each file
 * as <outdir>/<basename>. Nothing is extracted that was not asked for.
 *
 * Only the parts of SquashFS 3 needed for regular files are implemented:
 * directories (basic and extended), regular files (basic and extended),
 * data blocks, sparse blocks and fragments.
 *
 * Copyright (C) 2026 Matthias P. Walther <matthiaspeterw@aol.com>
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "LzmaDec.h"

#define SQ_MAGIC		0x73717368	/* "sqsh", big endian */
#define SQ_SB_SIZE		0x77		/* packed v3 superblock */
#define SQ_META_SIZE		8192
#define SQ_META_UNCOMPRESSED	0x8000
#define SQ_DATA_UNCOMPRESSED	(1U << 24)
#define SQ_INVALID_FRAG		0xffffffffU
#define SQ_FRAG_ENTRY_SIZE	16

#define SQ_DIR_TYPE		1
#define SQ_FILE_TYPE		2
#define SQ_LDIR_TYPE		8
#define SQ_LREG_TYPE		9

/* raw LZMA properties used by AVM: lc=3, lp=0, pb=2 */
#define LZMA_PROPS_BYTE		((2 * 5 + 0) * 9 + 3)

#define MAX_FILE_SIZE		(16U << 20)
#define MAX_PATH_DEPTH		32

struct sqfs {
	const uint8_t *base;	/* start of the superblock */
	uint64_t size;		/* bytes available from base on */
	uint32_t block_size;
	uint32_t block_log;
	uint32_t fragments;
	uint64_t root_inode;
	uint64_t inode_table;
	uint64_t dir_table;
	uint64_t frag_table;

	/* one decoded metadata block cache */
	uint64_t cache_pos;
	uint32_t cache_next;	/* compressed length incl. header */
	uint32_t cache_len;
	uint8_t cache[SQ_META_SIZE];
};

struct inode {
	unsigned int type;
	uint64_t file_size;
	/* directories */
	uint32_t dir_block;
	uint32_t dir_offset;
	/* regular files */
	uint64_t start_block;
	uint32_t fragment;
	uint32_t frag_offset;
	uint64_t blocks_pos;	/* position of the block list */
	uint32_t blocks_off;
};

static uint32_t be16(const uint8_t *p)
{
	return ((uint32_t)p[0] << 8) | p[1];
}

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t be64(const uint8_t *p)
{
	return ((uint64_t)be32(p) << 32) | be32(p + 4);
}

static void *lzma_alloc(ISzAllocPtr p, size_t size)
{
	(void)p;
	return malloc(size);
}

static void lzma_free(ISzAllocPtr p, void *address)
{
	(void)p;
	free(address);
}

static const ISzAlloc lzma_allocator = { lzma_alloc, lzma_free };

/* returns the number of bytes produced or -1 */
static long unlzma(const uint8_t *src, size_t src_len, uint8_t *dst,
		   size_t dst_len)
{
	uint8_t props[LZMA_PROPS_SIZE] = { LZMA_PROPS_BYTE, 0, 0, 0x80, 0 };
	SizeT out = dst_len, in = src_len;
	ELzmaStatus status;
	SRes res;

	res = LzmaDecode(dst, &out, src, &in, props, sizeof(props),
			 LZMA_FINISH_ANY, &status, &lzma_allocator);
	if (res != SZ_OK)
		return -1;

	return (long)out;
}

static int range_ok(const struct sqfs *fs, uint64_t pos, uint64_t len)
{
	return pos <= fs->size && len <= fs->size - pos;
}

/* decode the metadata block at pos (relative to the superblock) */
static int meta_load(struct sqfs *fs, uint64_t pos)
{
	uint32_t hdr, len;
	long n;

	if (fs->cache_len && fs->cache_pos == pos)
		return 0;

	fs->cache_len = 0;
	if (!range_ok(fs, pos, 2))
		return -1;

	hdr = be16(fs->base + pos);
	len = hdr & ~SQ_META_UNCOMPRESSED;
	if (!len || len > SQ_META_SIZE || !range_ok(fs, pos + 2, len))
		return -1;

	if (hdr & SQ_META_UNCOMPRESSED) {
		memcpy(fs->cache, fs->base + pos + 2, len);
		n = len;
	} else {
		n = unlzma(fs->base + pos + 2, len, fs->cache, SQ_META_SIZE);
		if (n <= 0)
			return -1;
	}

	fs->cache_pos = pos;
	fs->cache_next = len + 2;
	fs->cache_len = (uint32_t)n;
	return 0;
}

/*
 * Copy len bytes of metadata starting at block *pos, byte *off. Both are
 * advanced, so consecutive calls read a stream that crosses blocks.
 */
static int meta_read(struct sqfs *fs, uint64_t *pos, uint32_t *off,
		     void *dst, size_t len)
{
	uint8_t *d = dst;

	while (len) {
		size_t n;

		if (meta_load(fs, *pos))
			return -1;

		if (*off >= fs->cache_len) {
			if (*off > fs->cache_len)
				return -1;
			*pos += fs->cache_next;
			*off = 0;
			continue;
		}

		n = fs->cache_len - *off;
		if (n > len)
			n = len;
		memcpy(d, fs->cache + *off, n);
		d += n;
		len -= n;
		*off += (uint32_t)n;
	}

	return 0;
}

static int read_inode(struct sqfs *fs, uint64_t ref, struct inode *ino)
{
	uint64_t pos = fs->inode_table + (ref >> 16);
	uint32_t off = ref & 0xffff;
	uint8_t b[40];

	memset(ino, 0, sizeof(*ino));
	if (off >= SQ_META_SIZE || meta_read(fs, &pos, &off, b, 12))
		return -1;

	ino->type = b[0] >> 4;

	switch (ino->type) {
	case SQ_DIR_TYPE:
		/* nlink, file_size:19 offset:13, start_block, parent */
		if (meta_read(fs, &pos, &off, b + 12, 16))
			return -1;
		ino->file_size = be32(b + 16) >> 13;
		ino->dir_offset = be32(b + 16) & 0x1fff;
		ino->dir_block = be32(b + 20);
		break;
	case SQ_LDIR_TYPE:
		/* nlink, file_size:27 offset:13, start_block, i_count:16, ... */
		if (meta_read(fs, &pos, &off, b + 12, 13))
			return -1;
		ino->file_size = (((uint64_t)be32(b + 16) << 8) | b[20]) >> 13;
		ino->dir_offset = be16(b + 19) & 0x1fff;
		ino->dir_block = be32(b + 21);
		break;
	case SQ_FILE_TYPE:
		/* start_block(64), fragment, offset, file_size(32) */
		if (meta_read(fs, &pos, &off, b + 12, 20))
			return -1;
		ino->start_block = be64(b + 12);
		ino->fragment = be32(b + 20);
		ino->frag_offset = be32(b + 24);
		ino->file_size = be32(b + 28);
		break;
	case SQ_LREG_TYPE:
		/* nlink, start_block(64), fragment, offset, file_size(64) */
		if (meta_read(fs, &pos, &off, b + 12, 28))
			return -1;
		ino->start_block = be64(b + 16);
		ino->fragment = be32(b + 24);
		ino->frag_offset = be32(b + 28);
		ino->file_size = be64(b + 32);
		break;
	default:
		return -1;
	}

	ino->blocks_pos = pos;
	ino->blocks_off = off;
	return 0;
}

static int is_dir(const struct inode *ino)
{
	return ino->type == SQ_DIR_TYPE || ino->type == SQ_LDIR_TYPE;
}

/* look up name in directory dir, return the inode reference in *ref */
static int dir_lookup(struct sqfs *fs, const struct inode *dir,
		      const char *name, uint64_t *ref)
{
	uint64_t pos = fs->dir_table + dir->dir_block;
	uint32_t off = dir->dir_offset;
	size_t name_len = strlen(name);
	uint64_t left;

	/* the size includes 3 bytes for the implicit "." and ".." */
	if (dir->file_size <= 3)
		return -1;
	left = dir->file_size - 3;

	while (left >= 9) {
		uint8_t hdr[9];
		uint32_t count, start;

		if (meta_read(fs, &pos, &off, hdr, sizeof(hdr)))
			return -1;
		left -= sizeof(hdr);
		count = hdr[0] + 1U;
		start = be32(hdr + 1);

		while (count--) {
			uint8_t ent[5];
			char ent_name[257];
			uint32_t len;

			if (left < sizeof(ent) ||
			    meta_read(fs, &pos, &off, ent, sizeof(ent)))
				return -1;
			left -= sizeof(ent);

			len = ent[2] + 1U;
			if (left < len ||
			    meta_read(fs, &pos, &off, ent_name, len))
				return -1;
			left -= len;
			ent_name[len] = '\0';

			if (len == name_len && !memcmp(ent_name, name, len)) {
				*ref = ((uint64_t)start << 16) | (be16(ent) >> 3);
				return 0;
			}
		}
	}

	return -1;
}

static int lookup_path(struct sqfs *fs, const char *path, struct inode *ino)
{
	char buf[1024], *p, *save = NULL;
	uint64_t ref = fs->root_inode;
	int depth = 0;

	if (strlen(path) >= sizeof(buf))
		return -1;
	strcpy(buf, path);

	if (read_inode(fs, ref, ino))
		return -1;

	for (p = strtok_r(buf, "/", &save); p; p = strtok_r(NULL, "/", &save)) {
		if (!is_dir(ino) || ++depth > MAX_PATH_DEPTH)
			return -1;
		if (dir_lookup(fs, ino, p, &ref) || read_inode(fs, ref, ino))
			return -1;
	}

	return 0;
}

/* decode one data or fragment block into dst, expecting exactly want bytes */
static int read_block(const struct sqfs *fs, uint64_t pos, uint32_t size,
		      uint8_t *dst, uint32_t want)
{
	uint32_t len = size & ~SQ_DATA_UNCOMPRESSED;

	if (!range_ok(fs, pos, len) || len > fs->block_size)
		return -1;

	if (size & SQ_DATA_UNCOMPRESSED) {
		if (len < want)
			return -1;
		memcpy(dst, fs->base + pos, want);
		return 0;
	}

	if (unlzma(fs->base + pos, len, dst, fs->block_size) < (long)want)
		return -1;

	return 0;
}

/* the caller limits the file size to MAX_FILE_SIZE */
static int read_file(struct sqfs *fs, const struct inode *ino, uint8_t *out)
{
	uint64_t bpos = ino->blocks_pos, data = ino->start_block;
	uint32_t boff = ino->blocks_off;
	uint32_t file_size = (uint32_t)ino->file_size;
	uint32_t done = 0, nblocks;
	uint8_t *tmp;
	int ret = -1;

	tmp = malloc(fs->block_size);
	if (!tmp)
		return -1;

	nblocks = file_size >> fs->block_log;
	if (ino->fragment == SQ_INVALID_FRAG &&
	    (file_size & (fs->block_size - 1)))
		nblocks++;

	while (nblocks--) {
		uint8_t sz[4];
		uint32_t size, want;

		want = fs->block_size;
		if (file_size - done < want)
			want = file_size - done;

		if (meta_read(fs, &bpos, &boff, sz, sizeof(sz)))
			goto out;
		size = be32(sz);

		if (!(size & ~SQ_DATA_UNCOMPRESSED)) {
			memset(out + done, 0, want);	/* sparse block */
		} else {
			if (read_block(fs, data, size, tmp, want))
				goto out;
			memcpy(out + done, tmp, want);
			data += size & ~SQ_DATA_UNCOMPRESSED;
		}
		done += want;
	}

	if (done < file_size) {
		uint32_t idx = ino->fragment, per_block, want;
		uint64_t ipos, epos;
		uint32_t eoff;
		uint8_t e[SQ_FRAG_ENTRY_SIZE];

		if (idx == SQ_INVALID_FRAG || idx >= fs->fragments)
			goto out;

		/* index table: one 64-bit pointer per metadata block */
		per_block = SQ_META_SIZE / SQ_FRAG_ENTRY_SIZE;
		ipos = fs->frag_table + (uint64_t)(idx / per_block) * 8;
		if (!range_ok(fs, ipos, 8))
			goto out;
		epos = be64(fs->base + ipos);
		eoff = (idx % per_block) * SQ_FRAG_ENTRY_SIZE;
		if (meta_read(fs, &epos, &eoff, e, sizeof(e)))
			goto out;

		want = file_size - done;
		if (ino->frag_offset > fs->block_size ||
		    want > fs->block_size - ino->frag_offset)
			goto out;
		if (read_block(fs, be64(e), be32(e + 8), tmp,
			       ino->frag_offset + want))
			goto out;
		memcpy(out + done, tmp + ino->frag_offset, want);
		done += want;
	}

	ret = done == file_size ? 0 : -1;
out:
	free(tmp);
	return ret;
}

static int sqfs_open(struct sqfs *fs, const uint8_t *p, uint64_t avail)
{
	const uint8_t *sb = p;
	uint32_t block_log, minor;

	if (avail < SQ_SB_SIZE || be32(sb) != SQ_MAGIC)
		return -1;

	/* s_major:16 s_minor:16 at 0x1c, block_log:16 at 0x22 */
	if (be16(sb + 0x1c) != 3)
		return -1;
	minor = be16(sb + 0x1e);
	block_log = be16(sb + 0x22);

	memset(fs, 0, sizeof(*fs));
	fs->base = p;
	fs->size = be64(sb + 0x3f);			/* bytes_used */
	fs->block_size = be32(sb + 0x33);
	fs->block_log = block_log;
	fs->fragments = be32(sb + 0x37);
	fs->root_inode = be64(sb + 0x2b);
	fs->inode_table = be64(sb + 0x57);
	fs->dir_table = be64(sb + 0x5f);
	fs->frag_table = be64(sb + 0x67);

	if (block_log < 12 || block_log > 20 ||
	    fs->block_size != (1U << block_log) ||
	    fs->size < SQ_SB_SIZE || fs->size > avail ||
	    fs->inode_table >= fs->size || fs->dir_table >= fs->size ||
	    fs->frag_table > fs->size)
		return -1;

	fprintf(stderr, "found SquashFS %u.%u, block size %u, %llu bytes\n",
		3U, minor, fs->block_size, (unsigned long long)fs->size);
	return 0;
}

static int write_file(const char *dir, const char *path, const uint8_t *buf,
		      size_t len)
{
	const char *base = strrchr(path, '/');
	char out[4096];
	ssize_t w;
	int fd;

	base = base ? base + 1 : path;
	if (!*base || snprintf(out, sizeof(out), "%s/%s", dir, base) >=
	    (int)sizeof(out))
		return -1;

	fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		fprintf(stderr, "%s: %s\n", out, strerror(errno));
		return -1;
	}

	while (len) {
		w = write(fd, buf, len);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "%s: %s\n", out, strerror(errno));
			close(fd);
			return -1;
		}
		buf += w;
		len -= (size_t)w;
	}

	if (close(fd)) {
		fprintf(stderr, "%s: %s\n", out, strerror(errno));
		return -1;
	}

	printf("%s\n", out);
	return 0;
}

/* try all requested paths on one file system, return number of misses */
static int extract(struct sqfs *fs, const char *outdir, char **paths,
		   int npaths, int *done)
{
	int i, missing = 0;

	for (i = 0; i < npaths; i++) {
		struct inode ino;
		uint8_t *buf;

		if (done[i])
			continue;

		if (lookup_path(fs, paths[i], &ino) ||
		    (ino.type != SQ_FILE_TYPE && ino.type != SQ_LREG_TYPE) ||
		    ino.file_size > MAX_FILE_SIZE) {
			missing++;
			continue;
		}

		buf = malloc(ino.file_size ? ino.file_size : 1);
		if (!buf || read_file(fs, &ino, buf) ||
		    write_file(outdir, paths[i], buf, ino.file_size)) {
			fprintf(stderr, "%s: extraction failed\n", paths[i]);
			free(buf);
			missing++;
			continue;
		}

		free(buf);
		done[i] = 1;
	}

	return missing;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [-o outdir] image path...\n"
		"Extract files from the SquashFS 3 root file system of an\n"
		"AVM FRITZ!OS image. Each path is looked up inside the file\n"
		"system and written as <outdir>/<basename> (default: .).\n",
		prog);
}

int main(int argc, char **argv)
{
	const char *outdir = ".";
	struct sqfs *fs;
	struct stat st;
	const uint8_t *img;
	uint64_t off;
	int fd, opt, npaths, missing = -1, *done;

	while ((opt = getopt(argc, argv, "o:h")) != -1) {
		switch (opt) {
		case 'o':
			outdir = optarg;
			break;
		default:
			usage(argv[0]);
			return opt == 'h' ? 0 : 2;
		}
	}

	if (argc - optind < 2) {
		usage(argv[0]);
		return 2;
	}

	fd = open(argv[optind], O_RDONLY);
	if (fd < 0 || fstat(fd, &st)) {
		fprintf(stderr, "%s: %s\n", argv[optind], strerror(errno));
		return 1;
	}
	if (st.st_size < SQ_SB_SIZE) {
		fprintf(stderr, "%s: file too small\n", argv[optind]);
		return 1;
	}

	img = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (img == MAP_FAILED) {
		fprintf(stderr, "%s: %s\n", argv[optind], strerror(errno));
		return 1;
	}

	npaths = argc - optind - 1;
	done = calloc((size_t)npaths, sizeof(*done));
	fs = malloc(sizeof(*fs));
	if (!done || !fs) {
		fprintf(stderr, "out of memory\n");
		return 1;
	}

	/* the file system is 4-byte aligned in all known images */
	for (off = 0; off + SQ_SB_SIZE <= (uint64_t)st.st_size; off += 4) {
		if (img[off] != 's' || be32(img + off) != SQ_MAGIC)
			continue;
		if (sqfs_open(fs, img + off, (uint64_t)st.st_size - off))
			continue;

		missing = extract(fs, outdir, argv + optind + 1, npaths, done);
		if (!missing)
			break;
	}

	if (missing < 0) {
		fprintf(stderr, "%s: no SquashFS 3 file system found\n",
			argv[optind]);
	} else if (missing) {
		int i;

		for (i = 0; i < npaths; i++)
			if (!done[i])
				fprintf(stderr, "%s: not found\n",
					argv[optind + 1 + i]);
	}

	free(fs);
	free(done);
	munmap((void *)img, (size_t)st.st_size);

	return missing ? 1 : 0;
}
