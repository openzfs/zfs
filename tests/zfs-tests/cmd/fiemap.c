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
 * Copyright (c) 2026 by the OpenZFS project.
 */

/*
 * Print the FS_IOC_FIEMAP map of a file for the ZTS fiemap tests.
 * One line per extent returned,
 *
 *	ext <logical> <physical> <length> <flags_hex> [flag names]
 *
 * then "mapped <count>".  With -u a last line "blocked 0" says a
 * write to the file returned while FIEMAP waited on a fault it took
 * zeroing the extent array, and "blocked 1" that it did not.  A
 * failure prints "error <errno> <strerror>" and exits 1.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <getopt.h>
#include <stdint.h>
#include <pthread.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/fiemap.h>
#include <linux/fs.h>
#include <linux/fiemap.h>
#include <linux/userfaultfd.h>

typedef unsigned long long u_ll;

/*
 * For -u.  FIEMAP zeroes the extent array before it takes any lock,
 * and the first fault comes from that.  The handler then starts a
 * one byte write to the file and waits up to 10 seconds for it to
 * return before resolving the fault.  Later faults are resolved at
 * once.
 */
typedef struct {
	int uf_fd;			/* the userfaultfd */
	int uf_wfd;			/* the file, for the write */
	size_t uf_pgsz;
	void *uf_zero;			/* a zeroed page */
	pthread_t uf_handler;
	pthread_t uf_writer;
	pthread_mutex_t uf_lock;
	pthread_cond_t uf_cv;
	int uf_started;
	int uf_done;
	int uf_werr;
	int uf_blocked;
} uf_state_t;

static void
print_flag_names(uint32_t f)
{
	struct { uint32_t bit; const char *name; } tbl[] = {
		{ FIEMAP_EXTENT_LAST,		"last" },
		{ FIEMAP_EXTENT_UNKNOWN,	"unknown" },
		{ FIEMAP_EXTENT_DELALLOC,	"delalloc" },
		{ FIEMAP_EXTENT_ENCODED,	"encoded" },
		{ FIEMAP_EXTENT_DATA_ENCRYPTED,	"encrypted" },
		{ FIEMAP_EXTENT_NOT_ALIGNED,	"not_aligned" },
		{ FIEMAP_EXTENT_DATA_INLINE,	"inline" },
		{ FIEMAP_EXTENT_UNWRITTEN,	"unwritten" },
		{ FIEMAP_EXTENT_MERGED,		"merged" },
		{ FIEMAP_EXTENT_SHARED,		"shared" },
	};

	for (size_t i = 0; i < sizeof (tbl) / sizeof (tbl[0]); i++) {
		if (f & tbl[i].bit)
			printf(" %s", tbl[i].name);
	}
}

static void
usage(void)
{
	fprintf(stderr, "usage: fiemap [-s start] [-l length] "
	    "[-c max_extents] [-f flags] [-SCNmux] <file>\n"
	    "  -s start        start offset in bytes, default 0\n"
	    "  -l length       length in bytes, default all\n"
	    "  -c max_extents  extent array size, 0 to count,\n"
	    "                  default 1024\n"
	    "  -f flags        request flags to add, as a number\n"
	    "  -S              FIEMAP_FLAG_SYNC\n"
	    "  -C              FIEMAP_FLAG_COPIES (ZFS)\n"
	    "  -N              FIEMAP_FLAG_NOMERGE (ZFS)\n"
	    "  -m              dirty the first page through a\n"
	    "                  shared mapping, with no msync()\n"
	    "  -u              put the extent array in a\n"
	    "                  userfaultfd region, and report\n"
	    "                  whether a write waited on it\n"
	    "  -x              FIEMAP_FLAG_XATTR\n");
}

static void *
uf_writer(void *arg)
{
	uf_state_t *u = arg;
	char b = 0;
	ssize_t n = pwrite(u->uf_wfd, &b, 1, 0);
	int werr = (n == 1) ? 0 : (n < 0) ? errno : EIO;

	pthread_mutex_lock(&u->uf_lock);
	u->uf_werr = werr;
	u->uf_done = 1;
	pthread_cond_signal(&u->uf_cv);
	pthread_mutex_unlock(&u->uf_lock);
	return (NULL);
}

static void *
uf_handler(void *arg)
{
	uf_state_t *u = arg;
	struct uffd_msg msg;
	int first = 1;

	for (;;) {
		ssize_t n = read(u->uf_fd, &msg, sizeof (msg));
		if (n < 0 && errno == EINTR)
			continue;
		if (n != sizeof (msg))
			break;
		if (msg.event != UFFD_EVENT_PAGEFAULT)
			continue;

		if (first) {
			struct timespec ts;
			int rc = 0;

			first = 0;
			pthread_mutex_lock(&u->uf_lock);
			u->uf_started = pthread_create(&u->uf_writer,
			    NULL, uf_writer, u) == 0;
			(void) clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_sec += 10;
			while (!u->uf_done && rc == 0) {
				rc = pthread_cond_timedwait(&u->uf_cv,
				    &u->uf_lock, &ts);
			}
			u->uf_blocked = !u->uf_done;
			pthread_mutex_unlock(&u->uf_lock);
		}

		struct uffdio_copy cp = {
			.dst = msg.arg.pagefault.address &
			    ~(uint64_t)(u->uf_pgsz - 1),
			.src = (uintptr_t)u->uf_zero,
			.len = u->uf_pgsz,
		};
		if (ioctl(u->uf_fd, UFFDIO_COPY, &cp) != 0 &&
		    errno != EEXIST) {
			int e = errno;

			printf("error %d %s\n", e, strerror(e));
			exit(1);
		}
	}
	return (NULL);
}

/* Register len bytes at start and start the fault handler. */
static int
uf_start(uf_state_t *u, const char *path, void *start, size_t len)
{
	struct uffdio_api api = { .api = UFFD_API };
	struct uffdio_register reg = {
		.range = { .start = (uintptr_t)start, .len = len },
		.mode = UFFDIO_REGISTER_MODE_MISSING,
	};

	u->uf_fd = syscall(__NR_userfaultfd, O_CLOEXEC);
	if (u->uf_fd < 0)
		return (errno);
	if (ioctl(u->uf_fd, UFFDIO_API, &api) != 0 ||
	    ioctl(u->uf_fd, UFFDIO_REGISTER, &reg) != 0)
		return (errno);
	u->uf_wfd = open(path, O_RDWR);
	if (u->uf_wfd < 0)
		return (errno);
	u->uf_zero = mmap(NULL, u->uf_pgsz, PROT_READ,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (u->uf_zero == MAP_FAILED)
		return (errno);
	return (pthread_create(&u->uf_handler, NULL, uf_handler, u));
}

int
main(int argc, char **argv)
{
	uint64_t start = 0, length = FIEMAP_MAX_OFFSET;
	uint32_t count = 1024;
	uint32_t flags = 0;
	int mmap_write = 0, fault = 0;
	int c;

	while ((c = getopt(argc, argv, "s:l:c:f:SCNmux")) != -1) {
		switch (c) {
		case 's': start = strtoull(optarg, NULL, 0); break;
		case 'l': length = strtoull(optarg, NULL, 0); break;
		case 'c': count = strtoul(optarg, NULL, 0); break;
		case 'f': flags |= strtoul(optarg, NULL, 0); break;
		case 'S': flags |= FIEMAP_FLAG_SYNC; break;
		case 'C': flags |= FIEMAP_FLAG_COPIES; break;
		case 'N': flags |= FIEMAP_FLAG_NOMERGE; break;
		case 'm': mmap_write = 1; break;
		case 'u': fault = 1; break;
		case 'x': flags |= FIEMAP_FLAG_XATTR; break;
		default: usage(); return (2);
		}
	}

	if (optind >= argc) {
		usage();
		return (2);
	}

	/* O_NONBLOCK so a FIFO opens without a writer. */
	int fd = open(argv[optind],
	    mmap_write ? O_RDWR : O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		printf("error %d %s\n", errno, strerror(errno));
		return (1);
	}

	size_t pgsz = sysconf(_SC_PAGESIZE);
	size_t esz = (size_t)count * sizeof (struct fiemap_extent);
	char *region = MAP_FAILED;
	size_t rlen = 0;
	struct fiemap *fm = NULL;
	uf_state_t u = {
		.uf_fd = -1,
		.uf_wfd = -1,
		.uf_pgsz = pgsz,
		.uf_zero = MAP_FAILED,
		.uf_lock = PTHREAD_MUTEX_INITIALIZER,
		.uf_cv = PTHREAD_COND_INITIALIZER,
		.uf_blocked = 1,
	};
	int error = 0;

	if (fault) {
		/* fm_extents[] starts on the second page. */
		size_t alen = (esz + pgsz - 1) / pgsz * pgsz;
		if (alen == 0)
			alen = pgsz;
		rlen = pgsz + alen;
		region = mmap(NULL, rlen, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (region == MAP_FAILED) {
			error = errno;
		} else {
			fm = (struct fiemap *)(region + pgsz -
			    sizeof (struct fiemap));
			error = uf_start(&u, argv[optind],
			    region + pgsz, alen);
		}
	} else {
		fm = calloc(1, sizeof (struct fiemap) + esz);
		if (fm == NULL)
			error = ENOMEM;
	}
	if (error != 0) {
		printf("error %d %s\n", error, strerror(error));
		close(fd);
		return (1);
	}

	fm->fm_start = start;
	fm->fm_length = length;
	fm->fm_flags = flags;
	fm->fm_extent_count = count;

	/* With -m the first page is dirty in the page cache only. */
	void *map = MAP_FAILED;
	if (mmap_write) {
		map = mmap(NULL, pgsz, PROT_READ | PROT_WRITE,
		    MAP_SHARED, fd, 0);
		if (map == MAP_FAILED)
			error = errno;
		else
			memset(map, 0x5a, pgsz);
	}

	if (error == 0 && ioctl(fd, FS_IOC_FIEMAP, fm) < 0)
		error = errno;
	if (map != MAP_FAILED)
		(void) munmap(map, pgsz);
	int blocked = 0;
	if (fault) {
		pthread_mutex_lock(&u.uf_lock);
		int started = u.uf_started;
		blocked = u.uf_blocked;
		pthread_mutex_unlock(&u.uf_lock);
		if (started)
			(void) pthread_join(u.uf_writer, NULL);
		if (error == 0)
			error = u.uf_werr;
	}
	if (error != 0) {
		printf("error %d %s\n", error, strerror(error));
		if (fault)
			(void) munmap(region, rlen);
		else
			free(fm);
		close(fd);
		return (1);
	}

	/* A count request returns no extents. */
	uint32_t n = fm->fm_mapped_extents < count ?
	    fm->fm_mapped_extents : count;
	for (uint32_t i = 0; i < n; i++) {
		struct fiemap_extent *e = &fm->fm_extents[i];
		printf("ext %llu %llu %llu 0x%x",
		    (u_ll)e->fe_logical, (u_ll)e->fe_physical,
		    (u_ll)e->fe_length, e->fe_flags);
		print_flag_names(e->fe_flags);
		printf("\n");
	}
	printf("mapped %u\n", fm->fm_mapped_extents);
	if (fault)
		printf("blocked %d\n", blocked);

	if (fault)
		(void) munmap(region, rlen);
	else
		free(fm);
	close(fd);
	return (0);
}
