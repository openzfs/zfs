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
 * Map FILE shared, read all of it in, run COMMAND, then store BYTE into every
 * byte of the mapping. The pages stay in memory from the first read on, so
 * COMMAND can make blocks of the file unreadable without the stores faulting.
 * Nothing is synced: every page is left dirty in the page cache.
 *
 *	mmap_overwrite FILE BYTE COMMAND
 */

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	struct stat st;

	if (argc != 4 || strlen(argv[2]) != 1)
		errx(2, "usage: mmap_overwrite FILE BYTE COMMAND");

	int fd = open(argv[1], O_RDWR);
	if (fd < 0 || fstat(fd, &st) != 0)
		err(1, "%s", argv[1]);

	char *p = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, 0);
	if (p == MAP_FAILED)
		err(1, "mmap %s", argv[1]);

	/* This reads every page in and keeps it. */
	if (mlock(p, st.st_size) != 0)
		err(1, "mlock");

	if (system(argv[3]) != 0)
		errx(1, "command failed: %s", argv[3]);

	(void) memset(p, argv[2][0], st.st_size);

	if (munmap(p, st.st_size) != 0)
		err(1, "munmap %s", argv[1]);
	if (close(fd) != 0)
		err(1, "close %s", argv[1]);

	return (0);
}
