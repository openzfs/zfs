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
 * Copyright (c) 2026 by Will Rouesnel. All rights reserved.
 */

/*
 * Mount a dataset with flags only, or reconfigure a mounted one without
 * saying anything.  mount(8), mount.zfs(8) and zfs(8) can't do either: they
 * also pass options, and a remount always states ro or rw.
 */

#include <sys/mount.h>
#include <sys/syscall.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The same numbers on all architectures but alpha. */
#ifndef SYS_fsconfig
#define	SYS_fsconfig	431
#endif
#ifndef SYS_fspick
#define	SYS_fspick	433
#endif

/* From linux/mount.h, which can't be used together with sys/mount.h. */
#define	RECONFIGURE	7	/* FSCONFIG_CMD_RECONFIGURE */

/* The kernel has no fspick(2). */
#define	EXIT_UNSUPPORTED	4

int
main(int argc, char **argv)
{
	if (argc == 4 && (strcmp(argv[1], "ro") == 0 ||
	    strcmp(argv[1], "none") == 0)) {
		unsigned long flags = argv[1][0] == 'r' ? MS_RDONLY : 0;

		if (mount(argv[2], argv[3], "zfs", flags, NULL) != 0)
			err(EXIT_FAILURE, "mount");
	} else if (argc == 3 && strcmp(argv[1], "reconfigure") == 0) {
		int fd = syscall(SYS_fspick, AT_FDCWD, argv[2], 0);

		if (fd < 0 && errno == ENOSYS)
			errx(EXIT_UNSUPPORTED, "no fspick(2)");
		if (fd < 0)
			err(EXIT_FAILURE, "fspick");
		if (syscall(SYS_fsconfig, fd, RECONFIGURE, NULL, NULL, 0) != 0)
			err(EXIT_FAILURE, "fsconfig");
		(void) close(fd);
	} else {
		errx(EXIT_FAILURE, "usage: %s ro|none dataset mountpoint\n"
		    "       %s reconfigure mountpoint", argv[0], argv[0]);
	}

	return (EXIT_SUCCESS);
}
