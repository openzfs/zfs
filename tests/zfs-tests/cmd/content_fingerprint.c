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
 * Copyright (c) 2026, iXsystems, Inc.
 */

/*
 * Exercise the trusted.zfs.content_fingerprint extended attribute.  Each
 * command prints its result, either a value or the name of the errno, so that
 * tests can compare them.  The exit status is non-zero only for usage and
 * setup errors.  The attribute is reserved to CAP_SYS_ADMIN, so the result
 * depends on the caller's credentials.
 *
 *   get FILE                the fingerprint in hex
 *   size FILE               the size a size query reports
 *   buf N FILE              the size a read into an N-byte buffer reports
 *   set FILE | remove FILE  the result of setting or removing the attribute
 *   listed FILE             whether listxattr(2) names the attribute
 *   hold FILE r|w READY     map FILE shared and writable, lock its first page
 *                           in memory, read or change a byte in every page,
 *                           create READY and wait for SIGTERM before unmapping
 *   resident FILE           the number of pages of FILE in the page cache,
 *                           from mincore(2) on a mapping it never touches
 */

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define	CFP_NAME	"trusted.zfs.content_fingerprint"
#define	CFP_LEN		32

static const char *
errname(int err)
{
	static char buf[16];

	switch (err) {
	case EAGAIN:
		return ("EAGAIN");
	case ENODATA:
		return ("ENODATA");
	case EOPNOTSUPP:
		return ("EOPNOTSUPP");
	case ERANGE:
		return ("ERANGE");
	case EACCES:
		return ("EACCES");
	case EPERM:
		return ("EPERM");
	case ENOENT:
		return ("ENOENT");
	case EIO:
		return ("EIO");
	case E2BIG:
		return ("E2BIG");
	case EINVAL:
		return ("EINVAL");
	default:
		(void) snprintf(buf, sizeof (buf), "E%d", err);
		return (buf);
	}
}

static void
print_value(ssize_t rc, const unsigned char *v)
{
	if (rc < 0) {
		(void) printf("%s\n", errname(errno));
	} else if (rc != CFP_LEN) {
		(void) printf("SIZE%zd\n", rc);
	} else {
		for (int i = 0; i < CFP_LEN; i++)
			(void) printf("%02x", v[i]);
		(void) printf("\n");
	}
}

static void
print_size(ssize_t rc)
{
	if (rc < 0)
		(void) printf("%s\n", errname(errno));
	else
		(void) printf("%zd\n", rc);
}

static int
hold(const char *path, const char *mode, const char *ready)
{
	long pagesize = sysconf(_SC_PAGESIZE);
	int store = (strcmp(mode, "w") == 0);
	volatile char *p;
	struct stat st;
	char *base;
	size_t len;
	sigset_t set;
	int sig;
	int fd;

	(void) sigemptyset(&set);
	(void) sigaddset(&set, SIGTERM);
	(void) sigprocmask(SIG_BLOCK, &set, NULL);

	if ((fd = open(path, O_RDWR)) < 0 || fstat(fd, &st) != 0) {
		perror(path);
		return (2);
	}
	len = st.st_size;
	if (len == 0) {
		(void) fprintf(stderr, "%s is empty\n", path);
		(void) close(fd);
		return (2);
	}
	base = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	(void) close(fd);
	if (base == MAP_FAILED) {
		perror("mmap");
		return (2);
	}
	/* Keep a page cached; this faults it in without dirtying it. */
	if (mlock(base, pagesize) != 0) {
		perror("mlock");
		return (2);
	}
	p = base;
	for (size_t off = 0; off < len; off += pagesize) {
		if (store)
			p[off] = ~p[off];
		else
			(void) p[off];
	}
	if ((fd = open(ready, O_WRONLY | O_CREAT, 0644)) < 0) {
		perror(ready);
		return (2);
	}
	(void) close(fd);
	(void) sigwait(&set, &sig);
	(void) munmap(base, len);
	return (0);
}

static int
resident(const char *path)
{
	struct stat st;
	size_t n = 0;
	int fd;

	if ((fd = open(path, O_RDONLY)) < 0 || fstat(fd, &st) != 0) {
		perror(path);
		return (2);
	}
	size_t pg = sysconf(_SC_PAGESIZE);
	size_t len = (st.st_size + pg - 1) / pg * pg;
	if (len > 0) {
		unsigned char *vec = malloc(len / pg);
		if (vec == NULL) {
			perror("malloc");
			return (2);
		}
		void *p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
		if (p == MAP_FAILED) {
			perror("mmap");
			return (2);
		}
		if (mincore(p, len, vec) != 0) {
			perror("mincore");
			return (2);
		}
		for (size_t i = 0; i < len / pg; i++)
			n += vec[i] & 1;
		(void) munmap(p, len);
		free(vec);
	}
	(void) close(fd);
	(void) printf("%zu\n", n);
	return (0);
}

static int
usage(void)
{
	(void) fprintf(stderr, "usage: content_fingerprint "
	    "get|size|buf|set|remove|listed|hold|resident ...\n");
	return (2);
}

int
main(int argc, char *argv[])
{
	unsigned char v[CFP_LEN * 2] = { 0 };
	ssize_t rc;

	if (argc < 3)
		return (usage());
	const char *cmd = argv[1];

	if (strcmp(cmd, "get") == 0) {
		rc = getxattr(argv[2], CFP_NAME, v, sizeof (v));
		print_value(rc, v);
	} else if (strcmp(cmd, "size") == 0) {
		print_size(getxattr(argv[2], CFP_NAME, NULL, 0));
	} else if (strcmp(cmd, "buf") == 0 && argc == 4) {
		size_t n = strtoul(argv[2], NULL, 0);
		if (n > sizeof (v))
			return (usage());
		print_size(getxattr(argv[3], CFP_NAME, v, n));
	} else if (strcmp(cmd, "set") == 0) {
		rc = setxattr(argv[2], CFP_NAME, v, CFP_LEN, 0);
		(void) printf("%s\n", rc == 0 ? "OK" : errname(errno));
	} else if (strcmp(cmd, "remove") == 0) {
		rc = removexattr(argv[2], CFP_NAME);
		(void) printf("%s\n", rc == 0 ? "OK" : errname(errno));
	} else if (strcmp(cmd, "listed") == 0) {
		char list[65536];
		rc = listxattr(argv[2], list, sizeof (list));
		if (rc < 0) {
			(void) printf("%s\n", errname(errno));
			return (0);
		}
		for (ssize_t off = 0; off < rc; off += strlen(list + off) + 1) {
			if (strcmp(list + off, CFP_NAME) == 0) {
				(void) printf("listed\n");
				return (0);
			}
		}
		(void) printf("unlisted\n");
	} else if (strcmp(cmd, "hold") == 0 && argc == 5) {
		return (hold(argv[2], argv[3], argv[4]));
	} else if (strcmp(cmd, "resident") == 0) {
		return (resident(argv[2]));
	} else {
		return (usage());
	}
	return (0);
}
