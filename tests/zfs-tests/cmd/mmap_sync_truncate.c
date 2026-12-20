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
 * Write back a dirty page of a shared mapping with msync(MS_SYNC) while
 * ftruncate() cuts the file short of the page, then extend the file again
 * and check that the page reads back as zeros.  If the writeback writes
 * the page after the truncate has freed the end of the file, its data
 * lands past the new end of file, and extending the file brings it back.
 *
 * usage: mmap_sync_truncate <file> <seconds>
 *
 * Each loop stores into the page at 712M of a 768M file through a shared
 * mapping, runs msync() on the page and ftruncate() to 48M at the same
 * time from two threads, extends the file to 768M again and reads the
 * page.  It loops for <seconds> seconds, or until the page reads back
 * with data.  Exits 0 if the page always read back as zeros, 1 if it did
 * not, and 2 on errors.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define	BIG_SIZE	(768L << 20)
#define	PAGE_OFF	(712L << 20)
#define	SMALL_SIZE	(48L << 20)

static int fd;
static char *map;
static long psz;
static pthread_barrier_t barrier;
static int sync_err;
static int trunc_err;

static __attribute__((noreturn)) void
fail(const char *what)
{
	perror(what);
	exit(2);
}

static void *
syncer(void *arg)
{
	(void) arg;
	(void) pthread_barrier_wait(&barrier);
	if (msync(map + PAGE_OFF, psz, MS_SYNC) != 0)
		sync_err = errno;
	return (NULL);
}

static void *
truncater(void *arg)
{
	(void) arg;
	(void) pthread_barrier_wait(&barrier);
	if (ftruncate(fd, SMALL_SIZE) != 0)
		trunc_err = errno;
	return (NULL);
}

int
main(int argc, char *argv[])
{
	pthread_t sync_tid, trunc_tid;
	struct stat st;
	time_t end;
	char *buf;
	long i;

	if (argc != 3) {
		(void) fprintf(stderr,
		    "usage: mmap_sync_truncate <file> <seconds>\n");
		exit(2);
	}
	end = time(NULL) + atol(argv[2]);

	if ((psz = sysconf(_SC_PAGESIZE)) <= 0)
		fail("sysconf");
	if ((buf = malloc(psz)) == NULL)
		fail("malloc");
	if ((errno = pthread_barrier_init(&barrier, NULL, 2)) != 0)
		fail("pthread_barrier_init");

	fd = open(argv[1], O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		fail("open");
	if (ftruncate(fd, BIG_SIZE) != 0)
		fail("ftruncate");

	for (i = 0; time(NULL) < end; i++) {
		map = mmap(NULL, BIG_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
		    fd, 0);
		if (map == MAP_FAILED)
			fail("mmap");
		map[PAGE_OFF] = (char)(i | 1);

		if ((errno = pthread_create(&sync_tid, NULL, syncer,
		    NULL)) != 0)
			fail("pthread_create");
		if ((errno = pthread_create(&trunc_tid, NULL, truncater,
		    NULL)) != 0)
			fail("pthread_create");
		(void) pthread_join(sync_tid, NULL);
		(void) pthread_join(trunc_tid, NULL);
		if ((errno = sync_err) != 0)
			fail("msync");
		if ((errno = trunc_err) != 0)
			fail("ftruncate");
		if (munmap(map, BIG_SIZE) != 0)
			fail("munmap");

		if (fstat(fd, &st) != 0)
			fail("fstat");
		if (st.st_size != SMALL_SIZE) {
			(void) fprintf(stderr,
			    "loop %ld: size %lld, not %lld\n", i,
			    (long long)st.st_size, (long long)SMALL_SIZE);
			exit(2);
		}

		if (ftruncate(fd, BIG_SIZE) != 0)
			fail("ftruncate");
		if (pread(fd, buf, psz, PAGE_OFF) != psz)
			fail("pread");
		for (long j = 0; j < psz; j++) {
			if (buf[j] != 0) {
				(void) printf("loop %ld: byte %ld of the page "
				    "at %lld reads 0x%02x, not 0\n", i, j,
				    (long long)PAGE_OFF,
				    (unsigned char)buf[j]);
				exit(1);
			}
		}
	}

	(void) printf("%ld loops, the page always read back as zeros\n", i);
	return (0);
}
