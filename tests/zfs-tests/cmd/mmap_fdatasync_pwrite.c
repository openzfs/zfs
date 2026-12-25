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
 * mmap_fdatasync_pwrite [-r | -s] FILE SECONDS
 *
 * After the reproducer in openzfs/zfs#20227. One process, four threads, on
 * a one-page FILE that is mapped MAP_SHARED, for SECONDS:
 *
 *   S  stores into the page through the mapping, in a loop;
 *   C  calls fdatasync(), in a loop;
 *   F  calls fdatasync(), in a loop; with -r (Linux only), calls
 *      sync_file_range(WAIT_BEFORE|WRITE|WAIT_AFTER) instead, which writes
 *      the page back in WB_SYNC_ALL mode since Linux 5.2; with -s (Linux
 *      only), calls syncfs(), which writes it back in WB_SYNC_ALL mode on
 *      every kernel;
 *   P  pwrite()s the page's own current bytes back over it, in a loop.
 *
 * A pwrite() and an fdatasync() run first, so the dataset's intent log
 * exists before the threads start.
 *
 * Prints "<n> S=.. C=.. F=.. P=.." once a second, and exits 0 at the end if
 * every thread made progress. If the threads deadlock, the counters stop
 * and the process never exits: the caller must watch it with a time limit.
 */

#ifndef _GNU_SOURCE
#define	_GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define	PS	4096

static int fd;
static volatile uint64_t *map;
static volatile int stop;
static uint64_t counts[4];
#ifdef __linux__
static int use_sfr;
static int use_syncfs;
#endif

static void
count(int i)
{
	__atomic_fetch_add(&counts[i], 1, __ATOMIC_RELAXED);
}

static void *
storer(void *arg)
{
	(void) arg;
	uint64_t gen = 0;

	while (!stop) {
		gen++;
		map[gen & (PS / sizeof (uint64_t) - 1)] = gen;
		count(0);
	}
	return (NULL);
}

static void *
syncer(void *arg)
{
	int i = (int)(intptr_t)arg;

	while (!stop) {
#ifdef __linux__
		if (i == 2 && use_sfr) {
			if (sync_file_range(fd, 0, 0,
			    SYNC_FILE_RANGE_WAIT_BEFORE |
			    SYNC_FILE_RANGE_WRITE |
			    SYNC_FILE_RANGE_WAIT_AFTER) != 0) {
				perror("sync_file_range");
				exit(2);
			}
			count(i);
			continue;
		}
		if (i == 2 && use_syncfs) {
			if (syncfs(fd) != 0) {
				perror("syncfs");
				exit(2);
			}
			count(i);
			continue;
		}
#endif
		if (fdatasync(fd) != 0) {
			perror("fdatasync");
			exit(2);
		}
		count(i);
	}
	return (NULL);
}

static void *
writer(void *arg)
{
	(void) arg;
	static char buf[PS];

	while (!stop) {
		memcpy(buf, (const void *)map, PS);
		if (pwrite(fd, buf, PS, 0) != PS) {
			perror("pwrite");
			exit(2);
		}
		count(3);
	}
	return (NULL);
}

int
main(int argc, char **argv)
{
	static char zero[PS];
	pthread_t t[4];
	void *(*fn[4])(void *) = { storer, syncer, syncer, writer };
	int secs, i, c;

	while ((c = getopt(argc, argv, "rs")) != -1) {
		switch (c) {
#ifdef __linux__
		case 'r':
			use_sfr = 1;
			break;
		case 's':
			use_syncfs = 1;
			break;
#endif
		default:
			goto usage;
		}
	}
	if (argc - optind != 2) {
usage:
		(void) fprintf(stderr, "usage: %s [-r | -s] FILE SECONDS\n",
		    argv[0]);
		return (2);
	}
	secs = atoi(argv[optind + 1]);

	fd = open(argv[optind], O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || ftruncate(fd, PS) != 0) {
		perror(argv[optind]);
		return (2);
	}
	map = mmap(NULL, PS, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		perror("mmap");
		return (2);
	}
	if (pwrite(fd, zero, PS, 0) != PS || fdatasync(fd) != 0) {
		perror("prewarm");
		return (2);
	}

	for (i = 0; i < 4; i++) {
		if ((errno = pthread_create(&t[i], NULL, fn[i],
		    (void *)(intptr_t)i)) != 0) {
			perror("pthread_create");
			return (2);
		}
	}

	for (i = 1; i <= secs; i++) {
		(void) sleep(1);
		(void) printf("%d S=%llu C=%llu F=%llu P=%llu\n", i,
		    (unsigned long long)counts[0],
		    (unsigned long long)counts[1],
		    (unsigned long long)counts[2],
		    (unsigned long long)counts[3]);
		(void) fflush(stdout);
	}

	stop = 1;
	for (i = 0; i < 4; i++)
		(void) pthread_join(t[i], NULL);

	for (i = 0; i < 4; i++) {
		if (counts[i] == 0) {
			(void) fprintf(stderr, "thread %d made no progress\n",
			    i);
			return (1);
		}
	}
	return (0);
}
