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
 *	Verify mmap(2) writeback on O_TMPFILE inodes while unlinked, at
 *	linkat(2), and after linking through the original descriptor.
 *
 * STRATEGY:
 *	1. Dirty 16 MiB on an unlinked O_TMPFILE and call syncfs(2) with
 *	   the descriptor open. Check nr_written in /proc/vmstat (#15715).
 *	2. Link three mmap-written files of different sizes, keeping all
 *	   descriptors open. Verify zpl_link() flushed the data before
 *	   the transaction group containing each link was committed.
 *	3. Link a new O_TMPFILE, overwrite it via mmap(2) on the original
 *	   descriptor, and call syncfs(2). Verify the new data (#20086).
 *
 *	When TESTPOOL is set and nonempty, steps 2 and 3 freeze the pool
 *	before closing the descriptors, then export and reimport it before
 *	verifying file sizes, allocated blocks, and contents.
 */

#define	UNLINKED_LEN	(16UL * 1024 * 1024)

static long long
read_vmstat(const char *key)
{
	FILE *fp;
	char name[64];
	long long val, res = -1;

	fp = fopen("/proc/vmstat", "r");
	if (fp == NULL)
		err(1, "fopen(/proc/vmstat)");

	while (fscanf(fp, "%63s %lld", name, &val) == 2) {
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

	(void) snprintf(cmd, sizeof (cmd), "zpool %s $TESTPOOL", op);
	ret = system(cmd);
	if (ret == -1)
		err(1, "system(zpool %s)", op);
	if (WIFSIGNALED(ret))
		errx(1, "zpool %s killed by signal %d", op, WTERMSIG(ret));
	if (!WIFEXITED(ret))
		errx(1, "zpool %s unexpected status %d", op, ret);
	if (WEXITSTATUS(ret) != 0)
		errx(1, "zpool %s exited %d", op, WEXITSTATUS(ret));
}

/* SplitMix64 produces reproducible data without short repeating patterns. */
static uint64_t
next_u64(uint64_t *state)
{
	uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);

	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return (z ^ (z >> 31));
}

static void
fill_bytes(uint8_t *p, size_t len, uint64_t *state)
{
	while (len > 0) {
		uint64_t word = next_u64(state);
		size_t n = len < sizeof (word) ? len : sizeof (word);

		(void) memcpy(p, &word, n);
		p += n;
		len -= n;
	}
}

static void
fill_mmap(int fd, size_t len, uint64_t seed)
{
	uint8_t *p;

	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED)
		err(1, "mmap");

	fill_bytes(p, len, &seed);

	if (munmap(p, len) != 0)
		err(1, "munmap");
}

static void
verify_file(const char *path, size_t len, uint64_t seed)
{
	struct stat st;
	uint8_t buf[4096], expected[sizeof (buf)];
	size_t off = 0;
	int fd;

	fd = open(path, O_RDONLY | O_NOFOLLOW);
	if (fd < 0)
		err(1, "open(%s)", path);

	if (fstat(fd, &st) != 0)
		err(1, "fstat(%s)", path);
	if (st.st_size != (off_t)len)
		errx(1, "size of %s is %lld, expected %zu",
		    path, (long long)st.st_size, len);
	if (st.st_blocks <= 1)
		errx(1, "expected allocated blocks on %s, got %lld",
		    path, (long long)st.st_blocks);

	/* Only the final chunk may end partway through a PRNG word. */
	while (off < len) {
		size_t chunk = len - off;
		size_t left;

		if (chunk > sizeof (buf))
			chunk = sizeof (buf);
		left = chunk;
		while (left > 0) {
			ssize_t n = read(fd, buf + (chunk - left), left);

			if (n < 0) {
				if (errno == EINTR)
					continue;
				err(1, "read(%s)", path);
			}
			if (n == 0)
				errx(1, "unexpected EOF in %s at %zu",
				    path, off + chunk - left);
			left -= (size_t)n;
		}

		fill_bytes(expected, chunk, &seed);
		for (size_t i = 0; i < chunk; i++) {
			if (buf[i] != expected[i]) {
				errx(1, "corrupted byte at %zu in %s: "
				    "got 0x%02x, expected 0x%02x",
				    off + i, path, buf[i], expected[i]);
			}
		}
		off += chunk;
	}

	(void) close(fd);
}

static void
test_unlinked_writeback(const char *testdir)
{
	long pgsize = sysconf(_SC_PAGESIZE);
	long long npages = (long long)(UNLINKED_LEN / (size_t)pgsize);
	long long written_before, written_after, dirty_before, dirty_after;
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

	fill_mmap(fd, UNLINKED_LEN, 0x3c6ef372fe94f82bULL);

	if (syncfs(fd) != 0)
		err(1, "syncfs(unlinked)");
	written_after = read_vmstat("nr_written");
	dirty_after = read_vmstat("nr_dirty");

	if (written_after - written_before < npages / 2) {
		errx(1, "unlinked O_TMPFILE mmap pages not written back: "
		    "nr_written delta=%lld (expected >= %lld), "
		    "nr_dirty %lld -> %lld",
		    written_after - written_before, npages / 2,
		    dirty_before, dirty_after);
	}

	(void) close(fd);
}

static int
create_linked_tmpfile(const char *testdir, const char *path, size_t len,
    uint64_t seed)
{
	char spath[64];
	int fd;

	(void) unlink(path);
	fd = open(testdir, O_RDWR | O_TMPFILE, 0600);
	if (fd < 0)
		err(1, "open(O_TMPFILE)");
	if (ftruncate(fd, (off_t)len) != 0)
		err(1, "ftruncate");

	fill_mmap(fd, len, seed);

	(void) snprintf(spath, sizeof (spath), "/proc/self/fd/%d", fd);
	if (linkat(AT_FDCWD, spath, AT_FDCWD, path, AT_SYMLINK_FOLLOW) != 0)
		err(1, "linkat(%s)", path);

	return (fd);
}

static void
close_and_reimport(const int *fds, size_t count)
{
	const char *pool = getenv("TESTPOOL");
	int have_pool = pool != NULL && pool[0] != '\0';

	/* Freeze first so close-time writeback cannot mask lost writes. */
	if (have_pool)
		run_zpool("freeze");
	for (size_t i = 0; i < count; i++)
		(void) close(fds[i]);
	if (have_pool) {
		run_zpool("export");
		run_zpool("import");
	}
}

static void
test_linkat_durability(const char *testdir, const char *testfile)
{
	static const struct {
		size_t len;
		uint64_t seed;
	} files[] = {
		{ 64 * 1024, 0x6a09e667f3bcc909ULL },
		{ 512 * 1024, 0xbb67ae8584caa73bULL },
		{ 2 * 1024 * 1024, 0xa54ff53a5f1d36f1ULL }
	};
	enum { NFILES = sizeof (files) / sizeof (files[0]) };
	char *dpath[NFILES];
	int fds[NFILES];

	for (size_t i = 0; i < NFILES; i++) {
		if (asprintf(&dpath[i], "%s/%s.%zu", testdir, testfile, i) < 0)
			err(1, "asprintf");
		fds[i] = create_linked_tmpfile(testdir, dpath[i],
		    files[i].len, files[i].seed);
	}
	close_and_reimport(fds, NFILES);

	for (size_t i = 0; i < NFILES; i++)
		verify_file(dpath[i], files[i].len, files[i].seed);
	for (size_t i = 0; i < NFILES; i++) {
		if (unlink(dpath[i]) != 0)
			err(1, "unlink(%s)", dpath[i]);
		free(dpath[i]);
	}
}

static void
test_post_link_orig_fd_syncfs(const char *testdir, const char *testfile)
{
	const size_t len = 512 * 1024;
	const uint64_t seed_a = 0x510e527fade682d1ULL;
	const uint64_t seed_b = 0x9b05688c2b3e6c1fULL;
	char *dpath;
	int fd;

	if (asprintf(&dpath, "%s/%s", testdir, testfile) < 0)
		err(1, "asprintf");
	fd = create_linked_tmpfile(testdir, dpath, len, seed_a);

	/* Keep the original fake-hashed O_TMPFILE inode for syncfs(2). */
	fill_mmap(fd, len, seed_b);
	if (syncfs(fd) != 0)
		err(1, "syncfs(linked)");
	close_and_reimport(&fd, 1);

	verify_file(dpath, len, seed_b);
	if (unlink(dpath) != 0)
		err(1, "unlink(%s)", dpath);
	free(dpath);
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
	test_linkat_durability(testdir, testfile);
	test_post_link_orig_fd_syncfs(testdir, testfile);

	return (0);
}
