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
 * Copyright (c) 2026 Kyle Evans <kevans@FreeBSD.org>
 */

/*
 * Perform a single lseek(2) with SEEK_DATA or SEEK_HOLE on an existing
 * file or device and compare the result against an expected offset or
 * errno name.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* some older uClibc's lack the defines, so we'll manually define them */
#ifdef	__UCLIBC__
#ifndef	SEEK_DATA
#define	SEEK_DATA 3
#endif
#ifndef	SEEK_HOLE
#define	SEEK_HOLE 4
#endif
#endif

static const struct {
	const char *name;
	int error;
} errnames[] = {
	{ "EBUSY", EBUSY },
	{ "EINVAL", EINVAL },
	{ "ENXIO", ENXIO },
	{ "ESRCH", ESRCH },
};

static void
usage(const char *execname)
{
	(void) fprintf(stderr, "usage: %s <path> data|hole <offset> "
	    "<expected offset | errno name>\n", execname);
	exit(2);
}

static off_t
parse_offset(const char *execname, const char *str)
{
	char *end;
	long long val;

	errno = 0;
	val = strtoll(str, &end, 0);
	if (errno != 0 || *str == '\0' || *end != '\0' || val < 0)
		usage(execname);

	return ((off_t)val);
}

static const char *
errname(int error)
{
	for (size_t i = 0; i < sizeof (errnames) / sizeof (errnames[0]); i++) {
		if (errnames[i].error == error)
			return (errnames[i].name);
	}

	return ("unknown");
}

int
main(int argc, char **argv)
{
	const char *execname = argv[0];
	off_t offset, expect_offset, ret;
	int expect_error = 0;
	int whence, fd, err;

	if (argc != 5)
		usage(execname);

	if (strcmp(argv[2], "data") == 0)
		whence = SEEK_DATA;
	else if (strcmp(argv[2], "hole") == 0)
		whence = SEEK_HOLE;
	else
		usage(execname);

	offset = parse_offset(execname, argv[3]);

	expect_offset = -1;
	if (argv[4][0] == 'E') {
		for (size_t i = 0;
		    i < sizeof (errnames) / sizeof (errnames[0]); i++) {
			if (strcmp(errnames[i].name, argv[4]) == 0) {
				expect_error = errnames[i].error;
				break;
			}
		}
		if (expect_error == 0)
			usage(execname);
	} else {
		expect_offset = parse_offset(execname, argv[4]);
	}

	fd = open(argv[1], O_RDONLY);
	if (fd == -1) {
		(void) fprintf(stderr, "%s: %s: ", execname, argv[1]);
		perror("open");
		exit(2);
	}

	errno = 0;
	ret = lseek(fd, offset, whence);
	err = errno;
	(void) close(fd);

	if (ret == -1 && err == expect_error)
		return (0);
	if (ret != -1 && expect_error == 0 && ret == expect_offset)
		return (0);

	(void) fprintf(stderr, "lseek(%s, %jd, SEEK_%s) = %jd",
	    argv[1], (intmax_t)offset, whence == SEEK_DATA ? "DATA" : "HOLE",
	    (intmax_t)ret);
	if (ret == -1)
		(void) fprintf(stderr, " (errno %d [%s], %s)", err,
		    errname(err), strerror(err));
	(void) fprintf(stderr, ", expected %s\n", argv[4]);

	return (1);
}
