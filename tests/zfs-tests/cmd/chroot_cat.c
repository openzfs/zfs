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
 * Change the root to <root> and copy <file>, a path inside the new
 * root, to standard output.  No program or library is needed inside
 * <root>, as everything is loaded before the root changes.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	char buf[4096];
	ssize_t n, w, off;
	int fd;

	if (argc != 3) {
		fprintf(stderr, "usage: %s <root> <file>\n", argv[0]);
		return (2);
	}

	if (chroot(argv[1]) != 0) {
		perror("chroot");
		return (1);
	}
	if (chdir("/") != 0) {
		perror("chdir");
		return (1);
	}
	fd = open(argv[2], O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		perror("open");
		return (1);
	}
	for (;;) {
		n = read(fd, buf, sizeof (buf));
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			perror("read");
			return (1);
		}
		if (n == 0)
			break;
		for (off = 0; off < n; off += w) {
			w = write(STDOUT_FILENO, buf + off, n - off);
			if (w < 0 && errno == EINTR) {
				w = 0;
				continue;
			}
			if (w < 0) {
				perror("write");
				return (1);
			}
		}
	}
	(void) close(fd);
	return (0);
}
