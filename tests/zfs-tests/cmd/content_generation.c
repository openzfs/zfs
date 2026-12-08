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
 * Exercise the openzfs.file.content_generation extended attribute.  Each
 * command prints its result, either a value or the name of the errno, so that
 * tests can compare them.  The exit status is non-zero only for usage and
 * setup errors.  The VFS lets a caller read the attribute only if it may read
 * the file, so the result depends on the caller's credentials.
 *
 *   get FILE                the generation in hex
 *   size FILE               the size a size query reports
 *   buf N FILE              the size a read into an N-byte buffer reports
 *   set FILE | remove FILE  the result of setting or removing the attribute
 *   listed FILE             whether listxattr(2) names the attribute
 *   hold FILE r|w READY     map FILE shared and writable, lock its first page
 *                           in memory, read or change a byte in every page,
 *                           create READY and wait for SIGTERM before unmapping
 *   resident FILE           the number of pages of FILE in the page cache,
 *                           from mincore(2) on a mapping it never touches
 *   stress DIR SECONDS      writers change files in DIR in alternating time
 *                           slots, with writes, truncations, hole punches
 *                           and stores through a mapping, each leaving a
 *                           content never seen before; readers read content,
 *                           value, content and value, and tie a value to the
 *                           content it was read between.  A value of a file
 *                           tied to two of its contents is a violation.
 *                           Prints the counts, and exits non-zero on a
 *                           violation, an error or too few observations.
 */

#include <sys/mman.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define	CGEN_NAME	"openzfs.file.content_generation"
#define	CGEN_LEN	32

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
	} else if (rc != CGEN_LEN) {
		(void) printf("SIZE%zd\n", rc);
	} else {
		for (int i = 0; i < CGEN_LEN; i++)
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

#define	S_FILES		8
#define	S_WRITERS	4
#define	S_READERS	4
#define	S_MAXSIZE	(1024 * 1024)
#define	S_MAXWRITE	(256 * 1024)
#define	S_SLOT_MS	1500
#define	S_TABLE		(1 << 18)

typedef struct s_entry {
	unsigned char	se_value[CGEN_LEN];
	uint64_t	se_digest;
	int		se_file;
	int		se_used;
} s_entry_t;

static s_entry_t *s_table;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int s_stop;
static uint64_t s_start;
static char s_path[S_FILES][PATH_MAX];
static uint64_t s_ok, s_distinct, s_violations, s_writes, s_eagain;
static uint64_t s_errors, s_stamp;
/* Writers take turns on a file, so that no truncation hits a mapping. */
static pthread_mutex_t s_flock[S_FILES];

static uint64_t
s_now_ms(void)
{
	struct timespec ts;

	(void) clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static uint64_t
s_rand(uint64_t *x)
{
	*x ^= *x << 13;
	*x ^= *x >> 7;
	*x ^= *x << 17;
	return (*x);
}

/* Writers leave each file alone in every other slot, so that it syncs. */
static int
s_active(int i)
{
	return ((((s_now_ms() - s_start) / S_SLOT_MS) + i) % 2 == 0);
}

/*
 * Store a new stamp, never used before, in the first 8 bytes of the file, so
 * that no content repeats: a reader that sees the same content twice knows
 * the file did not change in between.
 */
static int
s_restamp(int fd)
{
	uint64_t stamp = __atomic_add_fetch(&s_stamp, 1, __ATOMIC_RELAXED);

	return (pwrite(fd, &stamp, sizeof (stamp), 0) == sizeof (stamp));
}

static int
s_mmap_store(int fd, uint64_t *x)
{
	struct stat st;
	unsigned char *p;
	uint64_t stamp;
	size_t len;

	if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof (stamp))
		return (0);
	len = st.st_size;
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED)
		return (0);
	for (int i = 0; i < 16; i++)
		p[s_rand(x) % len] = (unsigned char)s_rand(x);
	stamp = __atomic_add_fetch(&s_stamp, 1, __ATOMIC_RELAXED);
	(void) memcpy(p, &stamp, sizeof (stamp));
	/*
	 * Write the pages back now: left to the kernel, they could stay dirty
	 * for the whole dirty expiry, and the file would never be quiet.
	 */
	int rc = (msync(p, len, MS_SYNC) == 0);
	(void) munmap(p, len);
	return (rc);
}

static void *
s_writer(void *arg)
{
	uint64_t x = 0x9e3779b97f4a7c15ULL * ((uintptr_t)arg + 1);
	unsigned char *buf = malloc(S_MAXWRITE);

	if (buf == NULL)
		return (NULL);
	while (!s_stop) {
		int i = s_rand(&x) % S_FILES;
		int fd;

		if (!s_active(i)) {
			(void) usleep(1000);
			continue;
		}
		(void) pthread_mutex_lock(&s_flock[i]);
		if ((fd = open(s_path[i], O_RDWR)) < 0) {
			(void) pthread_mutex_unlock(&s_flock[i]);
			continue;
		}
		uint64_t op = s_rand(&x) % 10;
		off_t off = 8 + s_rand(&x) % (S_MAXSIZE - 8);
		size_t len = 1 + s_rand(&x) % S_MAXWRITE;
		int rc;
		if (op < 5) {
			for (size_t j = 0; j < len; j += 8) {
				uint64_t r = s_rand(&x);
				(void) memcpy(buf + j, &r,
				    len - j < 8 ? len - j : 8);
			}
			rc = (pwrite(fd, buf, len, off) == (ssize_t)len);
		} else if (op < 7) {
			rc = (ftruncate(fd, off) == 0);
		} else if (op < 9) {
			rc = (fallocate(fd,
			    FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE,
			    off, len) == 0);
		} else {
			rc = s_mmap_store(fd, &x);
		}
		/* A store through the mapping already holds its stamp. */
		if (rc && op < 9)
			rc = s_restamp(fd);
		(void) close(fd);
		(void) pthread_mutex_unlock(&s_flock[i]);
		if (rc)
			__atomic_add_fetch(&s_writes, 1, __ATOMIC_RELAXED);
	}
	free(buf);
	return (NULL);
}

/* FNV-1a over the content and its length. */
static int
s_digest(int fd, unsigned char *buf, uint64_t *digest)
{
	uint64_t h = 0xcbf29ce484222325ULL;
	uint64_t total = 0;
	ssize_t n;

	while ((n = pread(fd, buf, S_MAXWRITE, total)) > 0) {
		for (ssize_t j = 0; j < n; j++) {
			h ^= buf[j];
			h *= 0x100000001b3ULL;
		}
		total += n;
	}
	if (n < 0)
		return (-1);
	*digest = h ^ total;
	return (0);
}

/* Values are compared per file: different files may have equal values. */
static void
s_record(int file, const unsigned char *value, uint64_t digest)
{
	uint64_t k;

	(void) memcpy(&k, value, sizeof (k));
	(void) pthread_mutex_lock(&s_lock);
	s_ok++;
	for (uint64_t probe = 0; probe < S_TABLE; probe++) {
		s_entry_t *e = &s_table[(k + probe) % S_TABLE];
		if (!e->se_used) {
			(void) memcpy(e->se_value, value, CGEN_LEN);
			e->se_digest = digest;
			e->se_file = file;
			e->se_used = 1;
			s_distinct++;
			break;
		}
		if (e->se_file == file &&
		    memcmp(e->se_value, value, CGEN_LEN) == 0) {
			if (e->se_digest != digest) {
				s_violations++;
				(void) fprintf(stderr, "violation: a value "
				    "seen with two contents\n");
			}
			break;
		}
	}
	(void) pthread_mutex_unlock(&s_lock);
}

/* Read the value: 1 if read, 0 on EAGAIN, -1 on any other error. */
static int
s_value(int fd, unsigned char *v)
{
	if (fgetxattr(fd, CGEN_NAME, v, CGEN_LEN) == CGEN_LEN)
		return (1);
	if (errno == EAGAIN) {
		__atomic_add_fetch(&s_eagain, 1, __ATOMIC_RELAXED);
		return (0);
	}
	__atomic_add_fetch(&s_errors, 1, __ATOMIC_RELAXED);
	(void) fprintf(stderr, "fgetxattr: %s\n", strerror(errno));
	return (-1);
}

/*
 * Read the content, the value, the content and the value again.  An
 * unchanged content around a value, or an unchanged value around a content,
 * ties the two together.
 */
static void *
s_reader(void *arg)
{
	uint64_t x = 0x2545f4914f6cdd1dULL * ((uintptr_t)arg + 1);
	unsigned char *buf = malloc(S_MAXWRITE);
	unsigned char v1[CGEN_LEN], v2[CGEN_LEN];

	if (buf == NULL)
		return (NULL);
	while (!s_stop) {
		int i = s_rand(&x) % S_FILES;
		int fd = open(s_path[i], O_RDONLY);
		uint64_t d1, d2;
		int r1, r2;

		if (fd < 0)
			continue;
		if (s_digest(fd, buf, &d1) != 0 ||
		    (r1 = s_value(fd, v1)) < 0 ||
		    s_digest(fd, buf, &d2) != 0 ||
		    (r2 = s_value(fd, v2)) < 0) {
			__atomic_add_fetch(&s_errors, 1, __ATOMIC_RELAXED);
			(void) close(fd);
			continue;
		}
		if (r1 && d1 == d2)
			s_record(i, v1, d1);
		if (r1 && r2 && memcmp(v1, v2, CGEN_LEN) == 0)
			s_record(i, v1, d2);
		if (!r1 || !r2)
			(void) usleep(200);
		(void) close(fd);
	}
	free(buf);
	return (NULL);
}

static int
stress(const char *dir, unsigned long seconds)
{
	pthread_t tid[S_WRITERS + S_READERS];
	int nthreads = 0;

	s_table = calloc(S_TABLE, sizeof (s_entry_t));
	if (s_table == NULL) {
		perror("calloc");
		return (2);
	}
	for (int i = 0; i < S_FILES; i++) {
		int fd;

		(void) pthread_mutex_init(&s_flock[i], NULL);
		(void) snprintf(s_path[i], sizeof (s_path[i]), "%s/f%d",
		    dir, i);
		if ((fd = open(s_path[i], O_RDWR | O_CREAT, 0644)) < 0 ||
		    ftruncate(fd, 4096 * (i + 1)) != 0 || !s_restamp(fd)) {
			perror(s_path[i]);
			return (2);
		}
		(void) close(fd);
	}
	s_start = s_now_ms();
	for (uintptr_t i = 0; i < S_WRITERS; i++)
		if (pthread_create(&tid[nthreads], NULL, s_writer,
		    (void *)i) == 0)
			nthreads++;
	for (uintptr_t i = 0; i < S_READERS; i++)
		if (pthread_create(&tid[nthreads], NULL, s_reader,
		    (void *)i) == 0)
			nthreads++;
	(void) sleep(seconds);
	s_stop = 1;
	for (int i = 0; i < nthreads; i++)
		(void) pthread_join(tid[i], NULL);
	(void) printf("ok %llu distinct %llu violations %llu errors %llu "
	    "writes %llu eagain %llu\n", (unsigned long long)s_ok,
	    (unsigned long long)s_distinct, (unsigned long long)s_violations,
	    (unsigned long long)s_errors, (unsigned long long)s_writes,
	    (unsigned long long)s_eagain);
	return (s_violations != 0 || s_errors != 0 || s_ok < 100 ||
	    s_distinct < 10 || s_writes < 100 ||
	    nthreads != S_WRITERS + S_READERS);
}

static int
usage(void)
{
	(void) fprintf(stderr, "usage: content_generation "
	    "get|size|buf|set|remove|listed|hold|resident|stress ...\n");
	return (2);
}

int
main(int argc, char *argv[])
{
	unsigned char v[CGEN_LEN * 2] = { 0 };
	ssize_t rc;

	if (argc < 3)
		return (usage());
	const char *cmd = argv[1];

	if (strcmp(cmd, "get") == 0) {
		rc = getxattr(argv[2], CGEN_NAME, v, sizeof (v));
		print_value(rc, v);
	} else if (strcmp(cmd, "size") == 0) {
		print_size(getxattr(argv[2], CGEN_NAME, NULL, 0));
	} else if (strcmp(cmd, "buf") == 0 && argc == 4) {
		char *end;
		unsigned long n;

		errno = 0;
		n = strtoul(argv[2], &end, 0);
		if (errno != 0 || end == argv[2] || *end != '\0' ||
		    n > sizeof (v))
			return (usage());
		print_size(getxattr(argv[3], CGEN_NAME, v, n));
	} else if (strcmp(cmd, "set") == 0) {
		rc = setxattr(argv[2], CGEN_NAME, v, CGEN_LEN, 0);
		(void) printf("%s\n", rc == 0 ? "OK" : errname(errno));
	} else if (strcmp(cmd, "remove") == 0) {
		rc = removexattr(argv[2], CGEN_NAME);
		(void) printf("%s\n", rc == 0 ? "OK" : errname(errno));
	} else if (strcmp(cmd, "listed") == 0) {
		char list[65536];
		rc = listxattr(argv[2], list, sizeof (list));
		if (rc < 0) {
			(void) printf("%s\n", errname(errno));
			return (0);
		}
		for (ssize_t off = 0; off < rc; off += strlen(list + off) + 1) {
			if (strcmp(list + off, CGEN_NAME) == 0) {
				(void) printf("listed\n");
				return (0);
			}
		}
		(void) printf("unlisted\n");
	} else if (strcmp(cmd, "hold") == 0 && argc == 5 &&
	    (strcmp(argv[3], "r") == 0 || strcmp(argv[3], "w") == 0)) {
		return (hold(argv[2], argv[3], argv[4]));
	} else if (strcmp(cmd, "resident") == 0) {
		return (resident(argv[2]));
	} else if (strcmp(cmd, "stress") == 0 && argc == 4) {
		char *end;
		unsigned long secs;

		errno = 0;
		secs = strtoul(argv[3], &end, 0);
		if (errno != 0 || end == argv[3] || *end != '\0' || secs == 0)
			return (usage());
		return (stress(argv[2], secs));
	} else {
		return (usage());
	}
	return (0);
}
