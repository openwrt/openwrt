/*
 * patch-cmdline.c - patch the kernel command line
 *
 * Copyright (C) 2006 Felix Fietkau <nbd@nbd.name>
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

#define SEARCH_SPACE	(16 * 1024)
#define CMDLINE_MAX		512

int main(int argc, char **argv)
{
	int fd = -1, ret = -1;
	char *ptr = MAP_FAILED, *p = NULL, *end;
	struct stat s;
	size_t len, search_space = SEARCH_SPACE, map_len = 0, offset;
	unsigned long size;

	if (argc <= 2 || argc > 4) {
		fprintf(stderr, "Usage: %s <file> <cmdline> [size]\n", argv[0]);
		goto out;
	} else if (argc == 3) {
		fprintf(stdout, "search space used is default of 16KB\n");
	} else {
		errno = 0;
		size = strtoul(argv[3], &end, 10);
		if (errno || argv[3][0] < '0' || argv[3][0] > '9' ||
		    *end || !size || size > SIZE_MAX - CMDLINE_MAX) {
			fprintf(stderr, "Invalid search size\n");
			goto out;
		}
		search_space = size;
	}
	len = strlen(argv[2]);
	if (len > CMDLINE_MAX - 9) {
		fprintf(stderr, "Command line string too long\n");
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
	map_len = search_space + CMDLINE_MAX;
	if ((uintmax_t)s.st_size < map_len)
		map_len = s.st_size;
	ptr = mmap(NULL, map_len, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
	if (ptr == MAP_FAILED) {
		perror("Could not map kernel image");
		goto out;
	}

	for (offset = 0; offset < search_space && offset <= map_len - 8; offset += 4) {
		if (memcmp(ptr + offset, "CMDLINE:", 8) == 0) {
			p = ptr + offset + 8;
			break;
		}
	}
	if (!p) {
		fprintf(stderr, "Command line marker not found!\n");
		goto out;
	}
	if (CMDLINE_MAX - 8 > map_len - (p - ptr)) {
		fprintf(stderr, "Command line area extends beyond kernel image\n");
		goto out;
	}

	memset(p, 0, CMDLINE_MAX - 8);
	strcpy(p, argv[2]);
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
	return ret;
}
