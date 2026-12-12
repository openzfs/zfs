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
 * Copyright (c) 2005, 2010, Oracle and/or its affiliates. All rights reserved.
 * Copyright (c) 2012, 2018 by Delphix. All rights reserved.
 * Copyright (c) 2016 Actifio, Inc. All rights reserved.
 * Copyright (c) 2025, Klara, Inc.
 */

#include <assert.h>
#include <fcntl.h>
#include <libgen.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <libzutil.h>
#include <sys/crypto/icp.h>
#include <sys/processor.h>
#include <sys/rrwlock.h>
#include <sys/spa.h>
#include <sys/spa_impl.h>
#include <sys/sid.h>
#include <sys/stat.h>
#include <sys/systeminfo.h>
#include <sys/time.h>
#include <sys/tsd.h>

#include <libspl.h>
#include <libzpool.h>
#include <sys/zfs_context.h>
#include <sys/dsl_clonedup.h>
#include <sys/zfs_onexit.h>
#include <sys/zfs_vfsops.h>
#include <sys/zstd/zstd.h>
#include <sys/zvol.h>
#include <zfs_fletcher.h>
#include <zlib.h>

/*
 * Emulation of kernel services in userland.
 */

uint32_t hostid;

uint32_t
zone_get_hostid(void *zonep)
{
	/*
	 * We're emulating the system's hostid in userland.
	 */
	(void) zonep;
	return (hostid);
}

/*
 * =========================================================================
 * vnode operations
 * =========================================================================
 */

/*
 * =========================================================================
 * Figure out which debugging statements to print
 * =========================================================================
 */

static char *dprintf_string;
static int dprintf_print_all;

int
dprintf_find_string(const char *string)
{
	char *tmp_str = dprintf_string;
	int len = strlen(string);

	/*
	 * Find out if this is a string we want to print.
	 * String format: file1.c,function_name1,file2.c,file3.c
	 */

	while (tmp_str != NULL) {
		if (strncmp(tmp_str, string, len) == 0 &&
		    (tmp_str[len] == ',' || tmp_str[len] == '\0'))
			return (1);
		tmp_str = strchr(tmp_str, ',');
		if (tmp_str != NULL)
			tmp_str++; /* Get rid of , */
	}
	return (0);
}

void
dprintf_setup(int *argc, char **argv)
{
	int i, j;

	/*
	 * Debugging can be specified two ways: by setting the
	 * environment variable ZFS_DEBUG, or by including a
	 * "debug=..."  argument on the command line.  The command
	 * line setting overrides the environment variable.
	 */

	for (i = 1; i < *argc; i++) {
		int len = strlen("debug=");
		/* First look for a command line argument */
		if (strncmp("debug=", argv[i], len) == 0) {
			dprintf_string = argv[i] + len;
			/* Remove from args */
			for (j = i; j < *argc; j++)
				argv[j] = argv[j+1];
			argv[j] = NULL;
			(*argc)--;
		}
	}

	if (dprintf_string == NULL) {
		/* Look for ZFS_DEBUG environment variable */
		dprintf_string = getenv("ZFS_DEBUG");
	}

	/*
	 * Are we just turning on all debugging?
	 */
	if (dprintf_find_string("on"))
		dprintf_print_all = 1;

	if (dprintf_string != NULL)
		zfs_flags |= ZFS_DEBUG_DPRINTF;
}

/*
 * =========================================================================
 * debug printfs
 * =========================================================================
 */
void
__dprintf(boolean_t dprint, const char *file, const char *func,
    int line, const char *fmt, ...)
{
	/* Get rid of annoying "../common/" prefix to filename. */
	const char *newfile = zfs_basename(file);

	va_list adx;
	if (dprint) {
		/* dprintf messages are printed immediately */

		if (!dprintf_print_all &&
		    !dprintf_find_string(newfile) &&
		    !dprintf_find_string(func))
			return;

		/* Print out just the function name if requested */
		flockfile(stdout);
		if (dprintf_find_string("pid"))
			(void) printf("%d ", getpid());
		if (dprintf_find_string("tid"))
			(void) printf("%ju ",
			    (uintmax_t)(uintptr_t)pthread_self());
		if (dprintf_find_string("cpu"))
			(void) printf("%u ", getcpuid());
		if (dprintf_find_string("time"))
			(void) printf("%llu ", gethrtime());
		if (dprintf_find_string("long"))
			(void) printf("%s, line %d: ", newfile, line);
		(void) printf("dprintf: %s: ", func);
		va_start(adx, fmt);
		(void) vprintf(fmt, adx);
		va_end(adx);
		funlockfile(stdout);
	} else {
		/* zfs_dbgmsg is logged for dumping later */
		size_t size;
		char *buf;
		int i;

		size = 1024;
		buf = kmem_alloc(size, KM_SLEEP);
		i = snprintf(buf, size, "%s:%d:%s(): ", newfile, line, func);

		if (i < size) {
			va_start(adx, fmt);
			(void) vsnprintf(buf + i, size - i, fmt, adx);
			va_end(adx);
		}

		__zfs_dbgmsg(buf);

		kmem_free(buf, size);
	}
}

/*
 * =========================================================================
 * cmn_err() and panic()
 * =========================================================================
 */

static __attribute__((noreturn)) void
panic_stop_or_abort(void)
{
	const char *stopenv = getenv("LIBZPOOL_PANIC_STOP");
	if (stopenv != NULL && atoi(stopenv)) {
		fputs("libzpool: LIBZPOOL_PANIC_STOP is set, sending "
		    "SIGSTOP to process group\n", stderr);
		fflush(stderr);

		kill(0, SIGSTOP);

		fputs("libzpool: continued after panic stop, "
		    "aborting\n", stderr);
	}

	abort();	/* think of it as a "user-level crash dump" */
}

static void
vcmn_msg(int ce, const char *fmt, va_list adx)
{
	switch (ce) {
	case CE_IGNORE:
		return;
	case CE_CONT:
		break;
	case CE_NOTE:
		fputs("libzpool: NOTICE: ", stderr);
		break;
	case CE_WARN:
		fputs("libzpool: WARNING: ", stderr);
		break;
	case CE_PANIC:
		fputs("libzpool: PANIC: ", stderr);
		break;
	default:
		fputs("libzpool: [unknown severity %d]: ", stderr);
		break;
	}

	vfprintf(stderr, fmt, adx);
	if (ce != CE_CONT)
		fputc('\n', stderr);
	fflush(stderr);
}

void
vcmn_err(int ce, const char *fmt, va_list adx)
{
	vcmn_msg(ce, fmt, adx);

	if (ce == CE_PANIC)
		panic_stop_or_abort();
}

void
cmn_err(int ce, const char *fmt, ...)
{
	va_list adx;

	va_start(adx, fmt);
	vcmn_err(ce, fmt, adx);
	va_end(adx);
}

__attribute__((noreturn)) void
panic(const char *fmt, ...)
{
	va_list adx;

	va_start(adx, fmt);
	vcmn_msg(CE_PANIC, fmt, adx);
	va_end(adx);

	panic_stop_or_abort();
}

__attribute__((noreturn)) void
vpanic(const char *fmt, va_list adx)
{
	vcmn_msg(CE_PANIC, fmt, adx);
	panic_stop_or_abort();
}

/*
 * =========================================================================
 * misc routines
 * =========================================================================
 */

void
delay(clock_t ticks)
{
	(void) poll(0, 0, ticks * (1000 / hz));
}

int
ddi_strtoull(const char *str, char **nptr, int base, u_longlong_t *result)
{
	errno = 0;
	*result = strtoull(str, nptr, base);
	if (*result == 0)
		return (errno);
	return (0);
}

/*
 * =========================================================================
 * kernel emulation setup & teardown
 * =========================================================================
 */
static void
spa_config_load(void)
{
	void *buf = NULL;
	nvlist_t *nvlist, *child;
	nvpair_t *nvpair;
	char *pathname;
	zfs_file_t *fp;
	zfs_file_attr_t zfa;
	uint64_t fsize;
	int err;

	/*
	 * Open the configuration file.
	 */
	pathname = kmem_alloc(MAXPATHLEN, KM_SLEEP);

	(void) snprintf(pathname, MAXPATHLEN, "%s", spa_config_path);

	err = zfs_file_open(pathname, O_RDONLY, 0, kcred, &fp);
	if (err)
		err = zfs_file_open(ZPOOL_CACHE_BOOT, O_RDONLY, 0, kcred, &fp);

	kmem_free(pathname, MAXPATHLEN);

	if (err)
		return;

	if (zfs_file_getattr(fp, &zfa))
		goto out;

	fsize = zfa.zfa_size;
	buf = kmem_alloc(fsize, KM_SLEEP);

	/*
	 * Read the nvlist from the file.
	 */
	if (zfs_file_read(fp, buf, fsize, NULL) < 0)
		goto out;

	/*
	 * Unpack the nvlist.
	 */
	if (nvlist_unpack(buf, fsize, &nvlist, KM_SLEEP) != 0)
		goto out;

	/*
	 * Iterate over all elements in the nvlist, creating a new spa_t for
	 * each one with the specified configuration.
	 */
	spa_namespace_enter(FTAG);
	nvpair = NULL;
	while ((nvpair = nvlist_next_nvpair(nvlist, nvpair)) != NULL) {
		if (nvpair_type(nvpair) != DATA_TYPE_NVLIST)
			continue;

		child = fnvpair_value_nvlist(nvpair);

		if (spa_lookup(nvpair_name(nvpair)) != NULL)
			continue;
		(void) spa_add(nvpair_name(nvpair), child, NULL);
	}
	spa_namespace_exit(FTAG);

	nvlist_free(nvlist);

out:
	if (buf != NULL)
		kmem_free(buf, fsize);

	zfs_file_close(fp);
}

void
kernel_init(int mode)
{
	extern uint_t rrw_tsd_key;

	libspl_init();

	dprintf("physmem = %llu pages (%.2f GB)\n", (u_longlong_t)physmem,
	    (double)physmem * sysconf(_SC_PAGE_SIZE) / (1ULL << 30));

	hostid = (mode & SPA_MODE_WRITE) ? get_system_hostid() : 0;

	system_taskq_init();
	icp_init();

	zstd_init();

	spa_init((spa_mode_t)mode);
	spa_config_load();

	fletcher_4_init();

	tsd_create(&rrw_tsd_key, rrw_tsd_destroy);
}

void
kernel_fini(void)
{
	fletcher_4_fini();
	spa_fini();

	zstd_fini();

	icp_fini();
	system_taskq_fini();

	libspl_fini();
}

zfs_file_t *
zfs_onexit_fd_hold(int fd, minor_t *minorp)
{
	(void) fd;
	*minorp = 0;
	return (NULL);
}

void
zfs_onexit_fd_rele(zfs_file_t *fp)
{
	(void) fp;
}

int
zfs_onexit_add_cb(minor_t minor, void (*func)(void *), void *data,
    uintptr_t *action_handle)
{
	(void) minor, (void) func, (void) data, (void) action_handle;
	return (0);
}

void
zvol_create_minors(const char *name)
{
	(void) name;
}

void
zvol_remove_minors(spa_t *spa, const char *name, boolean_t async)
{
	(void) spa, (void) name, (void) async;
}

void
zvol_rename_minors(spa_t *spa, const char *oldname, const char *newname,
    boolean_t async)
{
	(void) spa, (void) oldname, (void) newname, (void) async;
}

void
zfsvfs_update_fromname(const char *oldname, const char *newname)
{
	(void) oldname, (void) newname;
}

int
zfs_clonedup_dst_open(spa_t *spa, uint64_t dsobj, uint64_t object,
    zfs_clonedup_dst_t **dstp)
{
	(void) spa, (void) dsobj, (void) object;
	*dstp = NULL;
	return (SET_ERROR(ENOTSUP));
}

int
zfs_clonedup_dst_share(zfs_clonedup_dst_t *dst, uint64_t object,
    zfs_clonedup_dst_t **dstp)
{
	(void) dst, (void) object;
	*dstp = NULL;
	return (SET_ERROR(ENOTSUP));
}

boolean_t
zfs_clonedup_bclone_enabled(void)
{
	return (B_TRUE);
}

void
zfs_clonedup_dst_close(zfs_clonedup_dst_t *dst)
{
	(void) dst;
}

objset_t *
zfs_clonedup_dst_objset(zfs_clonedup_dst_t *dst)
{
	(void) dst;
	return (NULL);
}

uint64_t
zfs_clonedup_dst_object(zfs_clonedup_dst_t *dst)
{
	(void) dst;
	return (0);
}

dsl_clonedup_kstat_id_t
zfs_clonedup_dst_kind(zfs_clonedup_dst_t *dst)
{
	(void) dst;
	return (DCK_DST_MOUNTED);
}

boolean_t
zfs_clonedup_dst_exclusive(zfs_clonedup_dst_t *dst)
{
	(void) dst;
	return (B_TRUE);
}

int
zfs_clonedup_dst_wrap(objset_t *os, uint64_t object,
    zfs_clonedup_dst_t **dstp)
{
	(void) os, (void) object;
	*dstp = NULL;
	return (SET_ERROR(ENOTSUP));
}

int
zfs_clonedup_dst_check(zfs_clonedup_dst_t *dst, uint64_t blkid,
    const blkptr_t *dexp, boolean_t bpcheck,
    zfs_clonedup_result_t *resp)
{
	(void) dst, (void) blkid, (void) dexp, (void) bpcheck;
	*resp = ZCR_ERROR;
	return (SET_ERROR(ENOTSUP));
}

int
zfs_clonedup_dst_lock(zfs_clonedup_dst_t *dst, uint64_t blkid,
    uint64_t blksz, boolean_t writer, void **lockp)
{
	(void) dst, (void) blkid, (void) blksz, (void) writer;
	*lockp = NULL;
	return (0);
}

int
zfs_clonedup_dst_lock_tries(zfs_clonedup_dst_t *dst, uint64_t blkid,
    uint64_t blksz, boolean_t writer, uint_t *napsp, void **lockp)
{
	(void) napsp;
	return (zfs_clonedup_dst_lock(dst, blkid, blksz, writer,
	    lockp));
}

boolean_t
zfs_clonedup_dst_lock_free(zfs_clonedup_dst_t *dst, uint64_t blkid,
    uint64_t blksz, boolean_t writer)
{
	(void) dst, (void) blkid, (void) blksz, (void) writer;
	return (B_TRUE);
}

boolean_t
zfs_clonedup_dst_write_waiting(zfs_clonedup_dst_t *dst)
{
	(void) dst;
	return (B_FALSE);
}

int
zfs_clonedup_dst_clone_check(zfs_clonedup_dst_t *dst, objset_t *sos)
{
	(void) dst, (void) sos;
	return (SET_ERROR(ENOTSUP));
}

uint_t
zfs_clonedup_dst_epbs(zfs_clonedup_dst_t *dst)
{
	(void) dst;
	return (0);
}

void
zfs_clonedup_dst_tx_hold(dmu_tx_t *tx, zfs_clonedup_dst_t *dst,
    uint64_t blkid, uint64_t nb, uint64_t nclone, uint64_t blksz,
    boolean_t punch)
{
	(void) tx, (void) dst, (void) blkid, (void) nb, (void) nclone,
	    (void) blksz, (void) punch;
}

int
zfs_clonedup_src_validate(objset_t *sos, uint64_t sobj,
    uint64_t sblkid, const blkptr_t *sexp, blkptr_t *bp,
    zfs_clonedup_result_t *resp)
{
	(void) sos, (void) sobj, (void) sblkid, (void) sexp,
	    (void) bp;
	*resp = ZCR_ERROR;
	return (SET_ERROR(ENOTSUP));
}

int
zfs_clonedup_dst_finish(zfs_clonedup_dst_t *dst, uint64_t blkid,
    const blkptr_t *dexp, objset_t *sos, uint64_t sobj,
    uint64_t sblkid, const blkptr_t *sexp, const blkptr_t *sval,
    boolean_t punch, dmu_tx_t *tx, zfs_clonedup_result_t *resp)
{
	(void) dst, (void) blkid, (void) dexp, (void) sos,
	    (void) sobj;
	(void) sblkid, (void) sexp, (void) sval, (void) punch,
	    (void) tx;
	*resp = ZCR_ERROR;
	return (SET_ERROR(ENOTSUP));
}

void
zfs_clonedup_dst_unlock(void *lock)
{
	(void) lock;
}

int
zfs_clonedup_src_pin(objset_t *sos, zfs_clonedup_dst_t *dst,
    struct zfs_clonedup_spin **pinp)
{
	(void) sos, (void) dst;
	*pinp = NULL;
	return (SET_ERROR(ENOTSUP));
}

void
zfs_clonedup_src_unpin(struct zfs_clonedup_spin *pin)
{
	(void) pin;
}

int
zfs_clonedup_src_ref(struct zfs_clonedup_spin *pin,
    zfs_clonedup_dst_t *dst, objset_t *sos, uint64_t sobj,
    uint64_t sblkid, const blkptr_t *sexp, void **refp,
    boolean_t *windowp, zfs_clonedup_result_t *resp)
{
	(void) pin, (void) dst, (void) sos, (void) sobj;
	(void) sblkid, (void) sexp;
	*refp = NULL;
	*windowp = B_FALSE;
	*resp = ZCR_ERROR;
	return (SET_ERROR(ENOTSUP));
}

int
zfs_clonedup_src_lock(void *ref)
{
	(void) ref;
	return (0);
}

boolean_t
zfs_clonedup_src_lock_free(void *ref)
{
	(void) ref;
	return (B_TRUE);
}

boolean_t
zfs_clonedup_src_write_waiting(void *ref)
{
	(void) ref;
	return (B_FALSE);
}

boolean_t
zfs_clonedup_src_unlock_wanted(void *ref)
{
	(void) ref;
	return (B_FALSE);
}

void
zfs_clonedup_src_unlock(void *ref)
{
	(void) ref;
}

void
zfs_clonedup_src_rele(void *ref)
{
	(void) ref;
}

boolean_t
zfs_clonedup_src_unowned(objset_t *sos)
{
	(void) sos;
	return (B_TRUE);
}

boolean_t
zfs_clonedup_held_wanted(zfs_clonedup_dst_t *dst,
    struct zfs_clonedup_spin *pin)
{
	(void) dst, (void) pin;
	return (B_FALSE);
}

int
zfs_clonedup_dst_apply(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    zfs_clonedup_dst_t *dst, uint64_t blkid,
    const blkptr_t *dexp, objset_t *sos, uint64_t sobj,
    uint64_t sblkid, const blkptr_t *sexp, boolean_t punch,
    boolean_t dryrun, zfs_clonedup_result_t *resp)
{
	(void) dcl, (void) w;
	(void) dst, (void) blkid, (void) dexp, (void) sos,
	    (void) sobj;
	(void) sblkid, (void) sexp, (void) punch, (void) dryrun;
	*resp = ZCR_ERROR;
	return (SET_ERROR(ENOTSUP));
}

void
spa_import_os(spa_t *spa)
{
	(void) spa;
}

void
spa_export_os(spa_t *spa)
{
	(void) spa;
}

void
spa_activate_os(spa_t *spa)
{
	(void) spa;
}

void
spa_deactivate_os(spa_t *spa)
{
	(void) spa;
}
