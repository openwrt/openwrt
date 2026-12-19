/*
 * patch-dtb.c - patch a dtb into an image
 *
 * Copyright (C) 2006 Felix Fietkau <nbd@nbd.name>
 * Copyright (C) 2012 John Crispin <blogic@openwrt.org>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.
 *
 * based on patch-cmdline.c
 */

#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>

#define DTB_MAX	(16 * 1024)

int main(int argc, char **argv)
{
	int fd = -1, fddtb = -1, ret = -1;
	char *ptr = MAP_FAILED, *ptrdtb = MAP_FAILED, *p = NULL, *end;
	struct stat s;
	size_t search_space = DTB_MAX, dtb_max_size = DTB_MAX;
	size_t len = 0, map_len = 0, offset;
	unsigned long size;

	if (argc <= 2 || argc > 4) {
		fprintf(stderr, "Usage: %s <file> <dtb> [size]\n", argv[0]);
		goto out;
	} else if (argc == 3) {
		fprintf(stdout, "DT size used is default of 16KB\n");
	} else {
		errno = 0;
		size = strtoul(argv[3], &end, 10);
		if (errno || argv[3][0] < '0' || argv[3][0] > '9' ||
		    *end || size <= 8 || size > SIZE_MAX / 2) {
			fprintf(stderr, "Invalid DTB area size\n");
			goto out;
		}
		search_space = dtb_max_size = size;
	}

	fddtb = open(argv[2], O_RDONLY);
	if (fddtb < 0 || fstat(fddtb, &s)) {
		perror("Could not open DTB");
		goto out;
	}

	if (s.st_size <= 0 || (uintmax_t)s.st_size > dtb_max_size - 8) {
		fprintf(stderr, "Invalid DTB size\n");
		goto out;
	}
	len = s.st_size;

	ptrdtb = mmap(NULL, len, PROT_READ, MAP_SHARED, fddtb, 0);
	if (ptrdtb == MAP_FAILED) {
		perror("Could not map DTB");
		goto out;
	}

	fd = open(argv[1], O_RDWR);
	if (fd < 0 || fstat(fd, &s)) {
		perror("Could not open kernel image");
		goto out;
	}
	if (s.st_size < 8) {
		fprintf(stderr, "Kernel image too small\n");
		goto out;
	}
	map_len = search_space + dtb_max_size;
	if ((uintmax_t)s.st_size < map_len)
		map_len = s.st_size;
	ptr = mmap(NULL, map_len, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
	if (ptr == MAP_FAILED) {
		perror("Could not map kernel image");
		goto out;
	}

	for (offset = 0; offset < search_space && offset <= map_len - 8; offset += 4) {
		if (memcmp(ptr + offset, "OWRTDTB:", 8) == 0) {
			p = ptr + offset + 8;
			break;
		}
	}
	if (!p) {
		fprintf(stderr, "DTB marker not found!\n");
		goto out;
	}
	if (dtb_max_size - 8 > map_len - (p - ptr)) {
		fprintf(stderr, "DTB area extends beyond kernel image\n");
		goto out;
	}

	memset(p, 0, dtb_max_size - 8);
	memcpy(p, ptrdtb, len);
	if (msync(ptr, map_len, MS_SYNC)) {
		perror("Could not sync kernel image");
		goto out;
	}
	ret = 0;

out:
	if (ptr != MAP_FAILED)
		munmap(ptr, map_len);
	if (fd >= 0)
		close(fd);
	if (ptrdtb != MAP_FAILED)
		munmap(ptrdtb, len);
	if (fddtb >= 0)
		close(fddtb);
	return ret;
}
