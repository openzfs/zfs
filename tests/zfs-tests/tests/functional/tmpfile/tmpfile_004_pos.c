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
 * Copyright (c) 2026, Wizard. All rights reserved.
 */

#ifndef _GNU_SOURCE
#define	_GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <err.h>

#ifndef O_TMPFILE
#define	O_TMPFILE	(020000000|O_DIRECTORY)
#endif

/*
 * DESCRIPTION:
 *	Verify mmap(2) dirty pages on O_TMPFILE inodes are written back
 *	both while unlinked and across linkat(2).
 *
 * STRATEGY:
 *	1. Create an unlinked O_TMPFILE, dirty 16 MiB via mmap(2), call
 *	   syncfs(2) while keeping the fd open, and verify dirty pages are
 *	   written out via /proc/vmstat.
 *	2. Create an O_TMPFILE, write a pattern via mmap(2), linkat(2) it
 *	   into TESTDIR, freeze/export/import the pool (when TESTPOOL is
 *	   set), and verify on-disk contents match.
 *	3. Overwrite the linked file via mmap(2), call syncfs(2) without
 *	   fsync(2), freeze/export/import the pool, and verify the updated
 *	   contents were flushed.
 */

#define	UNLINKED_LEN	(16UL * 1024 * 1024)
#define	LINKED_LEN	(256UL * 1024)

static long
read_vmstat(const char *key)
{
	FILE *fp;
	char name[64];
	long val, res = -1;

	fp = fopen("/proc/vmstat", "r");
	if (fp == NULL)
		err(1, "fopen(/proc/vmstat)");

	while (fscanf(fp, "%63s %ld", name, &val) == 2) {
		if (strcmp(name, key) == 0) {
			res = val;
			break;
		}
	}
	(void) fclose(fp);

	if (res < 0)
		errx(1, "missing %s in /proc/vmstat", key);
	return (res);
}

static void
run_zpool(const char *op)
{
	int ret;
	char cmd[128];

	(void) snprintf(cmd, sizeof (cmd), "sudo -E zpool %s $TESTPOOL", op);
	ret = system(cmd);
	if (ret != 0) {
		if (ret == -1)
			err(1, "system(zpool %s)", op);
		errx(1, "zpool %s exited %d", op, WEXITSTATUS(ret));
	}
}

static void
fill_mmap(int fd, size_t len, uint8_t seed)
{
	uint8_t *p;

	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED)
		err(1, "mmap");

	for (size_t i = 0; i < len; i++)
		p[i] = (uint8_t)(seed ^ (i & 0xFF));

	if (munmap(p, len) != 0)
		err(1, "munmap");
}

static void
verify_file(const char *path, size_t len, uint8_t seed)
{
	struct stat st;
	uint8_t *buf;
	ssize_t n;
	int fd;

	buf = malloc(len);
	if (buf == NULL)
		err(1, "malloc");

	fd = open(path, O_RDONLY);
	if (fd < 0)
		err(1, "open(%s)", path);

	if (fstat(fd, &st) != 0)
		err(1, "fstat(%s)", path);
	if (st.st_blocks <= 1)
		errx(1, "expected allocated blocks on %s, got %lld",
		    path, (long long)st.st_blocks);

	n = pread(fd, buf, len, 0);
	if (n != (ssize_t)len)
		errx(1, "short pread(%s): %zd != %zu", path, n, len);

	for (size_t i = 0; i < len; i++) {
		uint8_t exp = (uint8_t)(seed ^ (i & 0xFF));
		if (buf[i] != exp) {
			errx(1, "corrupted byte at %zu in %s: got 0x%02x, "
			    "expected 0x%02x", i, path, buf[i], exp);
		}
	}

	(void) close(fd);
	free(buf);
}

static void
test_unlinked_writeback(const char *testdir)
{
	long pgsize = sysconf(_SC_PAGESIZE);
	long npages = (long)(UNLINKED_LEN / (size_t)pgsize);
	long written_before, written_after, dirty_before, dirty_after;
	int fd;

	fd = open(testdir, O_RDWR | O_TMPFILE, 0600);
	if (fd < 0)
		err(1, "open(O_TMPFILE)");

	if (ftruncate(fd, UNLINKED_LEN) != 0)
		err(1, "ftruncate");

	if (syncfs(fd) != 0)
		err(1, "syncfs(baseline)");
	dirty_before = read_vmstat("nr_dirty");
	written_before = read_vmstat("nr_written");

	fill_mmap(fd, UNLINKED_LEN, 0x3C);

	if (syncfs(fd) != 0)
		err(1, "syncfs(unlinked)");
	written_after = read_vmstat("nr_written");
	dirty_after = read_vmstat("nr_dirty");

	if (written_after - written_before < npages / 2) {
		errx(1, "unlinked O_TMPFILE mmap pages not written back: "
		    "nr_written delta=%ld (expected >= %ld), "
		    "nr_dirty %ld -> %ld",
		    written_after - written_before, npages / 2,
		    dirty_before, dirty_after);
	}

	(void) close(fd);
}

static void
test_linked_durability_and_syncfs(const char *testdir, const char *testfile)
{
	const char *pool = getenv("TESTPOOL");
	char spath[1024], dpath[1024];
	long written_before, written_after;
	long pgsize = sysconf(_SC_PAGESIZE);
	long npages = (long)(LINKED_LEN / (size_t)pgsize);
	int fd;

	(void) snprintf(dpath, sizeof (dpath), "%s/%s", testdir, testfile);
	(void) unlink(dpath);

	fd = open(testdir, O_RDWR | O_TMPFILE, 0600);
	if (fd < 0)
		err(1, "open(O_TMPFILE)");

	if (ftruncate(fd, LINKED_LEN) != 0)
		err(1, "ftruncate");

	fill_mmap(fd, LINKED_LEN, 0x5A);

	(void) snprintf(spath, sizeof (spath), "/proc/self/fd/%d", fd);
	if (linkat(AT_FDCWD, spath, AT_FDCWD, dpath, AT_SYMLINK_FOLLOW) != 0)
		err(1, "linkat");

	if (pool != NULL && pool[0] != '\0') {
		run_zpool("freeze");
		(void) close(fd);
		run_zpool("export");
		run_zpool("import");
	} else {
		(void) close(fd);
	}

	verify_file(dpath, LINKED_LEN, 0x5A);

	fd = open(dpath, O_RDWR);
	if (fd < 0)
		err(1, "open(%s)", dpath);

	written_before = read_vmstat("nr_written");
	fill_mmap(fd, LINKED_LEN, 0xA5);

	if (syncfs(fd) != 0)
		err(1, "syncfs(linked)");
	written_after = read_vmstat("nr_written");
	(void) close(fd);

	if (written_after - written_before < npages / 2) {
		errx(1, "linked O_TMPFILE mmap redirty skipped by syncfs: "
		    "nr_written delta=%ld (expected >= %ld)",
		    written_after - written_before, npages / 2);
	}

	if (pool != NULL && pool[0] != '\0') {
		run_zpool("freeze");
		run_zpool("export");
		run_zpool("import");
	}

	verify_file(dpath, LINKED_LEN, 0xA5);
	if (unlink(dpath) != 0)
		err(1, "unlink(%s)", dpath);
}

int
main(void)
{
	const char *testdir = getenv("TESTDIR");
	const char *testfile = getenv("TESTFILE0");

	(void) fprintf(stdout,
	    "Verify O_TMPFILE mmap dirty pages write back properly.\n");

	if (testdir == NULL)
		errx(1, "getenv(\"TESTDIR\")");
	if (testfile == NULL)
		errx(1, "getenv(\"TESTFILE0\")");

	test_unlinked_writeback(testdir);
	test_linked_durability_and_syncfs(testdir, testfile);

	return (0);
}
