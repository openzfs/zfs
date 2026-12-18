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
 * Copyright 2026 Oxide Computer Company
 */

/*
 * Unpack native-encoded nvlists whose string or string array value has no
 * terminating NUL, or whose string pair has no room for a value.  Each
 * unpack must fail with EFAULT.  It runs in a child process with an
 * allocator that puts every buffer just before an unmapped page, so a
 * decoder that reads past the end of the buffer dies with SIGSEGV.
 */

#include <err.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/sysmacros.h>
#include <libnvpair.h>

/*
 * Allocator for the unpacks.  Each buffer ends where an unmapped page
 * begins, and a freed buffer's pages are made inaccessible, never to be
 * reused.
 */
static void *
guard_alloc(nv_alloc_t *nva, size_t size)
{
	size_t pg = sysconf(_SC_PAGESIZE);
	size_t asize = P2ROUNDUP(size, 8);
	size_t npg = P2ROUNDUP(asize, pg) / pg;
	char *base;

	(void) nva;
	base = mmap(NULL, (npg + 1) * pg, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANON, -1, 0);
	if (base == MAP_FAILED)
		return (NULL);
	(void) mprotect(base + npg * pg, pg, PROT_NONE);
	/* Fill the alignment slack after the buffer: no NUL to end a read. */
	(void) memset(base, 'X', npg * pg);
	return (base + npg * pg - asize);
}

static void
guard_free(nv_alloc_t *nva, void *buf, size_t size)
{
	size_t pg = sysconf(_SC_PAGESIZE);
	size_t asize = P2ROUNDUP(size, 8);
	size_t npg = P2ROUNDUP(asize, pg) / pg;

	(void) nva;
	(void) mprotect((char *)buf + asize - npg * pg, npg * pg, PROT_NONE);
}

static const nv_alloc_ops_t guard_ops = {
	.nv_ao_alloc = guard_alloc,
	.nv_ao_free = guard_free,
};

static nv_alloc_t guard_nva = { &guard_ops, NULL };

/*
 * Unpacks buf with guard_nva in a child process, and exits unless the
 * result is want.
 */
static void
check_unpack(const char *what, char *buf, size_t size, int want)
{
	nvlist_t *nvl = NULL;
	pid_t pid;
	int status;

	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0)
		_exit(nvlist_xunpack(buf, size, &nvl, &guard_nva));
	if (waitpid(pid, &status, 0) != pid)
		err(1, "waitpid");
	if (WIFSIGNALED(status))
		errx(1, "%s: unpack died with signal %d", what,
		    WTERMSIG(status));
	if (!WIFEXITED(status) || WEXITSTATUS(status) != want)
		errx(1, "%s: unpack returned %d, expected %d", what,
		    WEXITSTATUS(status), want);
}

/*
 * Native-packs nvl, replaces the NUL that ends term in the packed list
 * with 'Z', and checks that the unpack fails.  term ends at the end of its
 * pair, so the pair is left with no terminating NUL.
 */
static void
check_unterminated(const char *what, nvlist_t *nvl, const char *term)
{
	size_t tlen = strlen(term) + 1;
	char *packed, *off;
	size_t size;

	packed = fnvlist_pack(nvl, &size);
	check_unpack(what, packed, size, 0);
	if ((off = memmem(packed, size, term, tlen)) == NULL)
		errx(1, "%s: \"%s\" not found in packed list", what, term);
	off[tlen - 1] = 'Z';
	check_unpack(what, packed, size, EFAULT);
	fnvlist_pack_free(packed, size);
}

/*
 * Native-packs { "a": "x" }, then drops the string's value bytes from the
 * pair, so the pair ends right after its name, and checks that the unpack
 * fails.  The pair starts after the 4-byte stream header and the nvlist's
 * version and flag words.
 */
static void
check_empty_string(void)
{
	const char *what = "string pair with no value";
	nvlist_t *nvl = fnvlist_alloc();
	char *packed;
	size_t size;
	int32_t psz;

	fnvlist_add_string(nvl, "a", "x");
	packed = fnvlist_pack(nvl, &size);
	fnvlist_free(nvl);
	memcpy(&psz, packed + 12, sizeof (psz));
	if (psz != 32 || size != 12 + 32 + 4)
		errx(1, "%s: unexpected packed layout (pair %d, list %zu)",
		    what, psz, size);
	psz = 24;
	memcpy(packed + 12, &psz, sizeof (psz));
	memmove(packed + 12 + 24, packed + 12 + 32, 4);
	check_unpack(what, packed, size - 8, EFAULT);
	fnvlist_pack_free(packed, size);
}

int
main(void)
{
	const char *strs[] = { "abc", "def" };
	nvlist_t *nvl;

	/* The values fill whole 8-byte units, so there is no padding. */
	nvl = fnvlist_alloc();
	fnvlist_add_string(nvl, "s", "abcdefg");
	check_unterminated("unterminated string", nvl, "abcdefg");
	fnvlist_free(nvl);

	nvl = fnvlist_alloc();
	fnvlist_add_string_array(nvl, "sa", strs, 2);
	check_unterminated("unterminated string array", nvl, "def");
	fnvlist_free(nvl);

	check_empty_string();
	return (0);
}
