/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026, TrueNAS.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

/*
 * xattrutil: thin wrapper around the Linux xattr syscalls, for tests.
 *
 *   xattrutil set <path> <name>=<value>   lsetxattr(name, value)
 *   xattrutil set <path> <name>=          lsetxattr(name, "", 0)
 *   xattrutil set <path> <name>           lsetxattr(name, <stdin>)
 *   xattrutil get <path> <name>           lgetxattr, raw value to stdout
 *   xattrutil remove <path> <name>        lremovexattr
 *   xattrutil list <path>                 llistxattr, one name per line
 *
 * Names are passed to the kernel exactly as given; no namespace handling.
 *
 * -p <prefix>: for set/get/remove, "<prefix>." is prepended to the name.
 * For list, only names starting with "<prefix>." are output, with that
 * prefix removed.
 * Any syscall error is reported with perror() and exits 1.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <linux/limits.h>

/* XATTR_SIZE_MAX and XATTR_LIST_MAX are both 64K */
static char buf[XATTR_SIZE_MAX];

/* "<prefix>." if -p given, else NULL */
static char *prefix = NULL;
static size_t prefixlen = 0;

static void
usage(void)
{
	fprintf(stderr,
	    "usage: xattrutil [-p <prefix>] set <path> <name>[=[<value>]]\n"
	    "       xattrutil [-p <prefix>] get <path> <name>\n"
	    "       xattrutil [-p <prefix>] remove <path> <name>\n"
	    "       xattrutil [-p <prefix>] list <path>\n");
	exit(2);
}

static void
die(const char *s)
{
	perror(s);
	exit(1);
}

/*
 * Apply prefix to name. Not bounded; if it's too long, let the kernel
 * say so.
 */
static const char *
prefixed(const char *name)
{
	if (prefix == NULL)
		return (name);
	char *p;
	if (asprintf(&p, "%s%s", prefix, name) < 0)
		die("asprintf");
	return (p);
}

static void
write_all(const char *p, size_t len)
{
	while (len > 0) {
		ssize_t n = write(STDOUT_FILENO, p, len);
		if (n < 0)
			die("write");
		p += n;
		len -= n;
	}
}

static void
do_set(const char *path, char *arg)
{
	const char *value;
	size_t len;

	char *eq = strchr(arg, '=');
	if (eq != NULL) {
		*eq = '\0';
		value = eq + 1;
		len = strlen(value);
	} else {
		/* no '=', read value from stdin until EOF */
		len = 0;
		for (;;) {
			if (len == sizeof (buf)) {
				fprintf(stderr, "read: value too large\n");
				exit(1);
			}
			ssize_t n = read(STDIN_FILENO, buf + len,
			    sizeof (buf) - len);
			if (n < 0)
				die("read");
			if (n == 0)
				break;
			len += n;
		}
		value = buf;
	}

	if (lsetxattr(path, prefixed(arg), value, len, 0) < 0)
		die("lsetxattr");
}

static void
do_get(const char *path, const char *name)
{
	ssize_t len = lgetxattr(path, prefixed(name), buf, sizeof (buf));
	if (len < 0)
		die("lgetxattr");
	write_all(buf, len);
}

static void
do_remove(const char *path, const char *name)
{
	if (lremovexattr(path, prefixed(name)) < 0)
		die("lremovexattr");
}

static void
do_list(const char *path)
{
	ssize_t len = llistxattr(path, buf, sizeof (buf));
	if (len < 0)
		die("llistxattr");

	/* buf is a sequence of NUL-terminated names */
	for (char *p = buf; p < buf + len; p += strlen(p) + 1) {
		if (prefix == NULL)
			printf("%s\n", p);
		else if (strncmp(p, prefix, prefixlen) == 0)
			printf("%s\n", p + prefixlen);
	}
}

int
main(int argc, char **argv)
{
	int c;
	while ((c = getopt(argc, argv, "+p:")) != -1) {
		switch (c) {
		case 'p':
			free(prefix);
			if (asprintf(&prefix, "%s.", optarg) < 0)
				die("asprintf");
			prefixlen = strlen(prefix);
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;

	if (argc < 2)
		usage();

	const char *op = argv[0];
	const char *path = argv[1];

	if (strcmp(op, "set") == 0 && argc == 3)
		do_set(path, argv[2]);
	else if (strcmp(op, "get") == 0 && argc == 3)
		do_get(path, argv[2]);
	else if (strcmp(op, "remove") == 0 && argc == 3)
		do_remove(path, argv[2]);
	else if (strcmp(op, "list") == 0 && argc == 2)
		do_list(path);
	else
		usage();

	return (0);
}
