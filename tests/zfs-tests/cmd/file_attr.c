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
 * Get or set a file's attributes with the Linux file_getattr() and
 * file_setattr() system calls (Linux 6.17):
 *
 *   file_attr get <path>
 *       prints "<xflags in hex> <project ID>"
 *   file_attr set <path> <xflags in hex> [<project ID>]
 *       sets the flags, and the project ID (default: unchanged)
 *
 * The exit status is 0 on success, EXIT_NOSYS when the kernel has no
 * such system calls, and 1 on any other error, after printing it.
 */

#include <sys/syscall.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <err.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Supply the definitions when the installed headers do not have them. */
#ifndef FILE_ATTR_SIZE_VER0
struct file_attr {
	uint64_t fa_xflags;
	uint32_t fa_extsize;
	uint32_t fa_nextents;
	uint32_t fa_projid;
	uint32_t fa_cowextsize;
};
#define	FILE_ATTR_SIZE_VER0	24
#endif

#ifndef __NR_file_getattr
#define	__NR_file_getattr	468
#endif
#ifndef __NR_file_setattr
#define	__NR_file_setattr	469
#endif

#define	EXIT_NOSYS	2

static void
usage(const char *prog)
{
	errx(EXIT_FAILURE, "usage: %s get <path>\n"
	    "       %s set <path> <xflags> [<projid>]", prog, prog);
}

static void
file_getattr(const char *path, struct file_attr *fa)
{
	(void) memset(fa, 0, sizeof (*fa));
	if (syscall(__NR_file_getattr, AT_FDCWD, path, fa,
	    FILE_ATTR_SIZE_VER0, 0) == -1)
		err(errno == ENOSYS ? EXIT_NOSYS : EXIT_FAILURE,
		    "file_getattr %s", path);
}

int
main(int argc, char *argv[])
{
	struct file_attr fa;

	if (argc == 3 && strcmp(argv[1], "get") == 0) {
		file_getattr(argv[2], &fa);
		(void) printf("0x%llx %u\n",
		    (unsigned long long)fa.fa_xflags, (unsigned)fa.fa_projid);
		return (EXIT_SUCCESS);
	}

	if ((argc == 4 || argc == 5) && strcmp(argv[1], "set") == 0) {
		/* Start from the current values, as chattr does. */
		file_getattr(argv[2], &fa);
		fa.fa_xflags = strtoull(argv[3], NULL, 16);
		if (argc == 5)
			fa.fa_projid = strtoul(argv[4], NULL, 10);
		if (syscall(__NR_file_setattr, AT_FDCWD, argv[2], &fa,
		    FILE_ATTR_SIZE_VER0, 0) == -1)
			err(errno == ENOSYS ? EXIT_NOSYS : EXIT_FAILURE,
			    "file_setattr %s", argv[2]);
		return (EXIT_SUCCESS);
	}

	usage(argv[0]);
	return (EXIT_FAILURE);
}
