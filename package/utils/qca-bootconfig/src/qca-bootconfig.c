// SPDX-License-Identifier: GPL-2.0-only
/*
 * qca-bootconfig - show/change the QCA dual-boot info in 0:BOOTCONFIG and
 * 0:BOOTCONFIG1, which the IPQ40xx bootloader uses to pick the active slot.
 *
 * The bootloader uses the valid copy with the highest age. A change is
 * written with age + 1 to the other copy first, then to the selected one,
 * so an interrupted write never leaves both copies broken.
 *
 * Related tools (paths in the OpenWrt tree):
 *  - package/utils/zyxel-bootconfig/src/zyxel-bootconfig.c: the model for
 *    this tool (C, mtd ioctls, show/set CLI). Different on-flash format:
 *    Zyxel's own status/active-image bytes, not the QCA struct below.
 *  - package/utils/zyxel-bootconfig-ipq807x: shell, Zyxel byte at offset 4
 *    of 0:bootconfig/0:bootconfig1 on IPQ807x.
 *  - target/linux/qualcommax/ipq50xx/base-files/lib/functions/bootconfig.sh:
 *    shell implementation of the same QCA struct for IPQ50xx. That U-Boot
 *    has 16 entries (end magic at 0x14c) and also accepts the "try" start
 *    magic 0xA3A2A1A1; neither applies to IPQ40xx.
 *  - target/linux/ipq40xx/base-files/lib/upgrade/sony.sh: pokes primaryboot
 *    at fixed offsets of the same struct on eMMC (NCP-HG100), no age bump.
 *
 * Layout matches qca_smem_bootconfig_info_t of the QSDK U-Boot for IPQ40xx:
 * 8 entries, end magic at 0xac, little endian. On the RUTX the entries are
 * 0:QSEE, 0:CDT, 0:APPSBL, 0:HLOS and rootfs; only "rootfs" matters here,
 * since kernel and rootfs share the UBI slot.
 *
 * Copyright (C) 2026 Unwired Networks GmbH
 */

#include <endian.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <mtd/mtd-user.h>

#define MAGIC_START	0xA3A2A1A0	/* bytes a0 a1 a2 a3 on flash */
#define MAGIC_END	0xB3B2B1B0
#define NUM_PARTS	8		/* NUM_ALT_PARTITION, 16 on IPQ50xx */
#define NAME_LEN	16
#define MAX_SIZE	(1024 * 1024)	/* sanity limit, partition is 128 KiB */

/*
 * One dual-boot entry: primaryboot 0 boots the first slot ("rootfs"),
 * 1 the second ("rootfs_1"). U-Boot swaps the DT labels to match, so the
 * running slot is always called "rootfs" in Linux.
 */
struct part_info {
	char name[NAME_LEN];
	uint32_t primaryboot;
} __attribute__((packed));

struct bootconfig {
	uint32_t magic_start;
	uint32_t age;
	uint32_t numaltpart;
	struct part_info part[NUM_PARTS];
	uint32_t magic_end;
} __attribute__((packed));

/* One of the two redundant copies, 0:BOOTCONFIG or 0:BOOTCONFIG1. */
struct copy {
	char dev[PATH_MAX];
	unsigned char *buf;	/* whole partition, written back as a whole */
	size_t size;
	int is_mtd;
	int valid;
	struct bootconfig *bc;
};

/* Map an mtd label to /dev/mtdN, like find_mtd_part in functions.sh. */
static int find_mtd(const char *label, char *dev, size_t len)
{
	char line[128], name[64];
	FILE *fp = fopen("/proc/mtd", "r");
	int idx;

	if (!fp)
		return -1;
	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "mtd%d: %*x %*x \"%63[^\"]\"", &idx, name) == 2 &&
		    !strcmp(name, label)) {
			snprintf(dev, len, "/dev/mtd%d", idx);
			fclose(fp);
			return 0;
		}
	}
	fclose(fp);
	return -1;
}

/*
 * Read the whole partition (mtd or plain file) and check the magics.
 * An invalid copy is not an error: the other one may still be good.
 */
static int load(struct copy *c)
{
	struct mtd_info_user mi;
	struct stat st;
	size_t done = 0;
	ssize_t n;
	int fd;

	fd = open(c->dev, O_RDONLY);
	if (fd < 0) {
		perror(c->dev);
		return -1;
	}
	if (!ioctl(fd, MEMGETINFO, &mi)) {
		c->is_mtd = 1;
		c->size = mi.size;
	} else if (!fstat(fd, &st)) {
		c->size = st.st_size;	/* plain file, for testing */
	}
	if (c->size < sizeof(struct bootconfig) || c->size > MAX_SIZE) {
		fprintf(stderr, "%s: unexpected size %zu\n", c->dev, c->size);
		close(fd);
		return -1;
	}

	c->buf = malloc(c->size);
	while (c->buf && done < c->size) {
		n = read(fd, c->buf + done, c->size - done);
		if (n <= 0)
			break;
		done += n;
	}
	close(fd);
	if (!c->buf || done != c->size) {
		fprintf(stderr, "%s: read failed\n", c->dev);
		return -1;
	}

	c->bc = (struct bootconfig *)c->buf;
	c->valid = le32toh(c->bc->magic_start) == MAGIC_START &&
		   le32toh(c->bc->magic_end) == MAGIC_END &&
		   le32toh(c->bc->numaltpart) <= NUM_PARTS;
	return 0;
}

/*
 * Erase and rewrite the whole partition, then read back the header.
 * NOR needs the erase before the write; plain files skip it.
 */
static int store(struct copy *c, const unsigned char *buf)
{
	struct erase_info_user ei = { .start = 0, .length = c->size };
	unsigned char check[sizeof(struct bootconfig)];
	int fd, ret = -1;

	fd = open(c->dev, O_RDWR | O_SYNC);
	if (fd < 0) {
		perror(c->dev);
		return -1;
	}
	if (c->is_mtd) {
		ioctl(fd, MEMUNLOCK, &ei);	/* not every flash needs it */
		if (ioctl(fd, MEMERASE, &ei)) {
			perror("MEMERASE");
			goto out;
		}
	}
	if (pwrite(fd, buf, c->size, 0) != (ssize_t)c->size ||
	    pread(fd, check, sizeof(check), 0) != (ssize_t)sizeof(check) ||
	    memcmp(check, buf, sizeof(check))) {
		fprintf(stderr, "%s: write/verify failed\n", c->dev);
		goto out;
	}
	ret = 0;
out:
	close(fd);
	return ret;
}

static struct part_info *find_part(struct bootconfig *bc, const char *name)
{
	uint32_t i, n = le32toh(bc->numaltpart);

	for (i = 0; i < n; i++)
		if (!strncmp(bc->part[i].name, name, NAME_LEN))
			return &bc->part[i];
	return NULL;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [-d <dev0> -d <dev1>] <command>\n"
		"Commands:\n"
		"  show                 print both copies and all entries\n"
		"  get <name>           print primaryboot of <name>\n"
		"  set <name> <0|1>     set primaryboot of <name>, write both copies\n"
		"Devices default to the 0:BOOTCONFIG and 0:BOOTCONFIG1 mtd partitions.\n",
		prog);
	exit(1);
}

int main(int argc, char **argv)
{
	static const char *labels[2] = { "0:BOOTCONFIG", "0:BOOTCONFIG1" };
	struct copy c[2] = { 0 };
	struct part_info *p;
	unsigned char *buf;
	int i, opt, ndev = 0, sel = -1;
	const char *cmd;

	while ((opt = getopt(argc, argv, "d:")) != -1) {
		if (opt != 'd' || ndev == 2)
			usage(argv[0]);
		snprintf(c[ndev++].dev, sizeof(c[0].dev), "%s", optarg);
	}
	if (ndev != 0 && ndev != 2)
		usage(argv[0]);
	if (optind >= argc)
		usage(argv[0]);
	cmd = argv[optind];

	for (i = 0; i < 2; i++) {
		if (!ndev && find_mtd(labels[i], c[i].dev, sizeof(c[i].dev))) {
			fprintf(stderr, "%s not found in /proc/mtd\n", labels[i]);
			return 1;
		}
		if (load(&c[i]))
			return 1;
		/* same rule as U-Boot: valid copy with the highest age */
		if (c[i].valid && (sel < 0 ||
		    le32toh(c[i].bc->age) > le32toh(c[sel].bc->age)))
			sel = i;
	}
	if (sel < 0) {
		fprintf(stderr, "no valid bootconfig found\n");
		return 1;
	}

	if (!strcmp(cmd, "show") && optind + 1 == argc) {
		for (i = 0; i < 2; i++) {
			if (c[i].valid)
				printf("%s: age %u%s\n", c[i].dev,
				       le32toh(c[i].bc->age),
				       i == sel ? " (selected)" : "");
			else
				printf("%s: invalid\n", c[i].dev);
		}
		for (i = 0; i < (int)le32toh(c[sel].bc->numaltpart); i++)
			printf("%-16.16s %u\n", c[sel].bc->part[i].name,
			       le32toh(c[sel].bc->part[i].primaryboot));
		return 0;
	}

	if (!strcmp(cmd, "get") && optind + 2 == argc) {
		p = find_part(c[sel].bc, argv[optind + 1]);
		if (!p) {
			fprintf(stderr, "no entry %s\n", argv[optind + 1]);
			return 1;
		}
		printf("%u\n", le32toh(p->primaryboot));
		return 0;
	}

	if (!strcmp(cmd, "set") && optind + 3 == argc) {
		const char *val = argv[optind + 2];
		struct bootconfig *bc;

		if (strcmp(val, "0") && strcmp(val, "1"))
			usage(argv[0]);
		if (c[0].size != c[1].size) {
			fprintf(stderr, "copies differ in size\n");
			return 1;
		}
		p = find_part(c[sel].bc, argv[optind + 1]);
		if (!p) {
			fprintf(stderr, "no entry %s\n", argv[optind + 1]);
			return 1;
		}
		if (le32toh(p->primaryboot) == (uint32_t)atoi(val))
			return 0;	/* nothing to do, spare the flash */

		buf = malloc(c[sel].size);
		if (!buf)
			return 1;
		memcpy(buf, c[sel].buf, c[sel].size);
		bc = (struct bootconfig *)buf;
		find_part(bc, argv[optind + 1])->primaryboot = htole32(atoi(val));
		bc->age = htole32(le32toh(bc->age) + 1);

		/*
		 * Other copy first: if power fails during that write, the
		 * selected copy still holds the old, valid state.
		 */
		if (store(&c[!sel], buf) || store(&c[sel], buf))
			return 1;
		return 0;
	}

	usage(argv[0]);
	return 1;
}
