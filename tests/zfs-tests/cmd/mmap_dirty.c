// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * https://opensource.org/license/CDDL-1.0.
 */

/*
 * Create COUNT files of SIZE bytes, PREFIX0 to PREFIX<COUNT-1>, and fill each
 * through a shared mapping. Nothing is synced: every page is left dirty in
 * the page cache for the kernel to write back.
 *
 *	mmap_dirty PREFIX COUNT SIZE
 */

#include <err.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	char path[PATH_MAX];

	if (argc != 4)
		errx(2, "usage: mmap_dirty PREFIX COUNT SIZE");

	int count = atoi(argv[2]);
	size_t size = strtoul(argv[3], NULL, 0);
	if (count <= 0 || size == 0)
		errx(2, "COUNT and SIZE must be positive");

	for (int i = 0; i < count; i++) {
		(void) snprintf(path, sizeof (path), "%s%d", argv[1], i);

		int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0644);
		if (fd < 0)
			err(1, "open %s", path);
		if (ftruncate(fd, size) != 0)
			err(1, "ftruncate %s", path);

		char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED,
		    fd, 0);
		if (p == MAP_FAILED)
			err(1, "mmap %s", path);
		(void) memset(p, 'a' + i % 26, size);

		if (munmap(p, size) != 0)
			err(1, "munmap %s", path);
		if (close(fd) != 0)
			err(1, "close %s", path);
	}

	return (0);
}
