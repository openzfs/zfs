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
 * Copyright (c) 2011, 2024 by Delphix. All rights reserved.
 * Copyright 2011 Nexenta Systems, Inc.  All rights reserved.
 * Copyright (c) 2013 Steven Hartland. All rights reserved.
 * Copyright (c) 2014 Integros [integros.com]
 * Copyright 2017 Joyent, Inc.
 * Copyright (c) 2017, Intel Corporation.
 * Copyright (c) 2023-2026, Klara, Inc.
 * Copyright (c) 2026, TrueNAS.
 */

/*
 * The objective of this program is to provide a DMU/ZAP/SPA stress test
 * that runs entirely in userland, is easy to use, and easy to extend.
 *
 * The overall design of the ztest program is as follows:
 *
 * (1) For each major functional area (e.g. adding vdevs to a pool,
 *     creating and destroying datasets, reading and writing objects, etc)
 *     we have a simple routine to test that functionality.  These
 *     individual routines do not have to do anything "stressful".
 *
 * (2) We turn these simple functionality tests into a stress test by
 *     running them all in parallel, with as many threads as desired,
 *     and spread across as many datasets, objects, and vdevs as desired.
 *
 * (3) While all this is happening, we inject faults into the pool to
 *     verify that self-healing data really works.
 *
 * (4) Every time we open a dataset, we change its checksum and compression
 *     functions.  Thus even individual objects vary from block to block
 *     in which checksum they use and whether they're compressed.
 *
 * (5) To verify that we never lose on-disk consistency after a crash,
 *     we run the entire test in a child of the main process.
 *     At random times, the child self-immolates with a SIGKILL.
 *     This is the software equivalent of pulling the power cord.
 *     The parent then runs the test again, using the existing
 *     storage pool, as many times as desired. If backwards compatibility
 *     testing is enabled ztest will sometimes run the "older" version
 *     of ztest after a SIGKILL.
 *
 * (6) To verify that we don't have future leaks or temporal incursions,
 *     many of the functional tests record the transaction group number
 *     as part of their data.  When reading old data, they verify that
 *     the transaction group number is less than the current, open txg.
 *     If you add a new test, please do this if applicable.
 *
 * (7) Threads are created with a reduced stack size, for sanity checking.
 *     Therefore, it's important not to allocate huge buffers on the stack.
 *
 * When run with no arguments, ztest runs for about five minutes and
 * produces no output if successful.  To get a little bit of information,
 * specify -V.  To get more information, specify -VV, and so on.
 *
 * To turn this into an overnight stress test, use -T to specify run time.
 *
 * You can ask more vdevs [-v], datasets [-d], or threads [-t]
 * to increase the pool capacity, fanout, and overall stress level.
 *
 * Use the -k option to set the desired frequency of kills.
 *
 * When ztest invokes itself it passes all relevant information through a
 * temporary file which is mmap-ed in the child process. This allows shared
 * memory to survive the exec syscall. The ztest_shared_hdr_t struct is always
 * stored at offset 0 of this file and contains information on the size and
 * number of shared structures in the file. The information stored in this file
 * must remain backwards compatible with older versions of ztest so that
 * ztest can invoke them during backwards compatibility testing (-B).
 */

#include <sys/zfs_context.h>
#include <sys/spa.h>
#include <sys/dmu.h>
#include <sys/txg.h>
#include <sys/dbuf.h>
#include <sys/zap.h>
#include <sys/dmu_objset.h>
#include <sys/stat.h>
#include <sys/systeminfo.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/zio.h>
#include <sys/zil.h>
#include <sys/zil_impl.h>
#include <sys/vdev_anyraid.h>
#include <sys/vdev_draid.h>
#include <sys/vdev_impl.h>
#include <sys/vdev_file.h>
#include <sys/vdev_initialize.h>
#include <sys/vdev_raidz.h>
#include <sys/vdev_raidz_impl.h>
#include <sys/vdev_trim.h>
#include <sys/spa_impl.h>
#include <sys/mmp.h>
#include <sys/metaslab_impl.h>
#include <sys/dsl_prop.h>
#include <sys/dsl_dataset.h>
#include <sys/dsl_destroy.h>
#include <sys/dsl_scan.h>
#include <sys/zio_checksum.h>
#include <sys/zfs_refcount.h>
#include <sys/zfeature.h>
#include <sys/dsl_userhold.h>
#include <sys/abd.h>
#include <sys/blake3.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <sys/kmem.h>
#include <ctype.h>
#include <math.h>
#include <sys/fs/zfs.h>
#include <zfs_fletcher.h>
#include <libnvpair.h>
#include <libzutil.h>
#include <sys/crypto/icp.h>
#include <sys/zfs_impl.h>
#include <sys/backtrace.h>
#include <libzpool.h>
#include <libspl.h>

static int ztest_fd_data = -1;

typedef struct ztest_shared_hdr {
	uint64_t	zh_hdr_size;
	uint64_t	zh_opts_size;
	uint64_t	zh_size;
	uint64_t	zh_stats_size;
	uint64_t	zh_stats_count;
	uint64_t	zh_ds_size;
	uint64_t	zh_ds_count;
	uint64_t	zh_scratch_state_size;
	uint64_t	zh_prng_state_size;
} ztest_shared_hdr_t;

static ztest_shared_hdr_t *ztest_shared_hdr;

enum ztest_class_state {
	ZTEST_VDEV_CLASS_OFF,
	ZTEST_VDEV_CLASS_ON,
	ZTEST_VDEV_CLASS_RND
};

/* Dedicated RAIDZ Expansion test states */
typedef enum {
	RAIDZ_EXPAND_NONE,		/* Default is none, must opt-in	*/
	RAIDZ_EXPAND_REQUESTED,		/* The '-X' option was used	*/
	RAIDZ_EXPAND_STARTED,		/* Testing has commenced	*/
	RAIDZ_EXPAND_KILLED,		/* Reached the proccess kill	*/
	RAIDZ_EXPAND_CHECKED,		/* Pool scrub verification done	*/
} raidz_expand_test_state_t;

/* Dedicated RAIDZ parity-epoch allocation test states */
typedef enum {
	RAIDZ_EPOCHS_NONE,		/* Default is none, must opt-in	*/
	RAIDZ_EPOCHS_REQUESTED,		/* The '-Y' option was used	*/
	RAIDZ_EPOCHS_DONE,		/* The checks have completed	*/
} raidz_epochs_test_state_t;

/* The checks of that test, selected by the argument of '-Y' */
#define	ZTEST_EPOCHS_ARITH	0x1	/* allocation factor round trip	*/
#define	ZTEST_EPOCHS_GANG	0x2	/* gang header un-allocation	*/
#define	ZTEST_EPOCHS_ZIL	0x4	/* dynamically sized allocations */
#define	ZTEST_EPOCHS_IO		0x8	/* gang blocks written and freed */
#define	ZTEST_EPOCHS_ALL	0xf

/* Dedicated RAIDZ parity-epoch test states */
typedef enum {
	ZTEST_PE_NONE,			/* Default is none, must opt-in	*/
	ZTEST_PE_REQUESTED,		/* The '-W' option was used	*/
	ZTEST_PE_KILLED,		/* Data written, process killed	*/
	ZTEST_PE_CHECKED,		/* Pool checked after the kill	*/
} ztest_pe_state_t;

/*
 * Parity-epoch tables are remembered across a kill for this many top-level
 * vdevs, and for this many entries each, which is more than a run appends.
 */
#define	ZTEST_PE_MAX_VDEVS	16
#define	ZTEST_PE_MAX_ENTRIES	48
#define	ZTEST_PE_WORDS		(3 * ZTEST_PE_MAX_ENTRIES)


#define	ZO_GVARS_MAX_ARGLEN	((size_t)64)
#define	ZO_GVARS_MAX_COUNT	((size_t)10)

typedef struct ztest_shared_opts {
	char zo_pool[ZFS_MAX_DATASET_NAME_LEN];
	char zo_dir[ZFS_MAX_DATASET_NAME_LEN];
	char zo_alt_ztest[MAXNAMELEN];
	char zo_alt_libpath[MAXNAMELEN];
	uint64_t zo_vdevs;
	uint64_t zo_vdevtime;
	size_t zo_vdev_size;
	int zo_ashift;
	int zo_mirrors;
	int zo_raid_do_expand;
	int zo_raid_children;
	int zo_raid_parity;
	char zo_raid_type[16];
	int zo_draid_data;
	int zo_draid_spares;
	int zo_datasets;
	int zo_threads;
	uint64_t zo_passtime;
	uint64_t zo_killrate;
	int zo_verbose;
	int zo_init;
	uint64_t zo_time;
	uint64_t zo_maxloops;
	uint64_t zo_metaslab_force_ganging;
	raidz_expand_test_state_t zo_raidz_expand_test;
	raidz_epochs_test_state_t zo_raidz_epochs_test;
	int zo_raidz_epochs_checks;
	int zo_pe_mix;			/* '-Z': change parity during the run */
	ztest_pe_state_t zo_pe_test;	/* '-W': dedicated parity-epoch test */
	int zo_mmp_test;
	int zo_special_vdevs;
	int zo_dump_dbgmsg;
	int zo_fishing;
	uint64_t zo_fishing_seed[4];
	int zo_gvars_count;
	char zo_gvars[ZO_GVARS_MAX_COUNT][ZO_GVARS_MAX_ARGLEN];
} ztest_shared_opts_t;

/* Default values for command line options. */
#define	DEFAULT_POOL "ztest"
#define	DEFAULT_VDEV_DIR "/tmp"
#define	DEFAULT_VDEV_COUNT 5
#define	DEFAULT_VDEV_SIZE (SPA_MINDEVSIZE * 4)	/* 256m default size */
#define	DEFAULT_VDEV_SIZE_STR "256M"
#define	DEFAULT_ASHIFT SPA_MINBLOCKSHIFT
#define	DEFAULT_MIRRORS 2
#define	DEFAULT_RAID_CHILDREN 4
#define	DEFAULT_RAID_PARITY 1
#define	DEFAULT_DRAID_DATA 4
#define	DEFAULT_DRAID_SPARES 1
#define	DEFAULT_DATASETS_COUNT 7
#define	DEFAULT_THREADS 23
#define	DEFAULT_RUN_TIME 300 /* 300 seconds */
#define	DEFAULT_RUN_TIME_STR "300 sec"
#define	DEFAULT_PASS_TIME 60 /* 60 seconds */
#define	DEFAULT_PASS_TIME_STR "60 sec"
#define	DEFAULT_KILL_RATE 70 /* 70% kill rate */
#define	DEFAULT_KILLRATE_STR "70%"
#define	DEFAULT_INITS 1
#define	DEFAULT_MAX_LOOPS 50 /* 5 minutes */
#define	DEFAULT_FORCE_GANGING (64 << 10)
#define	DEFAULT_FORCE_GANGING_STR "64K"

/* Simplifying assumption: -1 is not a valid default. */
#define	NO_DEFAULT -1

static const ztest_shared_opts_t ztest_opts_defaults = {
	.zo_pool = DEFAULT_POOL,
	.zo_dir = DEFAULT_VDEV_DIR,
	.zo_alt_ztest = { '\0' },
	.zo_alt_libpath = { '\0' },
	.zo_vdevs = DEFAULT_VDEV_COUNT,
	.zo_ashift = DEFAULT_ASHIFT,
	.zo_mirrors = DEFAULT_MIRRORS,
	.zo_raid_children = DEFAULT_RAID_CHILDREN,
	.zo_raid_parity = DEFAULT_RAID_PARITY,
	.zo_raid_type = VDEV_TYPE_RAIDZ,
	.zo_vdev_size = DEFAULT_VDEV_SIZE,
	.zo_draid_data = DEFAULT_DRAID_DATA,	/* data drives */
	.zo_draid_spares = DEFAULT_DRAID_SPARES, /* distributed spares */
	.zo_datasets = DEFAULT_DATASETS_COUNT,
	.zo_threads = DEFAULT_THREADS,
	.zo_passtime = DEFAULT_PASS_TIME,
	.zo_killrate = DEFAULT_KILL_RATE,
	.zo_verbose = 0,
	.zo_mmp_test = 0,
	.zo_init = DEFAULT_INITS,
	.zo_time = DEFAULT_RUN_TIME,
	.zo_maxloops = DEFAULT_MAX_LOOPS, /* max loops during spa_freeze() */
	.zo_metaslab_force_ganging = DEFAULT_FORCE_GANGING,
	.zo_special_vdevs = ZTEST_VDEV_CLASS_RND,
	.zo_gvars_count = 0,
	.zo_raidz_expand_test = RAIDZ_EXPAND_NONE,
	.zo_raidz_epochs_test = RAIDZ_EPOCHS_NONE,
	.zo_pe_mix = 0,
	.zo_pe_test = ZTEST_PE_NONE,
	.zo_fishing = 1,
};

extern uint64_t metaslab_force_ganging;
extern uint_t metaslab_force_ganging_pct;
extern metaslab_ops_t *metaslab_allocator(spa_t *spa);
extern uint64_t metaslab_df_alloc_threshold;
extern uint64_t zfs_deadman_synctime_ms;
extern uint_t metaslab_preload_limit;
extern int zfs_compressed_arc_enabled;
extern int zfs_abd_scatter_enabled;
extern uint_t dmu_object_alloc_chunk_shift;
extern boolean_t zfs_force_some_double_word_sm_entries;
extern unsigned long zfs_reconstruct_indirect_damage_fraction;
extern uint64_t raidz_expand_max_reflow_bytes;
extern uint_t raidz_expand_pause_point;
extern boolean_t ddt_prune_artificial_age;
extern boolean_t ddt_dump_prune_histogram;
extern uint64_t vdev_anyraid_min_tile_size;


static ztest_shared_opts_t *ztest_shared_opts;
static ztest_shared_opts_t ztest_opts;
static const char *const ztest_wkeydata = "abcdefghijklmnopqrstuvwxyz012345";

typedef struct ztest_shared_ds {
	uint64_t	zd_seq;
} ztest_shared_ds_t;

static ztest_shared_ds_t *ztest_shared_ds;
#define	ZTEST_GET_SHARED_DS(d) (&ztest_shared_ds[d])

typedef struct ztest_scratch_state {
	uint64_t	zs_raidz_scratch_verify_pause;
} ztest_shared_scratch_state_t;

static ztest_shared_scratch_state_t *ztest_scratch_state;

typedef struct ztest_prng_state {
	uint64_t		zs_primary_seed[4];
	volatile uint64_t	zs_jumps;
} ztest_shared_prng_state_t;

static ztest_shared_prng_state_t *ztest_prng_state;

#define	BT_MAGIC	0x123456789abcdefULL
#define	MAXFAULTS(zs) \
	(MAX((zs)->zs_mirrors, 1) * (ztest_opts.zo_raid_parity + 1) - 1)

enum ztest_io_type {
	ZTEST_IO_WRITE_TAG,
	ZTEST_IO_WRITE_PATTERN,
	ZTEST_IO_WRITE_ZEROES,
	ZTEST_IO_TRUNCATE,
	ZTEST_IO_SETATTR,
	ZTEST_IO_REWRITE,
	ZTEST_IO_TYPES
};

typedef struct ztest_block_tag {
	uint64_t	bt_magic;
	uint64_t	bt_objset;
	uint64_t	bt_object;
	uint64_t	bt_dnodesize;
	uint64_t	bt_offset;
	uint64_t	bt_gen;
	uint64_t	bt_txg;
	uint64_t	bt_crtxg;
} ztest_block_tag_t;

typedef struct bufwad {
	uint64_t	bw_index;
	uint64_t	bw_txg;
	uint64_t	bw_data;
} bufwad_t;

/*
 * It would be better to use a rangelock_t per object.  Unfortunately
 * the rangelock_t is not a drop-in replacement for rl_t, because we
 * still need to map from object ID to rangelock_t.
 */
typedef enum {
	ZTRL_READER,
	ZTRL_WRITER,
	ZTRL_APPEND
} rl_type_t;

typedef struct rll {
	void		*rll_writer;
	int		rll_readers;
	kmutex_t	rll_lock;
	kcondvar_t	rll_cv;
} rll_t;

typedef struct rl {
	uint64_t	rl_object;
	uint64_t	rl_offset;
	uint64_t	rl_size;
	rll_t		*rl_lock;
} rl_t;

#define	ZTEST_RANGE_LOCKS	64
#define	ZTEST_OBJECT_LOCKS	64

/*
 * Object descriptor.  Used as a template for object lookup/create/remove.
 */
typedef struct ztest_od {
	uint64_t	od_dir;
	uint64_t	od_object;
	dmu_object_type_t od_type;
	dmu_object_type_t od_crtype;
	uint64_t	od_blocksize;
	uint64_t	od_crblocksize;
	uint64_t	od_crdnodesize;
	uint64_t	od_gen;
	uint64_t	od_crgen;
	char		od_name[ZFS_MAX_DATASET_NAME_LEN];
} ztest_od_t;

/*
 * Per-dataset state.
 */
typedef struct ztest_ds {
	ztest_shared_ds_t *zd_shared;
	objset_t	*zd_os;
	pthread_rwlock_t zd_zilog_lock;
	zilog_t		*zd_zilog;
	ztest_od_t	*zd_od;		/* debugging aid */
	char		zd_name[ZFS_MAX_DATASET_NAME_LEN];
	kmutex_t	zd_dirobj_lock;
	rll_t		zd_object_lock[ZTEST_OBJECT_LOCKS];
	rll_t		zd_range_lock[ZTEST_RANGE_LOCKS];
} ztest_ds_t;

/*
 * Per-iteration state.
 */
typedef void ztest_func_t(ztest_ds_t *zd, uint64_t id);

typedef struct ztest_info {
	ztest_func_t	*zi_func;	/* test function */
	uint64_t	zi_iters;	/* iterations per execution */
	uint64_t	*zi_interval;	/* execute every <interval> seconds */
	const char	*zi_funcname;	/* name of test function */
} ztest_info_t;

typedef struct ztest_shared_callstate {
	uint64_t	zc_count;	/* per-pass count */
	uint64_t	zc_time;	/* per-pass time */
	uint64_t	zc_next;	/* next time to call this function */
} ztest_shared_callstate_t;

static ztest_shared_callstate_t *ztest_shared_callstate;
#define	ZTEST_GET_SHARED_CALLSTATE(c) (&ztest_shared_callstate[c])

ztest_func_t ztest_dmu_read_write;
ztest_func_t ztest_dmu_write_parallel;
ztest_func_t ztest_dmu_object_alloc_free;
ztest_func_t ztest_dmu_object_next_chunk;
ztest_func_t ztest_dmu_commit_callbacks;
ztest_func_t ztest_zap;
ztest_func_t ztest_zap_parallel;
ztest_func_t ztest_zil_commit;
ztest_func_t ztest_zil_remount;
ztest_func_t ztest_dmu_read_write_zcopy;
ztest_func_t ztest_dmu_objset_create_destroy;
ztest_func_t ztest_fzap;
ztest_func_t ztest_dmu_snapshot_create_destroy;
ztest_func_t ztest_dsl_prop_get_set;
ztest_func_t ztest_spa_prop_get_set;
ztest_func_t ztest_spa_create_destroy;
ztest_func_t ztest_fault_inject;
ztest_func_t ztest_dmu_snapshot_hold;
ztest_func_t ztest_scrub;
ztest_func_t ztest_dsl_dataset_promote_busy;
ztest_func_t ztest_vdev_attach_detach;
ztest_func_t ztest_vdev_raidz_attach;
ztest_func_t ztest_vdev_LUN_growth;
ztest_func_t ztest_vdev_add_remove;
ztest_func_t ztest_vdev_class_add;
ztest_func_t ztest_vdev_aux_add_remove;
ztest_func_t ztest_split_pool;
ztest_func_t ztest_reguid;
ztest_func_t ztest_spa_upgrade;
ztest_func_t ztest_device_removal;
ztest_func_t ztest_spa_checkpoint_create_discard;
ztest_func_t ztest_initialize;
ztest_func_t ztest_trim;
ztest_func_t ztest_blake3;
ztest_func_t ztest_fletcher;
ztest_func_t ztest_fletcher_incr;
ztest_func_t ztest_verify_dnode_bt;
ztest_func_t ztest_pool_prefetch_ddt;
ztest_func_t ztest_ddt_prune;
ztest_func_t ztest_spa_log_flushall_start;
ztest_func_t ztest_spa_log_flushall_cancel;
ztest_func_t ztest_pe_append;

static uint64_t zopt_always = 0ULL * NANOSEC;		/* all the time */
static uint64_t zopt_incessant = 1ULL * NANOSEC / 10;	/* every 1/10 second */
static uint64_t zopt_often = 1ULL * NANOSEC;		/* every second */
static uint64_t zopt_sometimes = 10ULL * NANOSEC;	/* every 10 seconds */
static uint64_t zopt_rarely = 60ULL * NANOSEC;		/* every 60 seconds */

#define	ZTI_INIT(func, iters, interval) \
	{   .zi_func = (func), \
	    .zi_iters = (iters), \
	    .zi_interval = (interval), \
	    .zi_funcname = # func }

static ztest_info_t ztest_info[] = {
	ZTI_INIT(ztest_dmu_read_write, 1, &zopt_always),
	ZTI_INIT(ztest_dmu_write_parallel, 10, &zopt_always),
	ZTI_INIT(ztest_dmu_object_alloc_free, 1, &zopt_always),
	ZTI_INIT(ztest_dmu_object_next_chunk, 1, &zopt_sometimes),
	ZTI_INIT(ztest_dmu_commit_callbacks, 1, &zopt_always),
	ZTI_INIT(ztest_zap, 30, &zopt_always),
	ZTI_INIT(ztest_zap_parallel, 100, &zopt_always),
	ZTI_INIT(ztest_split_pool, 1, &zopt_sometimes),
	ZTI_INIT(ztest_zil_commit, 1, &zopt_incessant),
	ZTI_INIT(ztest_zil_remount, 1, &zopt_sometimes),
	ZTI_INIT(ztest_dmu_read_write_zcopy, 1, &zopt_often),
	ZTI_INIT(ztest_dmu_objset_create_destroy, 1, &zopt_often),
	ZTI_INIT(ztest_dsl_prop_get_set, 1, &zopt_often),
	ZTI_INIT(ztest_spa_prop_get_set, 1, &zopt_sometimes),
	ZTI_INIT(ztest_fzap, 1, &zopt_sometimes),
	ZTI_INIT(ztest_dmu_snapshot_create_destroy, 1, &zopt_sometimes),
	ZTI_INIT(ztest_spa_create_destroy, 1, &zopt_sometimes),
	ZTI_INIT(ztest_fault_inject, 1, &zopt_sometimes),
	ZTI_INIT(ztest_dmu_snapshot_hold, 1, &zopt_sometimes),
	ZTI_INIT(ztest_reguid, 1, &zopt_rarely),
	ZTI_INIT(ztest_scrub, 1, &zopt_rarely),
	ZTI_INIT(ztest_spa_upgrade, 1, &zopt_rarely),
	ZTI_INIT(ztest_dsl_dataset_promote_busy, 1, &zopt_rarely),
	ZTI_INIT(ztest_vdev_attach_detach, 1, &zopt_sometimes),
	ZTI_INIT(ztest_vdev_raidz_attach, 1, &zopt_sometimes),
	ZTI_INIT(ztest_vdev_LUN_growth, 1, &zopt_rarely),
	ZTI_INIT(ztest_vdev_add_remove, 1, &ztest_opts.zo_vdevtime),
	ZTI_INIT(ztest_vdev_class_add, 1, &ztest_opts.zo_vdevtime),
	ZTI_INIT(ztest_vdev_aux_add_remove, 1, &ztest_opts.zo_vdevtime),
	ZTI_INIT(ztest_device_removal, 1, &zopt_sometimes),
	ZTI_INIT(ztest_spa_checkpoint_create_discard, 1, &zopt_rarely),
	ZTI_INIT(ztest_initialize, 1, &zopt_sometimes),
	ZTI_INIT(ztest_trim, 1, &zopt_sometimes),
	ZTI_INIT(ztest_blake3, 1, &zopt_rarely),
	ZTI_INIT(ztest_fletcher, 1, &zopt_rarely),
	ZTI_INIT(ztest_fletcher_incr, 1, &zopt_rarely),
	ZTI_INIT(ztest_verify_dnode_bt, 1, &zopt_sometimes),
	ZTI_INIT(ztest_pool_prefetch_ddt, 1, &zopt_rarely),
	ZTI_INIT(ztest_ddt_prune, 1, &zopt_rarely),
	ZTI_INIT(ztest_spa_log_flushall_start, 1, &zopt_rarely),
	ZTI_INIT(ztest_spa_log_flushall_cancel, 1, &zopt_rarely),
	ZTI_INIT(ztest_pe_append, 1, &zopt_sometimes),
};

#define	ZTEST_FUNCS	(sizeof (ztest_info) / sizeof (ztest_info_t))

/*
 * The following struct is used to hold a list of uncalled commit callbacks.
 * The callbacks are ordered by txg number.
 */
typedef struct ztest_cb_list {
	kmutex_t	zcl_callbacks_lock;
	list_t		zcl_callbacks;
} ztest_cb_list_t;

/*
 * Stuff we need to share writably between parent and child.
 */
typedef struct ztest_shared {
	boolean_t	zs_do_init;
	hrtime_t	zs_proc_start;
	hrtime_t	zs_proc_stop;
	hrtime_t	zs_thread_start;
	hrtime_t	zs_thread_stop;
	hrtime_t	zs_thread_kill;
	uint64_t	zs_enospc_count;
	uint64_t	zs_vdev_next_leaf;
	uint64_t	zs_vdev_aux;
	uint64_t	zs_alloc;
	uint64_t	zs_space;
	uint64_t	zs_splits;
	uint64_t	zs_mirrors;
	uint64_t	zs_metaslab_sz;
	uint64_t	zs_metaslab_df_alloc_threshold;
	uint64_t	zs_guid;
	/*
	 * The parity-epoch tables stored so far, by top-level vdev id: the
	 * next pass checks that the pool gives them back after a kill.
	 */
	uint64_t	zs_pe_entries[ZTEST_PE_MAX_VDEVS];
	uint64_t	zs_pe_table[ZTEST_PE_MAX_VDEVS][ZTEST_PE_WORDS];
} ztest_shared_t;

#define	ID_PARALLEL	-1ULL

static char ztest_dev_template[] = "%s/%s.%llua";
static char ztest_aux_template[] = "%s/%s.%s.%llu";
static ztest_shared_t *ztest_shared;

static spa_t *ztest_spa = NULL;
static ztest_ds_t *ztest_ds;

static kmutex_t ztest_vdev_lock;
static boolean_t ztest_device_removal_active = B_FALSE;
static boolean_t ztest_pool_scrubbed = B_FALSE;
static kmutex_t ztest_checkpoint_lock;

/*
 * The ztest_name_lock protects the pool and dataset namespace used by
 * the individual tests. To modify the namespace, consumers must grab
 * this lock as writer. Grabbing the lock as reader will ensure that the
 * namespace does not change while the lock is held.
 */
static pthread_rwlock_t ztest_name_lock;

static boolean_t ztest_dump_core = B_TRUE;
static boolean_t ztest_exiting;

/* Global commit callback list */
static ztest_cb_list_t zcl;
/* Commit cb delay */
static uint64_t zc_min_txg_delay = UINT64_MAX;
static int zc_cb_counter = 0;

/*
 * Minimum number of commit callbacks that need to be registered for us to check
 * whether the minimum txg delay is acceptable.
 */
#define	ZTEST_COMMIT_CB_MIN_REG	100

/*
 * If a number of txgs equal to this threshold have been created after a commit
 * callback has been registered but not called, then we assume there is an
 * implementation bug.
 */
#define	ZTEST_COMMIT_CB_THRESH	(TXG_CONCURRENT_STATES + 1000)

enum ztest_object {
	ZTEST_META_DNODE = 0,
	ZTEST_DIROBJ,
	ZTEST_OBJECTS
};

static __attribute__((noreturn)) void usage(boolean_t requested);
static int ztest_scrub_impl(spa_t *spa);

static void
dump_debug_buffer(void)
{
	ssize_t ret __attribute__((unused));

	if (!ztest_opts.zo_dump_dbgmsg)
		return;

	/*
	 * We use write() instead of printf() so that this function
	 * is safe to call from a signal handler.
	 */
	ret = write(STDERR_FILENO, "\n", 1);
	zfs_dbgmsg_print(STDERR_FILENO, "ztest");
}

static void sig_handler(int signo)
{
	struct sigaction action;

	libspl_backtrace(STDERR_FILENO);
	dump_debug_buffer();

	/*
	 * Restore default action and re-raise signal so SIGSEGV and
	 * SIGABRT can trigger a core dump.
	 */
	action.sa_handler = SIG_DFL;
	sigemptyset(&action.sa_mask);
	action.sa_flags = 0;
	(void) sigaction(signo, &action, NULL);
	raise(signo);
}

#define	FATAL_MSG_SZ	1024

static const char *fatal_msg;

static __attribute__((format(printf, 2, 3))) __attribute__((noreturn)) void
fatal(int do_perror, const char *message, ...)
{
	va_list args;
	int save_errno = errno;
	char *buf;

	(void) fflush(stdout);
	buf = kmem_alloc(FATAL_MSG_SZ, KM_SLEEP);
	if (buf == NULL)
		goto out;

	va_start(args, message);
	(void) sprintf(buf, "ztest: ");
	/* LINTED */
	(void) vsprintf(buf + strlen(buf), message, args);
	va_end(args);
	if (do_perror) {
		(void) snprintf(buf + strlen(buf), FATAL_MSG_SZ - strlen(buf),
		    ": %s", strerror(save_errno));
	}
	(void) fprintf(stderr, "%s\n", buf);
	fatal_msg = buf;			/* to ease debugging */

out:
	if (ztest_dump_core) {
		abort();
	} else {
		// NOTE: Not safe if we've called kernel_fini already
		dump_debug_buffer();
	}

	exit(3);
}

static int
str2shift(const char *buf)
{
	const char *ends = "BKMGTPEZ";
	int i, len;

	if (buf[0] == '\0')
		return (0);

	len = strlen(ends);
	for (i = 0; i < len; i++) {
		if (toupper(buf[0]) == ends[i])
			break;
	}
	if (i == len) {
		(void) fprintf(stderr, "ztest: invalid bytes suffix: %s\n",
		    buf);
		usage(B_FALSE);
	}
	if (buf[1] == '\0' || (toupper(buf[1]) == 'B' && buf[2] == '\0')) {
		return (10*i);
	}
	(void) fprintf(stderr, "ztest: invalid bytes suffix: %s\n", buf);
	usage(B_FALSE);
}

static uint64_t
nicenumtoull(const char *buf)
{
	char *end;
	uint64_t val;

	val = strtoull(buf, &end, 0);
	if (end == buf) {
		(void) fprintf(stderr, "ztest: bad numeric value: %s\n", buf);
		usage(B_FALSE);
	} else if (end[0] == '.') {
		double fval = strtod(buf, &end);
		fval *= pow(2, str2shift(end));
		/*
		 * UINT64_MAX is not exactly representable as a double.
		 * The closest representation is UINT64_MAX + 1, so we
		 * use a >= comparison instead of > for the bounds check.
		 */
		if (fval >= (double)UINT64_MAX) {
			(void) fprintf(stderr, "ztest: value too large: %s\n",
			    buf);
			usage(B_FALSE);
		}
		val = (uint64_t)fval;
	} else {
		int shift = str2shift(end);
		if (shift >= 64 || (val << shift) >> shift != val) {
			(void) fprintf(stderr, "ztest: value too large: %s\n",
			    buf);
			usage(B_FALSE);
		}
		val <<= shift;
	}
	return (val);
}

typedef struct ztest_option {
	const char	short_opt;
	const char	*long_opt;
	const char	*long_opt_param;
	const char	*comment;
	unsigned int	default_int;
	const char	*default_str;
} ztest_option_t;

/*
 * The following option_table is used for generating the usage info as well as
 * the long and short option information for calling getopt_long().
 */
static ztest_option_t option_table[] = {
	{ 'v',	"vdevs", "INTEGER", "Number of vdevs", DEFAULT_VDEV_COUNT,
	    NULL},
	{ 's',	"vdev-size", "INTEGER", "Size of each vdev",
	    NO_DEFAULT, DEFAULT_VDEV_SIZE_STR},
	{ 'a',	"alignment-shift", "INTEGER",
	    "Alignment shift; use 0 for random", DEFAULT_ASHIFT, NULL},
	{ 'm',	"mirror-copies", "INTEGER", "Number of mirror copies",
	    DEFAULT_MIRRORS, NULL},
	{ 'r',	"raid-disks", "INTEGER", "Number of raidz/draid disks",
	    DEFAULT_RAID_CHILDREN, NULL},
	{ 'R',	"raid-parity", "INTEGER", "Raid parity",
	    DEFAULT_RAID_PARITY, NULL},
	{ 'K',  "raid-kind", "raidz|eraidz|draid|anymirror|random", "Raid kind",
	    NO_DEFAULT, "random"},
	{ 'D',	"draid-data", "INTEGER", "Number of draid data drives",
	    DEFAULT_DRAID_DATA, NULL},
	{ 'S',	"draid-spares", "INTEGER", "Number of draid spares",
	    DEFAULT_DRAID_SPARES, NULL},
	{ 'd',	"datasets", "INTEGER", "Number of datasets",
	    DEFAULT_DATASETS_COUNT, NULL},
	{ 't',	"threads", "INTEGER", "Number of ztest threads",
	    DEFAULT_THREADS, NULL},
	{ 'g',	"gang-block-threshold", "INTEGER",
	    "Metaslab gang block threshold",
	    NO_DEFAULT, DEFAULT_FORCE_GANGING_STR},
	{ 'i',	"init-count", "INTEGER", "Number of times to initialize pool",
	    DEFAULT_INITS, NULL},
	{ 'k',	"kill-percentage", "INTEGER", "Kill percentage",
	    NO_DEFAULT, DEFAULT_KILLRATE_STR},
	{ 'p',	"pool-name", "STRING", "Pool name",
	    NO_DEFAULT, DEFAULT_POOL},
	{ 'f',	"vdev-file-directory", "PATH", "File directory for vdev files",
	    NO_DEFAULT, DEFAULT_VDEV_DIR},
	{ 'M',	"multi-host", NULL,
	    "Multi-host; create the pool with multihost enabled",
	    NO_DEFAULT, NULL},
	{ 'E',	"use-existing-pool", NULL,
	    "Use existing pool instead of creating new one", NO_DEFAULT, NULL},
	{ 'T',	"run-time", "INTEGER", "Total run time",
	    NO_DEFAULT, DEFAULT_RUN_TIME_STR},
	{ 'P',	"pass-time", "INTEGER", "Time per pass",
	    NO_DEFAULT, DEFAULT_PASS_TIME_STR},
	{ 'F',	"freeze-loops", "INTEGER", "Max loops in spa_freeze()",
	    DEFAULT_MAX_LOOPS, NULL},
	{ 'B',	"alt-ztest", "PATH", "Alternate ztest path",
	    NO_DEFAULT, NULL},
	{ 'C',	"vdev-class-state", "on|off|random", "vdev class state",
	    NO_DEFAULT, "random"},
	{ 'X', "raidz-expansion", NULL,
	    "Perform a dedicated raidz expansion test",
	    NO_DEFAULT, NULL},
	{ 'Y', "raidz-parity-epochs", "CHECKS",
	    "Perform a dedicated raidz parity-epoch allocation test",
	    NO_DEFAULT, NULL},
	{ 'Z', "raidz-parity-epochs-mix", NULL,
	    "Change the parity and width of raidz vdevs during the run",
	    NO_DEFAULT, NULL},
	{ 'W', "raidz-parity-epochs-test", NULL,
	    "Perform a dedicated raidz parity-epoch test",
	    NO_DEFAULT, NULL},
	{ 'o',	"option", "\"NAME=VALUE\"",
	    "Set the named tunable to the given value",
	    NO_DEFAULT, NULL},
	{ 'G',	"dump-debug-msg", NULL,
	    "Dump zfs_dbgmsg buffer before exiting due to an error",
	    NO_DEFAULT, NULL},
	{ 'J',	"fishing", "seed",
	    "Reproduce a specific sequence of pseudo-random numbers",
	    NO_DEFAULT, NULL},
	{ 'V',	"verbose", NULL,
	    "Verbose (use multiple times for ever more verbosity)",
	    NO_DEFAULT, NULL},
	{ 'h',	"help",	NULL, "Show this help",
	    NO_DEFAULT, NULL},
	{0, 0, 0, 0, 0, 0}
};

static struct option *long_opts = NULL;
static char *short_opts = NULL;

static void
init_options(void)
{
	ASSERT0P(long_opts);
	ASSERT0P(short_opts);

	int count = sizeof (option_table) / sizeof (option_table[0]);
	long_opts = kmem_alloc(sizeof (struct option) * count, KM_SLEEP);

	short_opts = kmem_alloc(sizeof (char) * 2 * count, KM_SLEEP);
	int short_opt_index = 0;

	for (int i = 0; i < count; i++) {
		long_opts[i].val = option_table[i].short_opt;
		long_opts[i].name = option_table[i].long_opt;
		long_opts[i].has_arg = option_table[i].long_opt_param != NULL
		    ? required_argument : no_argument;
		long_opts[i].flag = NULL;
		short_opts[short_opt_index++] = option_table[i].short_opt;
		if (option_table[i].long_opt_param != NULL) {
			short_opts[short_opt_index++] = ':';
		}
	}
}

static void
fini_options(void)
{
	int count = sizeof (option_table) / sizeof (option_table[0]);

	kmem_free(long_opts, sizeof (struct option) * count);
	kmem_free(short_opts, sizeof (char) * 2 * count);

	long_opts = NULL;
	short_opts = NULL;
}

static __attribute__((noreturn)) void
usage(boolean_t requested)
{
	char option[80];
	FILE *fp = requested ? stdout : stderr;

	(void) fprintf(fp, "Usage: %s [OPTIONS...]\n", DEFAULT_POOL);
	for (int i = 0; option_table[i].short_opt != 0; i++) {
		if (option_table[i].long_opt_param != NULL) {
			(void) sprintf(option, "  -%c --%s=%s",
			    option_table[i].short_opt,
			    option_table[i].long_opt,
			    option_table[i].long_opt_param);
		} else {
			(void) sprintf(option, "  -%c --%s",
			    option_table[i].short_opt,
			    option_table[i].long_opt);
		}
		(void) fprintf(fp, "  %-43s%s", option,
		    option_table[i].comment);

		if (option_table[i].long_opt_param != NULL) {
			if (option_table[i].default_str != NULL) {
				(void) fprintf(fp, " (default: %s)",
				    option_table[i].default_str);
			} else if (option_table[i].default_int != NO_DEFAULT) {
				(void) fprintf(fp, " (default: %u)",
				    option_table[i].default_int);
			}
		}
		(void) fprintf(fp, "\n");
	}
	exit(requested ? 0 : 1);
}

/*
 * xoshiro256++ 1.0 PRNG by David Blackman and Sebastiano Vigna
 *
 * xoshiro256plusplus_* functions are copied and adopted from the following
 * CC-0 licensed file:
 *     https://prng.di.unimi.it/xoshiro256plusplus.c
 *
 * This is a minimal userspace implementation of the PRNG for ztest. The
 * same implementation exists in module/os/linux/spl/spl-generic.c, which is
 * specifically adapted for the Linux kernel only, whereas this version is used
 * by ztest in userspace regardless of the specific platform.
 *
 */

static inline uint64_t
xoshiro256plusplus_rotl(const uint64_t x, int k)
{
	return (x << k) | (x >> (64 - k));
}

static uint64_t
xoshiro256plusplus_next(uint64_t *s)
{
	const uint64_t result = xoshiro256plusplus_rotl(s[0] + s[3], 23) + s[0];

	const uint64_t t = s[1] << 17;

	s[2] ^= s[0];
	s[3] ^= s[1];
	s[1] ^= s[2];
	s[0] ^= s[3];

	s[2] ^= t;

	s[3] = xoshiro256plusplus_rotl(s[3], 45);

	return (result);
}

static void
xoshiro256plusplus_jump(uint64_t *s)
{
	static const uint64_t JUMP[] = { 0x180ec6d33cfd0aba, 0xd5a61266f0c9392c,
	    0xa9582618e03fc9aa, 0x39abdc4529b1661c };

	uint64_t s0 = 0;
	uint64_t s1 = 0;
	uint64_t s2 = 0;
	uint64_t s3 = 0;
	for (int i = 0; i < sizeof (JUMP) / sizeof (*JUMP); i++)
		for (int b = 0; b < 64; b++) {
			if (JUMP[i] & UINT64_C(1) << b) {
				s0 ^= s[0];
				s1 ^= s[1];
				s2 ^= s[2];
				s3 ^= s[3];
			}
			xoshiro256plusplus_next(s);
		}

	s[0] = s0;
	s[1] = s1;
	s[2] = s2;
	s[3] = s3;
}

static __thread volatile uint64_t seeded;
static __thread uint64_t seed[4];

static uint64_t
ztest_random_flags(uint64_t range, boolean_t fishing)
{
	uint64_t r;

	if (range == 0)
		return (0);

	if (fishing)
		goto fishing;

	random_get_pseudo_bytes((uint8_t *)&r, sizeof (r));

	return (r % range);

fishing:
	if (atomic_load_64(&ztest_prng_state->zs_jumps) == 0) {
		memcpy(ztest_prng_state->zs_primary_seed,
		    ztest_opts.zo_fishing_seed,
		    sizeof (ztest_opts.zo_fishing_seed));
		if (ztest_prng_state->zs_primary_seed[0] == 0 &&
		    ztest_prng_state->zs_primary_seed[1] == 0 &&
		    ztest_prng_state->zs_primary_seed[2] == 0 &&
		    ztest_prng_state->zs_primary_seed[3] == 0) {
			random_force_pseudo(B_FALSE);
			random_get_pseudo_bytes(
			    (uint8_t *)ztest_prng_state->zs_primary_seed,
			    sizeof (ztest_prng_state->zs_primary_seed));
		}
		if (ztest_opts.zo_verbose >= 1) {
			printf("primary_prng_seed="
			    "%016llx%016llx%016llx%016llx\n",
			    (u_longlong_t)ztest_prng_state->zs_primary_seed[0],
			    (u_longlong_t)ztest_prng_state->zs_primary_seed[1],
			    (u_longlong_t)ztest_prng_state->zs_primary_seed[2],
			    (u_longlong_t)ztest_prng_state->zs_primary_seed[3]);
		}
	}
	if (atomic_load_64(&seeded) == 0) {
		memcpy(seed, ztest_prng_state->zs_primary_seed,
		    sizeof (ztest_prng_state->zs_primary_seed));
		uint64_t jumps = atomic_inc_64_nv(
		    &ztest_prng_state->zs_jumps);
		for (uint64_t i = 0; i < jumps; i++)
			xoshiro256plusplus_jump(seed);
		atomic_inc_64(&seeded);
		if (ztest_opts.zo_verbose >= 5) {
			printf("thread prng_seed="
			    "%016llx%016llx%016llx%016llx\n",
			    (u_longlong_t)seed[0], (u_longlong_t)seed[1],
			    (u_longlong_t)seed[2], (u_longlong_t)seed[3]);
		}
	}
	r = xoshiro256plusplus_next(seed);

	return (r % range);
}

static uint64_t
ztest_random(uint64_t range)
{
	return (ztest_random_flags(range, ztest_opts.zo_fishing));
}

static void
ztest_random_bytes(uint8_t *buf, size_t len)
{
	uint64_t rnd;
	size_t cnt;

	while (len > 0) {
		rnd = ztest_random(UINT64_MAX);
		cnt = (len > sizeof (rnd)) ? sizeof (rnd) : len;
		memcpy(buf, &rnd, cnt);
		buf += cnt;
		len -= cnt;
	}
}

typedef struct ztest_fishing_thread_arg {
	void (*func)(void *);
	void *arg;
} ztest_fishing_thread_arg_t;

static __attribute__((noreturn)) void
ztest_fishing_thread(void *arg)
{
	(void) ztest_random(1); /* trigger seed lazy init for this thread */

	ztest_fishing_thread_arg_t ftarg = *(ztest_fishing_thread_arg_t *)arg;
	kmem_free(arg, sizeof (ztest_fishing_thread_arg_t));

	ftarg.func(ftarg.arg);

	thread_exit();
}

static kthread_t *
ztest_thread_create(const char *name,
    void *stk, size_t stksize, void (*func)(void *), void *arg,
    size_t len, proc_t *pp, int state, pri_t pri)
{
	(void) stk, (void) len, (void) pp, (void) pri;
	kthread_t *result;
	ztest_fishing_thread_arg_t *ftargp;
	uint64_t jumps;

	if (ztest_opts.zo_fishing)
		goto fishing;

	return (thread_create_named(name, stk, stksize, func, arg, len, pp,
	    state, pri));

fishing:
	ftargp = kmem_alloc(sizeof (ztest_fishing_thread_arg_t), KM_SLEEP);
	ftargp->func = func;
	ftargp->arg = arg;

	jumps = atomic_load_64(&ztest_prng_state->zs_jumps);
	result = thread_create_named(name, stk, stksize,
	    ztest_fishing_thread, ftargp, len, pp, state, pri);
	while (atomic_load_64(&ztest_prng_state->zs_jumps) == jumps) {
		/*
		 * Let this thread initialize its seed. Sleep briefly so
		 * the fishing thread is not starved on a single-CPU or
		 * heavily loaded system.
		 */
		usleep(1000);
	}

	return (result);
}

#define	_thread_create_named(name, stk, stksize, func, arg, len, \
    pp, state, pri)	\
	ztest_thread_create(name, stk, stksize, func, arg, len, pp, state, pri)
#define	_thread_create(stk, stksize, func, arg, len, pp, state, pri)	\
	ztest_thread_create(#func, stk, stksize, func, arg, len, pp, state, pri)

static int
ztest_parse_epochs_checks(const char *input)
{
	char *list = strdup(input);
	char *save = NULL;
	int checks = 0;

	if (list == NULL)
		fatal(B_TRUE, "strdup failed");
	for (char *name = strtok_r(list, ",", &save); name != NULL;
	    name = strtok_r(NULL, ",", &save)) {
		if (strcmp(name, "all") == 0) {
			checks |= ZTEST_EPOCHS_ALL;
		} else if (strcmp(name, "arith") == 0) {
			checks |= ZTEST_EPOCHS_ARITH;
		} else if (strcmp(name, "gang") == 0) {
			checks |= ZTEST_EPOCHS_GANG;
		} else if (strcmp(name, "zil") == 0) {
			checks |= ZTEST_EPOCHS_ZIL;
		} else if (strcmp(name, "io") == 0) {
			checks |= ZTEST_EPOCHS_IO;
		} else {
			(void) fprintf(stderr, "invalid -Y check '%s'\n", name);
			usage(B_FALSE);
		}
	}
	free(list);
	if (checks == 0)
		usage(B_FALSE);
	return (checks);
}

static void
ztest_parse_name_value(const char *input, ztest_shared_opts_t *zo)
{
	char name[32];
	char *value;
	int state;

	(void) strlcpy(name, input, sizeof (name));

	value = strchr(name, '=');
	if (value == NULL) {
		(void) fprintf(stderr, "missing value in property=value "
		    "'-C' argument (%s)\n", input);
		usage(B_FALSE);
	}
	*(value) = '\0';
	value++;

	if (strcmp(value, "on") == 0) {
		state = ZTEST_VDEV_CLASS_ON;
	} else if (strcmp(value, "off") == 0) {
		state = ZTEST_VDEV_CLASS_OFF;
	} else if (strcmp(value, "random") == 0) {
		state = ZTEST_VDEV_CLASS_RND;
	} else {
		(void) fprintf(stderr, "invalid property value '%s'\n", value);
		usage(B_FALSE);
	}

	if (strcmp(name, "special") == 0) {
		zo->zo_special_vdevs = state;
	} else {
		(void) fprintf(stderr, "invalid property name '%s'\n", name);
		usage(B_FALSE);
	}
	if (zo->zo_verbose >= 3)
		(void) printf("%s vdev state is '%s'\n", name, value);
}

static void
process_options(int argc, char **argv)
{
	char *path;
	ztest_shared_opts_t *zo = &ztest_opts;

	int opt;
	uint64_t value;
	const char *raid_kind = "random";

	memcpy(zo, &ztest_opts_defaults, sizeof (*zo));

	init_options();

	while ((opt = getopt_long(argc, argv, short_opts, long_opts,
	    NULL)) != EOF) {
		value = 0;
		switch (opt) {
		case 'v':
		case 's':
		case 'a':
		case 'm':
		case 'r':
		case 'R':
		case 'D':
		case 'S':
		case 'd':
		case 't':
		case 'g':
		case 'i':
		case 'k':
		case 'T':
		case 'P':
		case 'F':
			value = nicenumtoull(optarg);
		}
		switch (opt) {
		case 'v':
			zo->zo_vdevs = value;
			break;
		case 's':
			zo->zo_vdev_size = MAX(SPA_MINDEVSIZE, value);
			break;
		case 'a':
			zo->zo_ashift = value;
			break;
		case 'm':
			zo->zo_mirrors = value;
			break;
		case 'r':
			zo->zo_raid_children = MAX(1, value);
			break;
		case 'R':
			zo->zo_raid_parity = MIN(MAX(value, 1), 3);
			break;
		case 'K':
			raid_kind = optarg;
			break;
		case 'D':
			zo->zo_draid_data = MAX(1, value);
			break;
		case 'S':
			zo->zo_draid_spares = MAX(1, value);
			break;
		case 'd':
			zo->zo_datasets = MAX(1, value);
			break;
		case 't':
			zo->zo_threads = MAX(1, value);
			break;
		case 'g':
			zo->zo_metaslab_force_ganging =
			    MAX(SPA_MINBLOCKSIZE << 1, value);
			break;
		case 'i':
			zo->zo_init = value;
			break;
		case 'k':
			zo->zo_killrate = value;
			break;
		case 'p':
			(void) strlcpy(zo->zo_pool, optarg,
			    sizeof (zo->zo_pool));
			break;
		case 'f':
			path = realpath(optarg, NULL);
			if (path == NULL) {
				(void) fprintf(stderr, "error: %s: %s\n",
				    optarg, strerror(errno));
				usage(B_FALSE);
			} else {
				(void) strlcpy(zo->zo_dir, path,
				    sizeof (zo->zo_dir));
				free(path);
			}
			break;
		case 'M':
			zo->zo_mmp_test = 1;
			break;
		case 'V':
			zo->zo_verbose++;
			break;
		case 'X':
			zo->zo_raidz_expand_test = RAIDZ_EXPAND_REQUESTED;
			break;
		case 'Y':
			zo->zo_raidz_epochs_test = RAIDZ_EPOCHS_REQUESTED;
			zo->zo_raidz_epochs_checks =
			    ztest_parse_epochs_checks(optarg);
			break;
		case 'Z':
			zo->zo_pe_mix = B_TRUE;
			break;
		case 'W':
			zo->zo_pe_test = ZTEST_PE_REQUESTED;
			break;
		case 'E':
			zo->zo_init = 0;
			break;
		case 'T':
			zo->zo_time = value;
			break;
		case 'P':
			zo->zo_passtime = MAX(1, value);
			break;
		case 'F':
			zo->zo_maxloops = MAX(1, value);
			break;
		case 'B':
			(void) strlcpy(zo->zo_alt_ztest, optarg,
			    sizeof (zo->zo_alt_ztest));
			break;
		case 'C':
			ztest_parse_name_value(optarg, zo);
			break;
		case 'o':
			if (zo->zo_gvars_count >= ZO_GVARS_MAX_COUNT) {
				(void) fprintf(stderr,
				    "max global var count (%zu) exceeded\n",
				    ZO_GVARS_MAX_COUNT);
				usage(B_FALSE);
			}
			char *v = zo->zo_gvars[zo->zo_gvars_count];
			if (strlcpy(v, optarg, ZO_GVARS_MAX_ARGLEN) >=
			    ZO_GVARS_MAX_ARGLEN) {
				(void) fprintf(stderr,
				    "global var option '%s' is too long\n",
				    optarg);
				usage(B_FALSE);
			}
			zo->zo_gvars_count++;
			break;
		case 'G':
			zo->zo_dump_dbgmsg = 1;
			break;
		case 'J':
			zo->zo_fishing = 1;
			if (strlen(optarg) == 0 || strcmp(optarg, "0") == 0) {
				/* ok, no seed provided to disable fishing */
				zo->zo_fishing = 0;
				break;
			} else if (strlen(optarg) != 64) {
				(void) fprintf(stderr,
				    "fishing seed must be 64 hex digits: %s\n",
				    optarg);
				usage(B_FALSE);
			}
			for (int i = 0; i < 4; i++) {
				char s[17];
				char *end = NULL;
				memcpy(s, optarg + i * 16, 16);
				s[16] = '\0';
				errno = 0;
				zo->zo_fishing_seed[i] = strtoull(s, &end, 16);
				if (errno != 0 || end != s + 16) {
					(void) fprintf(stderr,
					    "invalid fishing seed: %s\n",
					    optarg);
					usage(B_FALSE);
				}
			}
			break;
		case 'h':
			usage(B_TRUE);
			break;
		case '?':
		default:
			usage(B_FALSE);
			break;
		}
	}

	fini_options();

	/* Force compatible options for raidz expansion run */
	if (zo->zo_raidz_expand_test == RAIDZ_EXPAND_REQUESTED) {
		zo->zo_mmp_test = 0;
		zo->zo_mirrors = 0;
		zo->zo_vdevs = 1;
		zo->zo_vdev_size = DEFAULT_VDEV_SIZE * 2;
		zo->zo_raid_do_expand = B_FALSE;
		raid_kind = "raidz";
	}

	/* Force compatible options for the raidz parity-epoch run */
	if (zo->zo_raidz_epochs_test == RAIDZ_EPOCHS_REQUESTED) {
		if (zo->zo_raidz_expand_test != RAIDZ_EXPAND_NONE) {
			(void) fprintf(stderr, "-X and -Y are exclusive\n");
			usage(B_FALSE);
		}
		zo->zo_mmp_test = 0;
		zo->zo_mirrors = 0;
		zo->zo_vdevs = 1;
		zo->zo_raid_do_expand = B_FALSE;
		raid_kind = "raidz";
	}

	/*
	 * Parity epochs live in the table of a top-level raidz vdev that has
	 * not been expanded, and the widest parity a table can hold needs
	 * four columns.
	 */
	if (zo->zo_pe_mix || zo->zo_pe_test != ZTEST_PE_NONE) {
		if (zo->zo_raidz_expand_test != RAIDZ_EXPAND_NONE ||
		    zo->zo_raidz_epochs_test != RAIDZ_EPOCHS_NONE ||
		    (zo->zo_pe_mix && zo->zo_pe_test != ZTEST_PE_NONE)) {
			(void) fprintf(stderr,
			    "-X, -Y, -Z and -W are exclusive\n");
			usage(B_FALSE);
		}
		zo->zo_mirrors = 0;
		zo->zo_vdevs = MAX(zo->zo_vdevs, 1);
		zo->zo_raid_children = MAX(zo->zo_raid_children, 4);
		zo->zo_raid_do_expand = B_FALSE;
		raid_kind = "raidz";
	}

	/* The dedicated test checks one vdev, and has no use for multihost */
	if (zo->zo_pe_test != ZTEST_PE_NONE) {
		zo->zo_mmp_test = 0;
		zo->zo_vdevs = 1;
	}

	/*
	 * The pool is created with the multihost property under -M, and that
	 * property cannot be set without a hostid.  Say so here rather than
	 * aborting inside spa_create() later.  zloop.sh exports ZFS_HOSTID
	 * for its multihost iterations.
	 */
	if (zo->zo_mmp_test && get_system_hostid() == 0) {
		(void) fprintf(stderr, "-M requires a non-zero hostid\n");
		exit(1);
	}

	if (strcmp(raid_kind, "random") == 0) {
		switch (ztest_random_flags(4, B_FALSE)) {
		case 0:
			raid_kind = "raidz";
			break;
		case 1:
			raid_kind = "eraidz";
			break;
		case 2:
			raid_kind = "draid";
			break;
		case 3:
			raid_kind = "anymirror";
			break;
		}

		if (ztest_opts.zo_verbose >= 3)
			(void) printf("choosing RAID type '%s'\n", raid_kind);
	}

	if (strcmp(raid_kind, "draid") == 0) {
		uint64_t min_devsize;

		/* With fewer disk use 256M, otherwise 128M is OK */
		min_devsize = (ztest_opts.zo_raid_children < 16) ?
		    (256ULL << 20) : (128ULL << 20);

		/* No top-level mirrors with dRAID for now */
		zo->zo_mirrors = 0;

		/* Use more appropriate defaults for dRAID */
		if (zo->zo_vdevs == ztest_opts_defaults.zo_vdevs)
			zo->zo_vdevs = 1;
		if (zo->zo_raid_children ==
		    ztest_opts_defaults.zo_raid_children)
			zo->zo_raid_children = 16;
		if (zo->zo_ashift < 12)
			zo->zo_ashift = 12;
		if (zo->zo_vdev_size < min_devsize)
			zo->zo_vdev_size = min_devsize;

		if (zo->zo_draid_data + zo->zo_raid_parity >
		    zo->zo_raid_children - zo->zo_draid_spares) {
			(void) fprintf(stderr, "error: too few draid "
			    "children (%d) for stripe width (%d)\n",
			    zo->zo_raid_children,
			    zo->zo_draid_data + zo->zo_raid_parity);
			usage(B_FALSE);
		}

		(void) strlcpy(zo->zo_raid_type, VDEV_TYPE_DRAID,
		    sizeof (zo->zo_raid_type));

	} else if (strcmp(raid_kind, "eraidz") == 0) {
		/* using eraidz (expandable raidz) */
		zo->zo_raid_do_expand = B_TRUE;

		/* tests expect top-level to be raidz */
		zo->zo_mirrors = 0;
		zo->zo_vdevs = 1;

		/* Make sure parity is less than data columns */
		zo->zo_raid_parity = MIN(zo->zo_raid_parity,
		    zo->zo_raid_children - 1);

	} else if (strcmp(raid_kind, "raidz") == 0) {
		zo->zo_raid_parity = MIN(zo->zo_raid_parity,
		    zo->zo_raid_children - 1);
	} else if (strcmp(raid_kind, "anymirror") == 0) {
		uint64_t min_devsize;

		/* With fewer disks use 1G, otherwise 512M is OK */
		min_devsize = (ztest_opts.zo_raid_children < 16) ?
		    (1ULL << 30) : (512ULL << 20);
		if (zo->zo_vdev_size < min_devsize)
			zo->zo_vdev_size = min_devsize;

		zo->zo_raid_parity = MIN(zo->zo_raid_parity,
		    zo->zo_raid_children - 1);

		/* anyraid maps are only synced for top-level anyraid vdevs */
		zo->zo_mirrors = 0;

		(void) strlcpy(zo->zo_raid_type, VDEV_TYPE_ANYMIRROR,
		    sizeof (zo->zo_raid_type));
	} else {
		fatal(B_FALSE, "invalid raid kind %s", raid_kind);
	}

	zo->zo_vdevtime =
	    (zo->zo_vdevs > 0 ? zo->zo_time * NANOSEC / zo->zo_vdevs :
	    UINT64_MAX >> 2);

	if (*zo->zo_alt_ztest) {
		const char *invalid_what = "ztest";
		char *val = zo->zo_alt_ztest;
		if (0 != access(val, X_OK) ||
		    (strrchr(val, '/') == NULL && (errno == EINVAL)))
			goto invalid;

		int dirlen = strrchr(val, '/') - val;
		strlcpy(zo->zo_alt_libpath, val,
		    MIN(sizeof (zo->zo_alt_libpath), dirlen + 1));
		invalid_what = "library path", val = zo->zo_alt_libpath;
		if (strrchr(val, '/') == NULL && (errno == EINVAL))
			goto invalid;
		*strrchr(val, '/') = '\0';
		strlcat(val, "/lib", sizeof (zo->zo_alt_libpath));

		if (0 != access(zo->zo_alt_libpath, X_OK))
			goto invalid;
		return;

invalid:
		ztest_dump_core = B_FALSE;
		fatal(B_TRUE, "invalid alternate %s %s", invalid_what, val);
	}
}

static void
ztest_kill(ztest_shared_t *zs)
{
	zs->zs_alloc = metaslab_class_get_alloc(spa_normal_class(ztest_spa));
	zs->zs_space = metaslab_class_get_space(spa_normal_class(ztest_spa));

	/*
	 * Before we kill ourselves, make sure that the config is updated.
	 * See comment above spa_write_cachefile().
	 */
	if (raidz_expand_pause_point != RAIDZ_EXPAND_PAUSE_NONE) {
		if (spa_namespace_tryenter(FTAG)) {
			spa_write_cachefile(ztest_spa, B_FALSE, B_FALSE,
			    B_FALSE);
			spa_namespace_exit(FTAG);

			ztest_scratch_state->zs_raidz_scratch_verify_pause =
			    raidz_expand_pause_point;
		} else {
			/*
			 * Do not verify scratch object in case if
			 * spa_namespace_lock cannot be acquired,
			 * it can cause deadlock in spa_config_update().
			 */
			raidz_expand_pause_point = RAIDZ_EXPAND_PAUSE_NONE;

			return;
		}
	} else {
		spa_namespace_enter(FTAG);
		spa_write_cachefile(ztest_spa, B_FALSE, B_FALSE, B_FALSE);
		spa_namespace_exit(FTAG);
	}

	(void) raise(SIGKILL);
}

static void
ztest_record_enospc(const char *s)
{
	(void) s;
	ztest_shared->zs_enospc_count++;
}

static uint64_t
ztest_get_ashift(void)
{
	if (ztest_opts.zo_ashift == 0)
		return (SPA_MINBLOCKSHIFT + ztest_random(5));
	return (ztest_opts.zo_ashift);
}

static boolean_t
ztest_is_draid_spare(const char *name)
{
	uint64_t spare_id = 0, parity = 0, vdev_id = 0;

	if (sscanf(name, VDEV_TYPE_DRAID "%"PRIu64"-%"PRIu64"-%"PRIu64"",
	    &parity, &vdev_id, &spare_id) == 3) {
		return (B_TRUE);
	}

	return (B_FALSE);
}

static nvlist_t *
make_vdev_file(const char *path, const char *aux, const char *pool,
    size_t size, uint64_t ashift)
{
	char *pathbuf = NULL;
	uint64_t vdev;
	nvlist_t *file;
	boolean_t draid_spare = B_FALSE;


	if (ashift == 0)
		ashift = ztest_get_ashift();

	if (path == NULL) {
		pathbuf = kmem_alloc(MAXPATHLEN, KM_SLEEP);
		path = pathbuf;

		if (aux != NULL) {
			vdev = ztest_shared->zs_vdev_aux;
			(void) snprintf(pathbuf, MAXPATHLEN,
			    ztest_aux_template, ztest_opts.zo_dir,
			    pool == NULL ? ztest_opts.zo_pool : pool,
			    aux, vdev);
		} else {
			vdev = ztest_shared->zs_vdev_next_leaf++;
			(void) snprintf(pathbuf, MAXPATHLEN,
			    ztest_dev_template, ztest_opts.zo_dir,
			    pool == NULL ? ztest_opts.zo_pool : pool, vdev);
		}
	} else {
		draid_spare = ztest_is_draid_spare(path);
	}

	if (size != 0 && !draid_spare) {
		int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0666);
		if (fd == -1)
			fatal(B_TRUE, "can't open %s", path);
		if (ftruncate(fd, size) != 0)
			fatal(B_TRUE, "can't ftruncate %s", path);
		(void) close(fd);
	}

	file = fnvlist_alloc();
	fnvlist_add_string(file, ZPOOL_CONFIG_TYPE,
	    draid_spare ? VDEV_TYPE_DRAID_SPARE : VDEV_TYPE_FILE);
	fnvlist_add_string(file, ZPOOL_CONFIG_PATH, path);
	fnvlist_add_uint64(file, ZPOOL_CONFIG_ASHIFT, ashift);
	kmem_free(pathbuf, MAXPATHLEN);

	return (file);
}

static nvlist_t *
make_vdev_raid(const char *path, const char *aux, const char *pool, size_t size,
    uint64_t ashift, int r)
{
	nvlist_t *raid, **child;
	int c;

	if (r < 2)
		return (make_vdev_file(path, aux, pool, size, ashift));
	child = kmem_alloc(r * sizeof (nvlist_t *), KM_SLEEP);

	for (c = 0; c < r; c++)
		child[c] = make_vdev_file(path, aux, pool, size, ashift);

	raid = fnvlist_alloc();
	fnvlist_add_string(raid, ZPOOL_CONFIG_TYPE,
	    ztest_opts.zo_raid_type);
	fnvlist_add_uint64(raid, ZPOOL_CONFIG_NPARITY,
	    ztest_opts.zo_raid_parity);
	fnvlist_add_nvlist_array(raid, ZPOOL_CONFIG_CHILDREN,
	    (const nvlist_t **)child, r);

	if (strcmp(ztest_opts.zo_raid_type, VDEV_TYPE_DRAID) == 0) {
		uint64_t ndata = ztest_opts.zo_draid_data;
		uint64_t nparity = ztest_opts.zo_raid_parity;
		uint64_t nspares = ztest_opts.zo_draid_spares;
		uint64_t children = ztest_opts.zo_raid_children;
		uint64_t ngroups = 1;

		/*
		 * Calculate the minimum number of groups required to fill a
		 * slice. This is the LCM of the stripe width (data + parity)
		 * and the number of data drives (children - spares).
		 */
		while (ngroups * (ndata + nparity) % (children - nspares) != 0)
			ngroups++;

		/* Store the basic dRAID configuration. */
		fnvlist_add_uint64(raid, ZPOOL_CONFIG_DRAID_NDATA, ndata);
		fnvlist_add_uint64(raid, ZPOOL_CONFIG_DRAID_NSPARES, nspares);
		fnvlist_add_uint64(raid, ZPOOL_CONFIG_DRAID_NGROUPS, ngroups);
	} else if (strcmp(ztest_opts.zo_raid_type, VDEV_TYPE_ANYMIRROR) == 0) {
		fnvlist_add_uint8(raid, ZPOOL_CONFIG_ANYRAID_PARITY_TYPE,
		    VAP_MIRROR);
	}

	for (c = 0; c < r; c++)
		fnvlist_free(child[c]);

	kmem_free(child, r * sizeof (nvlist_t *));

	return (raid);
}

static nvlist_t *
make_vdev_mirror(const char *path, const char *aux, const char *pool,
    size_t size, uint64_t ashift, int r, int m)
{
	nvlist_t *mirror, **child;
	int c;

	if (m < 1)
		return (make_vdev_raid(path, aux, pool, size, ashift, r));

	child = kmem_alloc(m * sizeof (nvlist_t *), KM_SLEEP);

	for (c = 0; c < m; c++)
		child[c] = make_vdev_raid(path, aux, pool, size, ashift, r);

	mirror = fnvlist_alloc();
	fnvlist_add_string(mirror, ZPOOL_CONFIG_TYPE, VDEV_TYPE_MIRROR);
	fnvlist_add_nvlist_array(mirror, ZPOOL_CONFIG_CHILDREN,
	    (const nvlist_t **)child, m);

	for (c = 0; c < m; c++)
		fnvlist_free(child[c]);

	kmem_free(child, m * sizeof (nvlist_t *));

	return (mirror);
}

static nvlist_t *
make_vdev_root(const char *path, const char *aux, const char *pool, size_t size,
    uint64_t ashift, const char *class, int r, int m, int t)
{
	nvlist_t *root, **child;
	int c;
	boolean_t log;

	ASSERT3S(t, >, 0);

	log = (class != NULL && strcmp(class, "log") == 0);

	child = kmem_alloc(t * sizeof (nvlist_t *), KM_SLEEP);

	for (c = 0; c < t; c++) {
		child[c] = make_vdev_mirror(path, aux, pool, size, ashift,
		    r, m);
		fnvlist_add_uint64(child[c], ZPOOL_CONFIG_IS_LOG, log);

		if (class != NULL && class[0] != '\0') {
			ASSERT(m > 1 || log);   /* expecting a mirror */
			fnvlist_add_string(child[c],
			    ZPOOL_CONFIG_ALLOCATION_BIAS, class);
		}
	}

	root = fnvlist_alloc();
	fnvlist_add_string(root, ZPOOL_CONFIG_TYPE, VDEV_TYPE_ROOT);
	fnvlist_add_nvlist_array(root, aux ? aux : ZPOOL_CONFIG_CHILDREN,
	    (const nvlist_t **)child, t);

	for (c = 0; c < t; c++)
		fnvlist_free(child[c]);

	kmem_free(child, t * sizeof (nvlist_t *));

	return (root);
}

/*
 * Find a random spa version. Returns back a random spa version in the
 * range [initial_version, SPA_VERSION_FEATURES].
 */
static uint64_t
ztest_random_spa_version(uint64_t initial_version)
{
	uint64_t version = initial_version;

	if (version <= SPA_VERSION_BEFORE_FEATURES) {
		version = version +
		    ztest_random(SPA_VERSION_BEFORE_FEATURES - version + 1);
	}

	if (version > SPA_VERSION_BEFORE_FEATURES)
		version = SPA_VERSION_FEATURES;

	ASSERT(SPA_VERSION_IS_SUPPORTED(version));
	return (version);
}

static int
ztest_random_blocksize(void)
{
	ASSERT3U(ztest_spa->spa_max_ashift, !=, 0);

	/*
	 * Choose a block size >= the ashift.
	 * If the SPA supports new MAXBLOCKSIZE, test up to 1MB blocks.
	 */
	int maxbs = SPA_OLD_MAXBLOCKSHIFT;
	if (spa_maxblocksize(ztest_spa) == SPA_MAXBLOCKSIZE)
		maxbs = 20;
	uint64_t block_shift =
	    ztest_random(maxbs - ztest_spa->spa_max_ashift + 1);
	return (1 << (SPA_MINBLOCKSHIFT + block_shift));
}

static int
ztest_random_dnodesize(void)
{
	int slots;
	int max_slots = spa_maxdnodesize(ztest_spa) >> DNODE_SHIFT;

	if (max_slots == DNODE_MIN_SLOTS)
		return (DNODE_MIN_SIZE);

	/*
	 * Weight the random distribution more heavily toward smaller
	 * dnode sizes since that is more likely to reflect real-world
	 * usage.
	 */
	ASSERT3U(max_slots, >, 4);
	switch (ztest_random(10)) {
	case 0:
		slots = 5 + ztest_random(max_slots - 4);
		break;
	case 1 ... 4:
		slots = 2 + ztest_random(3);
		break;
	default:
		slots = 1;
		break;
	}

	return (slots << DNODE_SHIFT);
}

static int
ztest_random_ibshift(void)
{
	return (DN_MIN_INDBLKSHIFT +
	    ztest_random(DN_MAX_INDBLKSHIFT - DN_MIN_INDBLKSHIFT + 1));
}

static uint64_t
ztest_random_vdev_top(spa_t *spa, boolean_t log_ok)
{
	uint64_t top;
	vdev_t *rvd = spa->spa_root_vdev;
	vdev_t *tvd;

	ASSERT3U(spa_config_held(spa, SCL_ALL, RW_READER), !=, 0);

	do {
		top = ztest_random(rvd->vdev_children);
		tvd = rvd->vdev_child[top];
	} while (!vdev_is_concrete(tvd) || (tvd->vdev_islog && !log_ok) ||
	    tvd->vdev_mg == NULL || tvd->vdev_mg->mg_class == NULL);

	return (top);
}

static uint64_t
ztest_random_dsl_prop(zfs_prop_t prop)
{
	uint64_t value;

	do {
		value = zfs_prop_random_value(prop, ztest_random(-1ULL));
	} while (prop == ZFS_PROP_CHECKSUM && value == ZIO_CHECKSUM_OFF);

	return (value);
}

static int
ztest_dsl_prop_set_uint64(char *osname, zfs_prop_t prop, uint64_t value,
    boolean_t inherit)
{
	const char *propname = zfs_prop_to_name(prop);
	const char *valname;
	char *setpoint;
	uint64_t curval;
	int error;

	error = dsl_prop_set_int(osname, propname,
	    (inherit ? ZPROP_SRC_NONE : ZPROP_SRC_LOCAL), value);

	if (error == ENOSPC) {
		ztest_record_enospc(FTAG);
		return (error);
	}
	ASSERT0(error);

	setpoint = kmem_alloc(MAXPATHLEN, KM_SLEEP);
	VERIFY0(dsl_prop_get_integer(osname, propname, &curval, setpoint));

	if (ztest_opts.zo_verbose >= 6) {
		int err;

		err = zfs_prop_index_to_string(prop, curval, &valname);
		if (err)
			(void) printf("%s %s = %llu at '%s'\n", osname,
			    propname, (unsigned long long)curval, setpoint);
		else
			(void) printf("%s %s = %s at '%s'\n",
			    osname, propname, valname, setpoint);
	}
	kmem_free(setpoint, MAXPATHLEN);

	return (error);
}

static int
ztest_spa_prop_set_uint64(zpool_prop_t prop, uint64_t value)
{
	spa_t *spa = ztest_spa;
	nvlist_t *props = NULL;
	int error;

	props = fnvlist_alloc();
	fnvlist_add_uint64(props, zpool_prop_to_name(prop), value);

	error = spa_prop_set(spa, props);

	fnvlist_free(props);

	if (error == ENOSPC) {
		ztest_record_enospc(FTAG);
		return (error);
	}
	ASSERT0(error);

	return (error);
}

static int
ztest_dmu_objset_own(const char *name, dmu_objset_type_t type,
    boolean_t readonly, boolean_t decrypt, const void *tag, objset_t **osp)
{
	int err;
	char *cp = NULL;
	char ddname[ZFS_MAX_DATASET_NAME_LEN];

	strlcpy(ddname, name, sizeof (ddname));
	cp = strchr(ddname, '@');
	if (cp != NULL)
		*cp = '\0';

	err = dmu_objset_own(name, type, readonly, decrypt, tag, osp);
	while (decrypt && err == EACCES) {
		dsl_crypto_params_t *dcp;
		nvlist_t *crypto_args = fnvlist_alloc();

		fnvlist_add_uint8_array(crypto_args, "wkeydata",
		    (uint8_t *)ztest_wkeydata, WRAPPING_KEY_LEN);
		VERIFY0(dsl_crypto_params_create_nvlist(DCP_CMD_NONE, NULL,
		    crypto_args, &dcp));
		err = spa_keystore_load_wkey(ddname, dcp, B_FALSE);
		/*
		 * Note: if there was an error loading, the wkey was not
		 * consumed, and needs to be freed.
		 */
		dsl_crypto_params_free(dcp, (err != 0));
		fnvlist_free(crypto_args);

		if (err == EINVAL) {
			/*
			 * We couldn't load a key for this dataset so try
			 * the parent. This loop will eventually hit the
			 * encryption root since ztest only makes clones
			 * as children of their origin datasets.
			 */
			cp = strrchr(ddname, '/');
			if (cp == NULL)
				return (err);

			*cp = '\0';
			err = EACCES;
			continue;
		} else if (err != 0) {
			break;
		}

		err = dmu_objset_own(name, type, readonly, decrypt, tag, osp);
		break;
	}

	return (err);
}

static void
ztest_rll_init(rll_t *rll)
{
	rll->rll_writer = NULL;
	rll->rll_readers = 0;
	mutex_init(&rll->rll_lock, NULL, MUTEX_DEFAULT, NULL);
	cv_init(&rll->rll_cv, NULL, CV_DEFAULT, NULL);
}

static void
ztest_rll_destroy(rll_t *rll)
{
	ASSERT0P(rll->rll_writer);
	ASSERT0(rll->rll_readers);
	mutex_destroy(&rll->rll_lock);
	cv_destroy(&rll->rll_cv);
}

static void
ztest_rll_lock(rll_t *rll, rl_type_t type)
{
	mutex_enter(&rll->rll_lock);

	if (type == ZTRL_READER) {
		while (rll->rll_writer != NULL)
			(void) cv_wait(&rll->rll_cv, &rll->rll_lock);
		rll->rll_readers++;
	} else {
		while (rll->rll_writer != NULL || rll->rll_readers)
			(void) cv_wait(&rll->rll_cv, &rll->rll_lock);
		rll->rll_writer = curthread;
	}

	mutex_exit(&rll->rll_lock);
}

static void
ztest_rll_unlock(rll_t *rll)
{
	mutex_enter(&rll->rll_lock);

	if (rll->rll_writer) {
		ASSERT0(rll->rll_readers);
		rll->rll_writer = NULL;
	} else {
		ASSERT3S(rll->rll_readers, >, 0);
		ASSERT0P(rll->rll_writer);
		rll->rll_readers--;
	}

	if (rll->rll_writer == NULL && rll->rll_readers == 0)
		cv_broadcast(&rll->rll_cv);

	mutex_exit(&rll->rll_lock);
}

static void
ztest_object_lock(ztest_ds_t *zd, uint64_t object, rl_type_t type)
{
	rll_t *rll = &zd->zd_object_lock[object & (ZTEST_OBJECT_LOCKS - 1)];

	ztest_rll_lock(rll, type);
}

static void
ztest_object_unlock(ztest_ds_t *zd, uint64_t object)
{
	rll_t *rll = &zd->zd_object_lock[object & (ZTEST_OBJECT_LOCKS - 1)];

	ztest_rll_unlock(rll);
}

static rl_t *
ztest_range_lock(ztest_ds_t *zd, uint64_t object, uint64_t offset,
    uint64_t size, rl_type_t type)
{
	uint64_t hash = object ^ (offset % (ZTEST_RANGE_LOCKS + 1));
	rll_t *rll = &zd->zd_range_lock[hash & (ZTEST_RANGE_LOCKS - 1)];
	rl_t *rl;

	rl = kmem_alloc(sizeof (*rl), KM_SLEEP);
	rl->rl_object = object;
	rl->rl_offset = offset;
	rl->rl_size = size;
	rl->rl_lock = rll;

	ztest_rll_lock(rll, type);

	return (rl);
}

static void
ztest_range_unlock(rl_t *rl)
{
	rll_t *rll = rl->rl_lock;

	ztest_rll_unlock(rll);

	kmem_free(rl, sizeof (*rl));
}

static void
ztest_zd_init(ztest_ds_t *zd, ztest_shared_ds_t *szd, objset_t *os)
{
	zd->zd_os = os;
	zd->zd_zilog = dmu_objset_zil(os);
	zd->zd_shared = szd;
	dmu_objset_name(os, zd->zd_name);
	int l;

	if (zd->zd_shared != NULL)
		zd->zd_shared->zd_seq = 0;

	VERIFY0(pthread_rwlock_init(&zd->zd_zilog_lock, NULL));
	mutex_init(&zd->zd_dirobj_lock, NULL, MUTEX_DEFAULT, NULL);

	for (l = 0; l < ZTEST_OBJECT_LOCKS; l++)
		ztest_rll_init(&zd->zd_object_lock[l]);

	for (l = 0; l < ZTEST_RANGE_LOCKS; l++)
		ztest_rll_init(&zd->zd_range_lock[l]);
}

static void
ztest_zd_fini(ztest_ds_t *zd)
{
	int l;

	mutex_destroy(&zd->zd_dirobj_lock);
	(void) pthread_rwlock_destroy(&zd->zd_zilog_lock);

	for (l = 0; l < ZTEST_OBJECT_LOCKS; l++)
		ztest_rll_destroy(&zd->zd_object_lock[l]);

	for (l = 0; l < ZTEST_RANGE_LOCKS; l++)
		ztest_rll_destroy(&zd->zd_range_lock[l]);
}

#define	DMU_TX_MIGHTWAIT	\
	(ztest_random(10) == 0 ? DMU_TX_NOWAIT : DMU_TX_WAIT)

static uint64_t
ztest_tx_assign(dmu_tx_t *tx, dmu_tx_flag_t txg_how, const char *tag)
{
	uint64_t txg;
	int error;

	/*
	 * Attempt to assign tx to some transaction group.
	 */
	error = dmu_tx_assign(tx, txg_how);
	if (error) {
		if (error == ERESTART) {
			ASSERT3U(txg_how, ==, DMU_TX_NOWAIT);
			dmu_tx_wait(tx);
		} else if (error == ENOSPC) {
			ztest_record_enospc(tag);
		} else {
			ASSERT(error == EDQUOT || error == EIO);
		}
		dmu_tx_abort(tx);
		return (0);
	}
	txg = dmu_tx_get_txg(tx);
	ASSERT3U(txg, !=, 0);
	return (txg);
}

static void
ztest_bt_generate(ztest_block_tag_t *bt, objset_t *os, uint64_t object,
    uint64_t dnodesize, uint64_t offset, uint64_t gen, uint64_t txg,
    uint64_t crtxg)
{
	bt->bt_magic = BT_MAGIC;
	bt->bt_objset = dmu_objset_id(os);
	bt->bt_object = object;
	bt->bt_dnodesize = dnodesize;
	bt->bt_offset = offset;
	bt->bt_gen = gen;
	bt->bt_txg = txg;
	bt->bt_crtxg = crtxg;
}

static void
ztest_bt_verify(ztest_block_tag_t *bt, objset_t *os, uint64_t object,
    uint64_t dnodesize, uint64_t offset, uint64_t gen, uint64_t txg,
    uint64_t crtxg)
{
	ASSERT3U(bt->bt_magic, ==, BT_MAGIC);
	ASSERT3U(bt->bt_objset, ==, dmu_objset_id(os));
	ASSERT3U(bt->bt_object, ==, object);
	ASSERT3U(bt->bt_dnodesize, ==, dnodesize);
	ASSERT3U(bt->bt_offset, ==, offset);
	ASSERT3U(bt->bt_gen, <=, gen);
	ASSERT3U(bt->bt_txg, <=, txg);
	ASSERT3U(bt->bt_crtxg, ==, crtxg);
}

static ztest_block_tag_t *
ztest_bt_bonus(dmu_buf_t *db)
{
	dmu_object_info_t doi;
	ztest_block_tag_t *bt;

	dmu_object_info_from_db(db, &doi);
	ASSERT3U(doi.doi_bonus_size, <=, db->db_size);
	ASSERT3U(doi.doi_bonus_size, >=, sizeof (*bt));
	bt = (void *)((char *)db->db_data + doi.doi_bonus_size - sizeof (*bt));

	return (bt);
}

/*
 * Generate a token to fill up unused bonus buffer space.  Try to make
 * it unique to the object, generation, and offset to verify that data
 * is not getting overwritten by data from other dnodes.
 */
#define	ZTEST_BONUS_FILL_TOKEN(obj, ds, gen, offset) \
	(((ds) << 48) | ((gen) << 32) | ((obj) << 8) | (offset))

/*
 * Fill up the unused bonus buffer region before the block tag with a
 * verifiable pattern. Filling the whole bonus area with non-zero data
 * helps ensure that all dnode traversal code properly skips the
 * interior regions of large dnodes.
 */
static void
ztest_fill_unused_bonus(dmu_buf_t *db, void *end, uint64_t obj,
    objset_t *os, uint64_t gen)
{
	uint64_t *bonusp;

	ASSERT(IS_P2ALIGNED((char *)end - (char *)db->db_data, 8));

	for (bonusp = db->db_data; bonusp < (uint64_t *)end; bonusp++) {
		uint64_t token = ZTEST_BONUS_FILL_TOKEN(obj, dmu_objset_id(os),
		    gen, bonusp - (uint64_t *)db->db_data);
		*bonusp = token;
	}
}

/*
 * Verify that the unused area of a bonus buffer is filled with the
 * expected tokens.
 */
static void
ztest_verify_unused_bonus(dmu_buf_t *db, void *end, uint64_t obj,
    objset_t *os, uint64_t gen)
{
	uint64_t *bonusp;

	for (bonusp = db->db_data; bonusp < (uint64_t *)end; bonusp++) {
		uint64_t token = ZTEST_BONUS_FILL_TOKEN(obj, dmu_objset_id(os),
		    gen, bonusp - (uint64_t *)db->db_data);
		VERIFY3U(*bonusp, ==, token);
	}
}

/*
 * ZIL logging ops
 */

#define	lrz_type	lr_mode
#define	lrz_blocksize	lr_uid
#define	lrz_ibshift	lr_gid
#define	lrz_bonustype	lr_rdev
#define	lrz_dnodesize	lr_crtime[1]

static void
ztest_log_create(ztest_ds_t *zd, dmu_tx_t *tx, lr_create_t *lr)
{
	char *name = (char *)&lr->lr_data[0];		/* name follows lr */
	size_t namesize = strlen(name) + 1;
	itx_t *itx;

	if (zil_replaying(zd->zd_zilog, tx))
		return;

	itx = zil_itx_create(TX_CREATE, sizeof (*lr) + namesize);
	memcpy(&itx->itx_lr + 1, &lr->lr_create.lr_common + 1,
	    sizeof (*lr) + namesize - sizeof (lr_t));

	zil_itx_assign(zd->zd_zilog, itx, tx);
}

static void
ztest_log_remove(ztest_ds_t *zd, dmu_tx_t *tx, lr_remove_t *lr, uint64_t object)
{
	char *name = (char *)&lr->lr_data[0];		/* name follows lr */
	size_t namesize = strlen(name) + 1;
	itx_t *itx;

	if (zil_replaying(zd->zd_zilog, tx))
		return;

	itx = zil_itx_create(TX_REMOVE, sizeof (*lr) + namesize);
	memcpy(&itx->itx_lr + 1, &lr->lr_common + 1,
	    sizeof (*lr) + namesize - sizeof (lr_t));

	itx->itx_oid = object;
	zil_itx_assign(zd->zd_zilog, itx, tx);
}

static void
ztest_log_write(ztest_ds_t *zd, dmu_tx_t *tx, lr_write_t *lr)
{
	itx_t *itx;
	itx_wr_state_t write_state = ztest_random(WR_NUM_STATES);

	if (zil_replaying(zd->zd_zilog, tx))
		return;

	if (lr->lr_length > zil_max_log_data(zd->zd_zilog, sizeof (lr_write_t)))
		write_state = WR_INDIRECT;

	itx = zil_itx_create(TX_WRITE,
	    sizeof (*lr) + (write_state == WR_COPIED ? lr->lr_length : 0));

	if (write_state == WR_COPIED &&
	    dmu_read(zd->zd_os, lr->lr_foid, lr->lr_offset, lr->lr_length,
	    ((lr_write_t *)&itx->itx_lr) + 1, DMU_READ_NO_PREFETCH |
	    DMU_KEEP_CACHING) != 0) {
		zil_itx_destroy(itx, 0);
		itx = zil_itx_create(TX_WRITE, sizeof (*lr));
		write_state = WR_NEED_COPY;
	}
	itx->itx_private = zd;
	itx->itx_wr_state = write_state;
	itx->itx_sync = (ztest_random(8) == 0);

	memcpy(&itx->itx_lr + 1, &lr->lr_common + 1,
	    sizeof (*lr) - sizeof (lr_t));

	zil_itx_assign(zd->zd_zilog, itx, tx);
}

static void
ztest_log_truncate(ztest_ds_t *zd, dmu_tx_t *tx, lr_truncate_t *lr)
{
	itx_t *itx;

	if (zil_replaying(zd->zd_zilog, tx))
		return;

	itx = zil_itx_create(TX_TRUNCATE, sizeof (*lr));
	memcpy(&itx->itx_lr + 1, &lr->lr_common + 1,
	    sizeof (*lr) - sizeof (lr_t));

	itx->itx_sync = B_FALSE;
	zil_itx_assign(zd->zd_zilog, itx, tx);
}

static void
ztest_log_setattr(ztest_ds_t *zd, dmu_tx_t *tx, lr_setattr_t *lr)
{
	itx_t *itx;

	if (zil_replaying(zd->zd_zilog, tx))
		return;

	itx = zil_itx_create(TX_SETATTR, sizeof (*lr));
	memcpy(&itx->itx_lr + 1, &lr->lr_common + 1,
	    sizeof (*lr) - sizeof (lr_t));

	itx->itx_sync = B_FALSE;
	zil_itx_assign(zd->zd_zilog, itx, tx);
}

/*
 * ZIL replay ops
 */
static int
ztest_replay_create(void *arg1, void *arg2, boolean_t byteswap)
{
	ztest_ds_t *zd = arg1;
	lr_create_t *lrc = arg2;
	_lr_create_t *lr = &lrc->lr_create;
	char *name = (char *)&lrc->lr_data[0];		/* name follows lr */
	objset_t *os = zd->zd_os;
	ztest_block_tag_t *bbt;
	dmu_buf_t *db;
	dmu_tx_t *tx;
	uint64_t txg;
	int error = 0;
	int bonuslen;

	if (byteswap)
		byteswap_uint64_array(lr, sizeof (*lr));

	ASSERT3U(lr->lr_doid, ==, ZTEST_DIROBJ);
	ASSERT3S(name[0], !=, '\0');

	tx = dmu_tx_create(os);

	dmu_tx_hold_zap(tx, lr->lr_doid, B_TRUE, name);

	if (lr->lrz_type == DMU_OT_ZAP_OTHER) {
		dmu_tx_hold_zap(tx, DMU_NEW_OBJECT, B_TRUE, NULL);
	} else {
		dmu_tx_hold_bonus(tx, DMU_NEW_OBJECT);
	}

	txg = ztest_tx_assign(tx, DMU_TX_WAIT, FTAG);
	if (txg == 0)
		return (ENOSPC);

	ASSERT3U(dmu_objset_zil(os)->zl_replay, ==, !!lr->lr_foid);
	bonuslen = DN_BONUS_SIZE(lr->lrz_dnodesize);

	if (lr->lrz_type == DMU_OT_ZAP_OTHER) {
		if (lr->lr_foid == 0) {
			lr->lr_foid = zap_create_dnsize(os,
			    lr->lrz_type, lr->lrz_bonustype,
			    bonuslen, lr->lrz_dnodesize, tx);
		} else {
			error = zap_create_claim_dnsize(os, lr->lr_foid,
			    lr->lrz_type, lr->lrz_bonustype,
			    bonuslen, lr->lrz_dnodesize, tx);
		}
	} else {
		if (lr->lr_foid == 0) {
			lr->lr_foid = dmu_object_alloc_dnsize(os,
			    lr->lrz_type, 0, lr->lrz_bonustype,
			    bonuslen, lr->lrz_dnodesize, tx);
		} else {
			error = dmu_object_claim_dnsize(os, lr->lr_foid,
			    lr->lrz_type, 0, lr->lrz_bonustype,
			    bonuslen, lr->lrz_dnodesize, tx);
		}
	}

	if (error) {
		ASSERT3U(error, ==, EEXIST);
		ASSERT(zd->zd_zilog->zl_replay);
		dmu_tx_commit(tx);
		return (error);
	}

	ASSERT3U(lr->lr_foid, !=, 0);

	if (lr->lrz_type != DMU_OT_ZAP_OTHER)
		VERIFY0(dmu_object_set_blocksize(os, lr->lr_foid,
		    lr->lrz_blocksize, lr->lrz_ibshift, tx));

	VERIFY0(dmu_bonus_hold(os, lr->lr_foid, FTAG, &db));
	bbt = ztest_bt_bonus(db);
	dmu_buf_will_dirty(db, tx);
	ztest_bt_generate(bbt, os, lr->lr_foid, lr->lrz_dnodesize, -1ULL,
	    lr->lr_gen, txg, txg);
	ztest_fill_unused_bonus(db, bbt, lr->lr_foid, os, lr->lr_gen);
	dmu_buf_rele(db, FTAG);

	VERIFY0(zap_add(os, lr->lr_doid, name, sizeof (uint64_t), 1,
	    &lr->lr_foid, tx));

	(void) ztest_log_create(zd, tx, lrc);

	dmu_tx_commit(tx);

	return (0);
}

static int
ztest_replay_remove(void *arg1, void *arg2, boolean_t byteswap)
{
	ztest_ds_t *zd = arg1;
	lr_remove_t *lr = arg2;
	char *name = (char *)&lr->lr_data[0];		/* name follows lr */
	objset_t *os = zd->zd_os;
	dmu_object_info_t doi;
	dmu_tx_t *tx;
	uint64_t object, txg;

	if (byteswap)
		byteswap_uint64_array(lr, sizeof (*lr));

	ASSERT3U(lr->lr_doid, ==, ZTEST_DIROBJ);
	ASSERT3S(name[0], !=, '\0');

	VERIFY0(
	    zap_lookup(os, lr->lr_doid, name, sizeof (object), 1, &object));
	ASSERT3U(object, !=, 0);

	ztest_object_lock(zd, object, ZTRL_WRITER);

	VERIFY0(dmu_object_info(os, object, &doi));

	tx = dmu_tx_create(os);

	dmu_tx_hold_zap(tx, lr->lr_doid, B_FALSE, name);
	dmu_tx_hold_free(tx, object, 0, DMU_OBJECT_END);

	txg = ztest_tx_assign(tx, DMU_TX_WAIT, FTAG);
	if (txg == 0) {
		ztest_object_unlock(zd, object);
		return (ENOSPC);
	}

	if (doi.doi_type == DMU_OT_ZAP_OTHER) {
		VERIFY0(zap_destroy(os, object, tx));
	} else {
		VERIFY0(dmu_object_free(os, object, tx));
	}

	VERIFY0(zap_remove(os, lr->lr_doid, name, tx));

	(void) ztest_log_remove(zd, tx, lr, object);

	dmu_tx_commit(tx);

	ztest_object_unlock(zd, object);

	return (0);
}

static int
ztest_replay_write(void *arg1, void *arg2, boolean_t byteswap)
{
	ztest_ds_t *zd = arg1;
	lr_write_t *lr = arg2;
	objset_t *os = zd->zd_os;
	uint8_t *data = &lr->lr_data[0];		/* data follows lr */
	uint64_t offset, length;
	ztest_block_tag_t *bt = (ztest_block_tag_t *)data;
	ztest_block_tag_t *bbt;
	uint64_t gen, txg, lrtxg, crtxg;
	dmu_object_info_t doi;
	dmu_tx_t *tx;
	dmu_buf_t *db;
	arc_buf_t *abuf = NULL;
	rl_t *rl;

	if (byteswap)
		byteswap_uint64_array(lr, sizeof (*lr));

	offset = lr->lr_offset;
	length = lr->lr_length;

	/* If it's a dmu_sync() block, write the whole block */
	if (lr->lr_common.lrc_reclen == sizeof (lr_write_t)) {
		uint64_t blocksize = BP_GET_LSIZE(&lr->lr_blkptr);
		if (length < blocksize) {
			offset -= offset % blocksize;
			length = blocksize;
		}
	}

	if (bt->bt_magic == BSWAP_64(BT_MAGIC))
		byteswap_uint64_array(bt, sizeof (*bt));

	if (bt->bt_magic != BT_MAGIC)
		bt = NULL;

	ztest_object_lock(zd, lr->lr_foid, ZTRL_READER);
	rl = ztest_range_lock(zd, lr->lr_foid, offset, length, ZTRL_WRITER);

	VERIFY0(dmu_bonus_hold(os, lr->lr_foid, FTAG, &db));

	dmu_object_info_from_db(db, &doi);

	bbt = ztest_bt_bonus(db);
	ASSERT3U(bbt->bt_magic, ==, BT_MAGIC);
	gen = bbt->bt_gen;
	crtxg = bbt->bt_crtxg;
	lrtxg = lr->lr_common.lrc_txg;

	tx = dmu_tx_create(os);

	dmu_tx_hold_write(tx, lr->lr_foid, offset, length);

	if (ztest_random(8) == 0 && length == doi.doi_data_block_size &&
	    P2PHASE(offset, length) == 0)
		abuf = dmu_request_arcbuf(db, length);

	txg = ztest_tx_assign(tx, DMU_TX_WAIT, FTAG);
	if (txg == 0) {
		if (abuf != NULL)
			dmu_return_arcbuf(abuf);
		dmu_buf_rele(db, FTAG);
		ztest_range_unlock(rl);
		ztest_object_unlock(zd, lr->lr_foid);
		return (ENOSPC);
	}

	if (bt != NULL) {
		/*
		 * Usually, verify the old data before writing new data --
		 * but not always, because we also want to verify correct
		 * behavior when the data was not recently read into cache.
		 */
		ASSERT(doi.doi_data_block_size);
		ASSERT0(offset % doi.doi_data_block_size);
		if (ztest_random(4) != 0) {
			dmu_flags_t flags = ztest_random(2) ?
			    DMU_READ_PREFETCH : DMU_READ_NO_PREFETCH;

			/*
			 * We will randomly set when to do O_DIRECT on a read.
			 */
			if (ztest_random(4) == 0)
				flags |= DMU_DIRECTIO;

			ztest_block_tag_t rbt;

			VERIFY0(dmu_read(os, lr->lr_foid, offset,
			    sizeof (rbt), &rbt, flags));
			if (rbt.bt_magic == BT_MAGIC) {
				ztest_bt_verify(&rbt, os, lr->lr_foid, 0,
				    offset, gen, txg, crtxg);
			}
		}

		/*
		 * Writes can appear to be newer than the bonus buffer because
		 * the ztest_get_data() callback does a dmu_read() of the
		 * open-context data, which may be different than the data
		 * as it was when the write was generated.
		 */
		if (zd->zd_zilog->zl_replay) {
			ztest_bt_verify(bt, os, lr->lr_foid, 0, offset,
			    MAX(gen, bt->bt_gen), MAX(txg, lrtxg),
			    bt->bt_crtxg);
		}

		/*
		 * Set the bt's gen/txg to the bonus buffer's gen/txg
		 * so that all of the usual ASSERTs will work.
		 */
		ztest_bt_generate(bt, os, lr->lr_foid, 0, offset, gen, txg,
		    crtxg);
	}

	if (abuf == NULL) {
		dmu_write(os, lr->lr_foid, offset, length, data, tx,
		    DMU_READ_PREFETCH);
	} else {
		memcpy(abuf->b_data, data, length);
		VERIFY0(dmu_assign_arcbuf_by_dbuf(db, offset, abuf, tx, 0));
	}

	(void) ztest_log_write(zd, tx, lr);

	dmu_buf_rele(db, FTAG);

	dmu_tx_commit(tx);

	ztest_range_unlock(rl);
	ztest_object_unlock(zd, lr->lr_foid);

	return (0);
}

static int
ztest_replay_truncate(void *arg1, void *arg2, boolean_t byteswap)
{
	ztest_ds_t *zd = arg1;
	lr_truncate_t *lr = arg2;
	objset_t *os = zd->zd_os;
	dmu_tx_t *tx;
	uint64_t txg;
	rl_t *rl;

	if (byteswap)
		byteswap_uint64_array(lr, sizeof (*lr));

	ztest_object_lock(zd, lr->lr_foid, ZTRL_READER);
	rl = ztest_range_lock(zd, lr->lr_foid, lr->lr_offset, lr->lr_length,
	    ZTRL_WRITER);

	tx = dmu_tx_create(os);

	dmu_tx_hold_free(tx, lr->lr_foid, lr->lr_offset, lr->lr_length);

	txg = ztest_tx_assign(tx, DMU_TX_WAIT, FTAG);
	if (txg == 0) {
		ztest_range_unlock(rl);
		ztest_object_unlock(zd, lr->lr_foid);
		return (ENOSPC);
	}

	VERIFY0(dmu_free_range(os, lr->lr_foid, lr->lr_offset,
	    lr->lr_length, tx));

	(void) ztest_log_truncate(zd, tx, lr);

	dmu_tx_commit(tx);

	ztest_range_unlock(rl);
	ztest_object_unlock(zd, lr->lr_foid);

	return (0);
}

static int
ztest_replay_setattr(void *arg1, void *arg2, boolean_t byteswap)
{
	ztest_ds_t *zd = arg1;
	lr_setattr_t *lr = arg2;
	objset_t *os = zd->zd_os;
	dmu_tx_t *tx;
	dmu_buf_t *db;
	ztest_block_tag_t *bbt;
	uint64_t txg, lrtxg, crtxg, dnodesize;

	if (byteswap)
		byteswap_uint64_array(lr, sizeof (*lr));

	ztest_object_lock(zd, lr->lr_foid, ZTRL_WRITER);

	VERIFY0(dmu_bonus_hold(os, lr->lr_foid, FTAG, &db));

	tx = dmu_tx_create(os);
	dmu_tx_hold_bonus(tx, lr->lr_foid);

	txg = ztest_tx_assign(tx, DMU_TX_WAIT, FTAG);
	if (txg == 0) {
		dmu_buf_rele(db, FTAG);
		ztest_object_unlock(zd, lr->lr_foid);
		return (ENOSPC);
	}

	bbt = ztest_bt_bonus(db);
	ASSERT3U(bbt->bt_magic, ==, BT_MAGIC);
	crtxg = bbt->bt_crtxg;
	lrtxg = lr->lr_common.lrc_txg;
	dnodesize = bbt->bt_dnodesize;

	if (zd->zd_zilog->zl_replay) {
		ASSERT3U(lr->lr_size, !=, 0);
		ASSERT3U(lr->lr_mode, !=, 0);
		ASSERT3U(lrtxg, !=, 0);
	} else {
		/*
		 * Randomly change the size and increment the generation.
		 */
		lr->lr_size = (ztest_random(db->db_size / sizeof (*bbt)) + 1) *
		    sizeof (*bbt);
		lr->lr_mode = bbt->bt_gen + 1;
		ASSERT0(lrtxg);
	}

	/*
	 * Verify that the current bonus buffer is not newer than our txg.
	 */
	ztest_bt_verify(bbt, os, lr->lr_foid, dnodesize, -1ULL, lr->lr_mode,
	    MAX(txg, lrtxg), crtxg);

	dmu_buf_will_dirty(db, tx);

	ASSERT3U(lr->lr_size, >=, sizeof (*bbt));
	ASSERT3U(lr->lr_size, <=, db->db_size);
	VERIFY0(dmu_set_bonus(db, lr->lr_size, tx));
	bbt = ztest_bt_bonus(db);

	ztest_bt_generate(bbt, os, lr->lr_foid, dnodesize, -1ULL, lr->lr_mode,
	    txg, crtxg);
	ztest_fill_unused_bonus(db, bbt, lr->lr_foid, os, bbt->bt_gen);
	dmu_buf_rele(db, FTAG);

	(void) ztest_log_setattr(zd, tx, lr);

	dmu_tx_commit(tx);

	ztest_object_unlock(zd, lr->lr_foid);

	return (0);
}

static zil_replay_func_t *ztest_replay_vector[TX_MAX_TYPE] = {
	NULL,			/* 0 no such transaction type */
	ztest_replay_create,	/* TX_CREATE */
	NULL,			/* TX_MKDIR */
	NULL,			/* TX_MKXATTR */
	NULL,			/* TX_SYMLINK */
	ztest_replay_remove,	/* TX_REMOVE */
	NULL,			/* TX_RMDIR */
	NULL,			/* TX_LINK */
	NULL,			/* TX_RENAME */
	ztest_replay_write,	/* TX_WRITE */
	ztest_replay_truncate,	/* TX_TRUNCATE */
	ztest_replay_setattr,	/* TX_SETATTR */
	NULL,			/* TX_ACL */
	NULL,			/* TX_CREATE_ACL */
	NULL,			/* TX_CREATE_ATTR */
	NULL,			/* TX_CREATE_ACL_ATTR */
	NULL,			/* TX_MKDIR_ACL */
	NULL,			/* TX_MKDIR_ATTR */
	NULL,			/* TX_MKDIR_ACL_ATTR */
	NULL,			/* TX_WRITE2 */
	NULL,			/* TX_SETSAXATTR */
	NULL,			/* TX_RENAME_EXCHANGE */
	NULL,			/* TX_RENAME_WHITEOUT */
};

/*
 * ZIL get_data callbacks
 */

static void
ztest_get_done(zgd_t *zgd, int error)
{
	(void) error;
	ztest_ds_t *zd = zgd->zgd_private;
	uint64_t object = ((rl_t *)zgd->zgd_lr)->rl_object;

	if (zgd->zgd_db)
		dmu_buf_rele(zgd->zgd_db, zgd);

	ztest_range_unlock((rl_t *)zgd->zgd_lr);
	ztest_object_unlock(zd, object);

	kmem_free(zgd, sizeof (*zgd));
}

static int
ztest_get_data(void *arg, uint64_t arg2, lr_write_t *lr, char *buf,
    struct lwb *lwb, zio_t *zio)
{
	(void) arg2;
	ztest_ds_t *zd = arg;
	objset_t *os = zd->zd_os;
	uint64_t object = lr->lr_foid;
	uint64_t offset = lr->lr_offset;
	uint64_t size = lr->lr_length;
	uint64_t txg = lr->lr_common.lrc_txg;
	uint64_t crtxg;
	dmu_object_info_t doi;
	dmu_buf_t *db;
	zgd_t *zgd;
	int error;

	ASSERT3P(lwb, !=, NULL);
	ASSERT3U(size, !=, 0);

	ztest_object_lock(zd, object, ZTRL_READER);
	error = dmu_bonus_hold(os, object, FTAG, &db);
	if (error) {
		ztest_object_unlock(zd, object);
		return (error);
	}

	crtxg = ztest_bt_bonus(db)->bt_crtxg;

	if (crtxg == 0 || crtxg > txg) {
		dmu_buf_rele(db, FTAG);
		ztest_object_unlock(zd, object);
		return (ENOENT);
	}

	dmu_object_info_from_db(db, &doi);
	dmu_buf_rele(db, FTAG);
	db = NULL;

	zgd = kmem_zalloc(sizeof (*zgd), KM_SLEEP);
	zgd->zgd_lwb = lwb;
	zgd->zgd_private = zd;

	if (buf != NULL) {	/* immediate write */
		zgd->zgd_lr = (struct zfs_locked_range *)ztest_range_lock(zd,
		    object, offset, size, ZTRL_READER);

		error = dmu_read(os, object, offset, size, buf,
		    DMU_READ_NO_PREFETCH | DMU_KEEP_CACHING);
		ASSERT0(error);
	} else {
		ASSERT3P(zio, !=, NULL);
		size = doi.doi_data_block_size;
		if (ISP2(size)) {
			offset = P2ALIGN_TYPED(offset, size, uint64_t);
		} else {
			ASSERT3U(offset, <, size);
			offset = 0;
		}

		zgd->zgd_lr = (struct zfs_locked_range *)ztest_range_lock(zd,
		    object, offset, size, ZTRL_READER);

		error = dmu_buf_hold_noread(os, object, offset, zgd, &db);
		if (error == 0) {
			blkptr_t *bp = &lr->lr_blkptr;

			zgd->zgd_db = db;
			zgd->zgd_bp = bp;

			ASSERT3U(db->db_offset, ==, offset);
			ASSERT3U(db->db_size, ==, size);

			error = dmu_sync(zio, lr->lr_common.lrc_txg,
			    ztest_get_done, zgd);

			if (error == 0)
				return (0);
		}
	}

	ztest_get_done(zgd, error);

	return (error);
}

static void *
ztest_lr_alloc(size_t lrsize, char *name)
{
	char *lr;
	size_t namesize = name ? strlen(name) + 1 : 0;

	lr = kmem_zalloc(lrsize + namesize, KM_SLEEP);

	if (name)
		memcpy(lr + lrsize, name, namesize);

	return (lr);
}

static void
ztest_lr_free(void *lr, size_t lrsize, char *name)
{
	size_t namesize = name ? strlen(name) + 1 : 0;

	kmem_free(lr, lrsize + namesize);
}

/*
 * Lookup a bunch of objects.  Returns the number of objects not found.
 */
static int
ztest_lookup(ztest_ds_t *zd, ztest_od_t *od, int count)
{
	int missing = 0;
	int error;
	int i;

	ASSERT(MUTEX_HELD(&zd->zd_dirobj_lock));

	for (i = 0; i < count; i++, od++) {
		od->od_object = 0;
		error = zap_lookup(zd->zd_os, od->od_dir, od->od_name,
		    sizeof (uint64_t), 1, &od->od_object);
		if (error) {
			ASSERT3S(error, ==, ENOENT);
			ASSERT0(od->od_object);
			missing++;
		} else {
			dmu_buf_t *db;
			ztest_block_tag_t *bbt;
			dmu_object_info_t doi;

			ASSERT3U(od->od_object, !=, 0);
			ASSERT0(missing);	/* there should be no gaps */

			ztest_object_lock(zd, od->od_object, ZTRL_READER);
			VERIFY0(dmu_bonus_hold(zd->zd_os, od->od_object,
			    FTAG, &db));
			dmu_object_info_from_db(db, &doi);
			bbt = ztest_bt_bonus(db);
			ASSERT3U(bbt->bt_magic, ==, BT_MAGIC);
			od->od_type = doi.doi_type;
			od->od_blocksize = doi.doi_data_block_size;
			od->od_gen = bbt->bt_gen;
			dmu_buf_rele(db, FTAG);
			ztest_object_unlock(zd, od->od_object);
		}
	}

	return (missing);
}

static int
ztest_create(ztest_ds_t *zd, ztest_od_t *od, int count)
{
	int missing = 0;
	int i;

	ASSERT(MUTEX_HELD(&zd->zd_dirobj_lock));

	for (i = 0; i < count; i++, od++) {
		if (missing) {
			od->od_object = 0;
			missing++;
			continue;
		}

		lr_create_t *lrc = ztest_lr_alloc(sizeof (*lrc), od->od_name);
		_lr_create_t *lr = &lrc->lr_create;

		lr->lr_doid = od->od_dir;
		lr->lr_foid = 0;	/* 0 to allocate, > 0 to claim */
		lr->lrz_type = od->od_crtype;
		lr->lrz_blocksize = od->od_crblocksize;
		lr->lrz_ibshift = ztest_random_ibshift();
		lr->lrz_bonustype = DMU_OT_UINT64_OTHER;
		lr->lrz_dnodesize = od->od_crdnodesize;
		lr->lr_gen = od->od_crgen;
		lr->lr_crtime[0] = time(NULL);

		if (ztest_replay_create(zd, lr, B_FALSE) != 0) {
			ASSERT0(missing);
			od->od_object = 0;
			missing++;
		} else {
			od->od_object = lr->lr_foid;
			od->od_type = od->od_crtype;
			od->od_blocksize = od->od_crblocksize;
			od->od_gen = od->od_crgen;
			ASSERT3U(od->od_object, !=, 0);
		}

		ztest_lr_free(lr, sizeof (*lr), od->od_name);
	}

	return (missing);
}

static int
ztest_remove(ztest_ds_t *zd, ztest_od_t *od, int count)
{
	int missing = 0;
	int error;
	int i;

	ASSERT(MUTEX_HELD(&zd->zd_dirobj_lock));

	od += count - 1;

	for (i = count - 1; i >= 0; i--, od--) {
		if (missing) {
			missing++;
			continue;
		}

		/*
		 * No object was found.
		 */
		if (od->od_object == 0)
			continue;

		lr_remove_t *lr = ztest_lr_alloc(sizeof (*lr), od->od_name);

		lr->lr_doid = od->od_dir;

		if ((error = ztest_replay_remove(zd, lr, B_FALSE)) != 0) {
			ASSERT3U(error, ==, ENOSPC);
			missing++;
		} else {
			od->od_object = 0;
		}
		ztest_lr_free(lr, sizeof (*lr), od->od_name);
	}

	return (missing);
}

static int
ztest_write(ztest_ds_t *zd, uint64_t object, uint64_t offset, uint64_t size,
    const void *data)
{
	lr_write_t *lr;
	int error;

	lr = ztest_lr_alloc(sizeof (*lr) + size, NULL);

	lr->lr_foid = object;
	lr->lr_offset = offset;
	lr->lr_length = size;
	lr->lr_flags = 0;
	BP_ZERO(&lr->lr_blkptr);

	memcpy(&lr->lr_data[0], data, size);

	error = ztest_replay_write(zd, lr, B_FALSE);

	ztest_lr_free(lr, sizeof (*lr) + size, NULL);

	return (error);
}

static int
ztest_truncate(ztest_ds_t *zd, uint64_t object, uint64_t offset, uint64_t size)
{
	lr_truncate_t *lr;
	int error;

	lr = ztest_lr_alloc(sizeof (*lr), NULL);

	lr->lr_foid = object;
	lr->lr_offset = offset;
	lr->lr_length = size;

	error = ztest_replay_truncate(zd, lr, B_FALSE);

	ztest_lr_free(lr, sizeof (*lr), NULL);

	return (error);
}

static int
ztest_setattr(ztest_ds_t *zd, uint64_t object)
{
	lr_setattr_t *lr;
	int error;

	lr = ztest_lr_alloc(sizeof (*lr), NULL);

	lr->lr_foid = object;
	lr->lr_size = 0;
	lr->lr_mode = 0;

	error = ztest_replay_setattr(zd, lr, B_FALSE);

	ztest_lr_free(lr, sizeof (*lr), NULL);

	return (error);
}

static void
ztest_io(ztest_ds_t *zd, uint64_t object, uint64_t offset)
{
	int err;
	ztest_block_tag_t wbt;
	dmu_object_info_t doi;
	enum ztest_io_type io_type;
	uint64_t blocksize;
	void *data;
	dmu_flags_t dmu_read_flags = DMU_READ_NO_PREFETCH;

	/*
	 * We will randomly set when to do O_DIRECT on a read.
	 */
	if (ztest_random(4) == 0)
		dmu_read_flags |= DMU_DIRECTIO;

	VERIFY0(dmu_object_info(zd->zd_os, object, &doi));
	blocksize = doi.doi_data_block_size;
	data = kmem_alloc(blocksize, KM_SLEEP);

	/*
	 * Pick an i/o type at random, biased toward writing block tags.
	 */
	io_type = ztest_random(ZTEST_IO_TYPES);
	if (ztest_random(2) == 0)
		io_type = ZTEST_IO_WRITE_TAG;

	(void) pthread_rwlock_rdlock(&zd->zd_zilog_lock);

	switch (io_type) {

	case ZTEST_IO_WRITE_TAG:
		ztest_bt_generate(&wbt, zd->zd_os, object, doi.doi_dnodesize,
		    offset, 0, 0, 0);
		(void) ztest_write(zd, object, offset, sizeof (wbt), &wbt);
		break;

	case ZTEST_IO_WRITE_PATTERN:
		(void) memset(data, 'a' + (object + offset) % 5, blocksize);
		if (ztest_random(2) == 0) {
			/*
			 * Induce fletcher2 collisions to ensure that
			 * zio_ddt_collision() detects and resolves them
			 * when using fletcher2-verify for deduplication.
			 */
			((uint64_t *)data)[0] ^= 1ULL << 63;
			((uint64_t *)data)[4] ^= 1ULL << 63;
		}
		(void) ztest_write(zd, object, offset, blocksize, data);
		break;

	case ZTEST_IO_WRITE_ZEROES:
		memset(data, 0, blocksize);
		(void) ztest_write(zd, object, offset, blocksize, data);
		break;

	case ZTEST_IO_TRUNCATE:
		(void) ztest_truncate(zd, object, offset, blocksize);
		break;

	case ZTEST_IO_SETATTR:
		(void) ztest_setattr(zd, object);
		break;
	default:
		break;

	case ZTEST_IO_REWRITE:
		(void) pthread_rwlock_rdlock(&ztest_name_lock);
		err = ztest_dsl_prop_set_uint64(zd->zd_name,
		    ZFS_PROP_CHECKSUM, spa_dedup_checksum(ztest_spa),
		    B_FALSE);
		ASSERT(err == 0 || err == ENOSPC);
		err = ztest_dsl_prop_set_uint64(zd->zd_name,
		    ZFS_PROP_COMPRESSION,
		    ztest_random_dsl_prop(ZFS_PROP_COMPRESSION),
		    B_FALSE);
		ASSERT(err == 0 || err == ENOSPC);
		(void) pthread_rwlock_unlock(&ztest_name_lock);

		VERIFY0(dmu_read(zd->zd_os, object, offset, blocksize, data,
		    dmu_read_flags));

		(void) ztest_write(zd, object, offset, blocksize, data);
		break;
	}

	(void) pthread_rwlock_unlock(&zd->zd_zilog_lock);

	kmem_free(data, blocksize);
}

/*
 * Initialize an object description template.
 */
static void
ztest_od_init(ztest_od_t *od, uint64_t id, const char *tag, uint64_t index,
    dmu_object_type_t type, uint64_t blocksize, uint64_t dnodesize,
    uint64_t gen)
{
	od->od_dir = ZTEST_DIROBJ;
	od->od_object = 0;

	od->od_crtype = type;
	od->od_crblocksize = blocksize ? blocksize : ztest_random_blocksize();
	od->od_crdnodesize = dnodesize ? dnodesize : ztest_random_dnodesize();
	od->od_crgen = gen;

	od->od_type = DMU_OT_NONE;
	od->od_blocksize = 0;
	od->od_gen = 0;

	(void) snprintf(od->od_name, sizeof (od->od_name),
	    "%s(%"PRId64")[%"PRIu64"]",
	    tag, id, index);
}

/*
 * Lookup or create the objects for a test using the od template.
 * If the objects do not all exist, or if 'remove' is specified,
 * remove any existing objects and create new ones.  Otherwise,
 * use the existing objects.
 */
static int
ztest_object_init(ztest_ds_t *zd, ztest_od_t *od, size_t size, boolean_t remove)
{
	int count = size / sizeof (*od);
	int rv = 0;

	mutex_enter(&zd->zd_dirobj_lock);
	if ((ztest_lookup(zd, od, count) != 0 || remove) &&
	    (ztest_remove(zd, od, count) != 0 ||
	    ztest_create(zd, od, count) != 0))
		rv = -1;
	zd->zd_od = od;
	mutex_exit(&zd->zd_dirobj_lock);

	return (rv);
}

void
ztest_zil_commit(ztest_ds_t *zd, uint64_t id)
{
	(void) id;
	zilog_t *zilog = zd->zd_zilog;

	(void) pthread_rwlock_rdlock(&zd->zd_zilog_lock);

	VERIFY0(zil_commit(zilog, ztest_random(ZTEST_OBJECTS)));

	/*
	 * Remember the committed values in zd, which is in parent/child
	 * shared memory.  If we die, the next iteration of ztest_run()
	 * will verify that the log really does contain this record.
	 */
	mutex_enter(&zilog->zl_lock);
	ASSERT3P(zd->zd_shared, !=, NULL);
	ASSERT3U(zd->zd_shared->zd_seq, <=, zilog->zl_commit_lr_seq);
	zd->zd_shared->zd_seq = zilog->zl_commit_lr_seq;
	mutex_exit(&zilog->zl_lock);

	(void) pthread_rwlock_unlock(&zd->zd_zilog_lock);
}

/*
 * This function is designed to simulate the operations that occur during a
 * mount/unmount operation.  We hold the dataset across these operations in an
 * attempt to expose any implicit assumptions about ZIL management.
 */
void
ztest_zil_remount(ztest_ds_t *zd, uint64_t id)
{
	(void) id;
	objset_t *os = zd->zd_os;

	/*
	 * We hold the ztest_vdev_lock so we don't cause problems with
	 * other threads that wish to remove a log device, such as
	 * ztest_device_removal().
	 */
	mutex_enter(&ztest_vdev_lock);

	/*
	 * We grab the zd_dirobj_lock to ensure that no other thread is
	 * updating the zil (i.e. adding in-memory log records) and the
	 * zd_zilog_lock to block any I/O.
	 */
	mutex_enter(&zd->zd_dirobj_lock);
	(void) pthread_rwlock_wrlock(&zd->zd_zilog_lock);

	/* zfsvfs_teardown() */
	zil_close(zd->zd_zilog);

	/* zfsvfs_setup() */
	VERIFY3P(zil_open(os, ztest_get_data, NULL), ==, zd->zd_zilog);
	zil_replay(os, zd, ztest_replay_vector);

	(void) pthread_rwlock_unlock(&zd->zd_zilog_lock);
	mutex_exit(&zd->zd_dirobj_lock);
	mutex_exit(&ztest_vdev_lock);
}

/*
 * Verify that we can't destroy an active pool, create an existing pool,
 * or create a pool with a bad vdev spec.
 */
void
ztest_spa_create_destroy(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	ztest_shared_opts_t *zo = &ztest_opts;
	spa_t *spa;
	nvlist_t *nvroot;

	if (zo->zo_mmp_test)
		return;

	/*
	 * Attempt to create using a bad file.
	 */
	nvroot = make_vdev_root("/dev/bogus", NULL, NULL, 0, 0, NULL, 0, 0, 1);
	VERIFY3U(ENOENT, ==,
	    spa_create("ztest_bad_file", nvroot, NULL, NULL, NULL, NULL));
	fnvlist_free(nvroot);

	/*
	 * Attempt to create using a bad mirror.
	 */
	nvroot = make_vdev_root("/dev/bogus", NULL, NULL, 0, 0, NULL, 0, 2, 1);
	VERIFY3U(ENOENT, ==,
	    spa_create("ztest_bad_mirror", nvroot, NULL, NULL, NULL, NULL));
	fnvlist_free(nvroot);

	/*
	 * Attempt to create an existing pool.  It shouldn't matter
	 * what's in the nvroot; we should fail with EEXIST.
	 */
	(void) pthread_rwlock_rdlock(&ztest_name_lock);
	nvroot = make_vdev_root("/dev/bogus", NULL, NULL, 0, 0, NULL, 0, 0, 1);
	VERIFY3U(EEXIST, ==,
	    spa_create(zo->zo_pool, nvroot, NULL, NULL, NULL, NULL));
	fnvlist_free(nvroot);

	/*
	 * We open a reference to the spa and then we try to export it
	 * expecting one of the following errors:
	 *
	 * EBUSY
	 *	Because of the reference we just opened.
	 *
	 * ZFS_ERR_EXPORT_IN_PROGRESS
	 *	For the case that there is another ztest thread doing
	 *	an export concurrently.
	 */
	VERIFY0(spa_open(zo->zo_pool, &spa, FTAG));
	int error = spa_destroy(zo->zo_pool);
	if (error != EBUSY && error != ZFS_ERR_EXPORT_IN_PROGRESS) {
		fatal(B_FALSE, "spa_destroy(%s) returned unexpected value %d",
		    spa->spa_name, error);
	}
	spa_close(spa, FTAG);

	(void) pthread_rwlock_unlock(&ztest_name_lock);
}

static int
ztest_get_raidz_children(spa_t *spa)
{
	(void) spa;
	vdev_t *raidvd;

	ASSERT(MUTEX_HELD(&ztest_vdev_lock));

	if (ztest_opts.zo_raid_do_expand) {
		raidvd = ztest_spa->spa_root_vdev->vdev_child[0];

		ASSERT(raidvd->vdev_ops == &vdev_raidz_ops);

		return (raidvd->vdev_children);
	}

	return (ztest_opts.zo_raid_children);
}

void
ztest_spa_upgrade(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	spa_t *spa;
	uint64_t initial_version = SPA_VERSION_INITIAL;
	uint64_t raidz_children, version, newversion;
	nvlist_t *nvroot, *props;
	char *name;

	if (ztest_opts.zo_mmp_test)
		return;

	/* dRAID added after feature flags, skip upgrade test. */
	if (strcmp(ztest_opts.zo_raid_type, VDEV_TYPE_DRAID) == 0 ||
	    strcmp(ztest_opts.zo_raid_type, VDEV_TYPE_ANYMIRROR) == 0)
		return;

	mutex_enter(&ztest_vdev_lock);
	name = kmem_asprintf("%s_upgrade", ztest_opts.zo_pool);

	/*
	 * Clean up from previous runs.
	 */
	(void) spa_destroy(name);

	raidz_children = ztest_get_raidz_children(ztest_spa);

	nvroot = make_vdev_root(NULL, NULL, name, ztest_opts.zo_vdev_size, 0,
	    NULL, raidz_children, ztest_opts.zo_mirrors, 1);

	/*
	 * If we're configuring a RAIDZ device then make sure that the
	 * initial version is capable of supporting that feature.
	 */
	switch (ztest_opts.zo_raid_parity) {
	case 0:
	case 1:
		initial_version = SPA_VERSION_INITIAL;
		break;
	case 2:
		initial_version = SPA_VERSION_RAIDZ2;
		break;
	case 3:
		initial_version = SPA_VERSION_RAIDZ3;
		break;
	}

	/*
	 * Create a pool with a spa version that can be upgraded. Pick
	 * a value between initial_version and SPA_VERSION_BEFORE_FEATURES.
	 */
	do {
		version = ztest_random_spa_version(initial_version);
	} while (version > SPA_VERSION_BEFORE_FEATURES);

	props = fnvlist_alloc();
	fnvlist_add_uint64(props,
	    zpool_prop_to_name(ZPOOL_PROP_VERSION), version);
	VERIFY0(spa_create(name, nvroot, props, NULL, NULL, NULL));
	fnvlist_free(nvroot);
	fnvlist_free(props);

	VERIFY0(spa_open(name, &spa, FTAG));
	VERIFY3U(spa_version(spa), ==, version);
	newversion = ztest_random_spa_version(version + 1);

	if (ztest_opts.zo_verbose >= 4) {
		(void) printf("upgrading spa version from "
		    "%"PRIu64" to %"PRIu64"\n",
		    version, newversion);
	}

	spa_upgrade(spa, newversion);
	VERIFY3U(spa_version(spa), >, version);
	VERIFY3U(spa_version(spa), ==, fnvlist_lookup_uint64(spa->spa_config,
	    zpool_prop_to_name(ZPOOL_PROP_VERSION)));
	spa_close(spa, FTAG);

	kmem_strfree(name);
	mutex_exit(&ztest_vdev_lock);
}

static void
ztest_spa_checkpoint(spa_t *spa)
{
	ASSERT(MUTEX_HELD(&ztest_checkpoint_lock));

	int error = spa_checkpoint(spa->spa_name);

	switch (error) {
	case 0:
	case ZFS_ERR_DEVRM_IN_PROGRESS:
	case ZFS_ERR_DISCARDING_CHECKPOINT:
	case ZFS_ERR_CHECKPOINT_EXISTS:
	case ZFS_ERR_RAIDZ_EXPAND_IN_PROGRESS:
		break;
	case ENOSPC:
		ztest_record_enospc(FTAG);
		break;
	default:
		fatal(B_FALSE, "spa_checkpoint(%s) = %d", spa->spa_name, error);
	}
}

static void
ztest_spa_discard_checkpoint(spa_t *spa)
{
	ASSERT(MUTEX_HELD(&ztest_checkpoint_lock));

	int error = spa_checkpoint_discard(spa->spa_name);

	switch (error) {
	case 0:
	case ZFS_ERR_DISCARDING_CHECKPOINT:
	case ZFS_ERR_NO_CHECKPOINT:
		break;
	default:
		fatal(B_FALSE, "spa_discard_checkpoint(%s) = %d",
		    spa->spa_name, error);
	}

}

void
ztest_spa_checkpoint_create_discard(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	spa_t *spa = ztest_spa;

	mutex_enter(&ztest_checkpoint_lock);
	if (ztest_random(2) == 0) {
		ztest_spa_checkpoint(spa);
	} else {
		ztest_spa_discard_checkpoint(spa);
	}
	mutex_exit(&ztest_checkpoint_lock);
}


static vdev_t *
vdev_lookup_by_path(vdev_t *vd, const char *path)
{
	vdev_t *mvd;
	int c;

	if (vd->vdev_path != NULL && strcmp(path, vd->vdev_path) == 0)
		return (vd);

	for (c = 0; c < vd->vdev_children; c++)
		if ((mvd = vdev_lookup_by_path(vd->vdev_child[c], path)) !=
		    NULL)
			return (mvd);

	return (NULL);
}

static int
spa_num_top_vdevs(spa_t *spa)
{
	vdev_t *rvd = spa->spa_root_vdev;
	ASSERT3U(spa_config_held(spa, SCL_VDEV, RW_READER), ==, SCL_VDEV);
	return (rvd->vdev_children);
}

/*
 * Verify that vdev_add() works as expected.
 */
void
ztest_vdev_add_remove(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	ztest_shared_t *zs = ztest_shared;
	spa_t *spa = ztest_spa;
	uint64_t leaves;
	uint64_t guid;
	uint64_t raidz_children;

	nvlist_t *nvroot;
	int error;

	if (ztest_opts.zo_mmp_test)
		return;

	mutex_enter(&ztest_vdev_lock);
	raidz_children = ztest_get_raidz_children(spa);
	leaves = MAX(zs->zs_mirrors + zs->zs_splits, 1) * raidz_children;

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);

	ztest_shared->zs_vdev_next_leaf = spa_num_top_vdevs(spa) * leaves;

	/*
	 * If we have slogs then remove them 1/4 of the time.
	 */
	if (spa_has_slogs(spa) && ztest_random(4) == 0) {
		metaslab_group_t *mg;

		/*
		 * find the first real slog in log allocation class
		 */
		mg =  spa_log_class(spa)->mc_allocator[0].mca_rotor;
		while (!mg->mg_vd->vdev_islog)
			mg = mg->mg_next;

		guid = mg->mg_vd->vdev_guid;

		spa_config_exit(spa, SCL_VDEV, FTAG);

		/*
		 * We have to grab the zs_name_lock as writer to
		 * prevent a race between removing a slog (dmu_objset_find)
		 * and destroying a dataset. Removing the slog will
		 * grab a reference on the dataset which may cause
		 * dsl_destroy_head() to fail with EBUSY thus
		 * leaving the dataset in an inconsistent state.
		 */
		pthread_rwlock_wrlock(&ztest_name_lock);
		error = spa_vdev_remove(spa, guid, B_FALSE);
		pthread_rwlock_unlock(&ztest_name_lock);

		switch (error) {
		case 0:
		case EEXIST:	/* Generic zil_reset() error */
		case EBUSY:	/* Replay required */
		case EACCES:	/* Crypto key not loaded */
		case ZFS_ERR_CHECKPOINT_EXISTS:
		case ZFS_ERR_DISCARDING_CHECKPOINT:
			break;
		default:
			fatal(B_FALSE, "spa_vdev_remove() = %d", error);
		}
	} else {
		spa_config_exit(spa, SCL_VDEV, FTAG);

		/*
		 * Make 1/4 of the devices be log devices
		 */
		nvroot = make_vdev_root(NULL, NULL, NULL,
		    ztest_opts.zo_vdev_size, 0, (ztest_random(4) == 0) ?
		    "log" : NULL, raidz_children, zs->zs_mirrors,
		    1);

		error = spa_vdev_add(spa, nvroot, B_FALSE);
		fnvlist_free(nvroot);

		switch (error) {
		case 0:
			break;
		case ENOSPC:
			ztest_record_enospc("spa_vdev_add");
			break;
		default:
			fatal(B_FALSE, "spa_vdev_add() = %d", error);
		}
	}

	mutex_exit(&ztest_vdev_lock);
}

void
ztest_vdev_class_add(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	ztest_shared_t *zs = ztest_shared;
	spa_t *spa = ztest_spa;
	uint64_t leaves;
	nvlist_t *nvroot;
	uint64_t raidz_children;
	const char *class = (ztest_random(2) == 0) ?
	    VDEV_ALLOC_BIAS_SPECIAL : VDEV_ALLOC_BIAS_DEDUP;
	int error;

	/*
	 * By default add a special vdev 50% of the time
	 */
	if ((ztest_opts.zo_special_vdevs == ZTEST_VDEV_CLASS_OFF) ||
	    (ztest_opts.zo_special_vdevs == ZTEST_VDEV_CLASS_RND &&
	    ztest_random(2) == 0)) {
		return;
	}

	mutex_enter(&ztest_vdev_lock);

	/* Only test with mirrors */
	if (zs->zs_mirrors < 2) {
		mutex_exit(&ztest_vdev_lock);
		return;
	}

	/* requires feature@allocation_classes */
	if (!spa_feature_is_enabled(spa, SPA_FEATURE_ALLOCATION_CLASSES)) {
		mutex_exit(&ztest_vdev_lock);
		return;
	}

	raidz_children = ztest_get_raidz_children(spa);
	leaves = MAX(zs->zs_mirrors + zs->zs_splits, 1) * raidz_children;

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	ztest_shared->zs_vdev_next_leaf = spa_num_top_vdevs(spa) * leaves;
	spa_config_exit(spa, SCL_VDEV, FTAG);

	nvroot = make_vdev_root(NULL, NULL, NULL, ztest_opts.zo_vdev_size, 0,
	    class, raidz_children, zs->zs_mirrors, 1);

	error = spa_vdev_add(spa, nvroot, B_FALSE);
	fnvlist_free(nvroot);

	if (error == ENOSPC)
		ztest_record_enospc("spa_vdev_add");
	else if (error != 0)
		fatal(B_FALSE, "spa_vdev_add() = %d", error);

	/*
	 * 50% of the time allow small blocks in the special class
	 */
	if (error == 0 &&
	    spa_special_class(spa)->mc_groups == 1 && ztest_random(2) == 0) {
		if (ztest_opts.zo_verbose >= 3)
			(void) printf("Enabling special VDEV small blocks\n");
		error = ztest_dsl_prop_set_uint64(zd->zd_name,
		    ZFS_PROP_SPECIAL_SMALL_BLOCKS, 32768, B_FALSE);
		ASSERT(error == 0 || error == ENOSPC);
	}

	mutex_exit(&ztest_vdev_lock);

	if (ztest_opts.zo_verbose >= 3) {
		metaslab_class_t *mc;

		if (strcmp(class, VDEV_ALLOC_BIAS_SPECIAL) == 0)
			mc = spa_special_class(spa);
		else
			mc = spa_dedup_class(spa);
		(void) printf("Added a %s mirrored vdev (of %d)\n",
		    class, (int)mc->mc_groups);
	}
}

/*
 * Verify that adding/removing aux devices (l2arc, hot spare) works as expected.
 */
void
ztest_vdev_aux_add_remove(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	ztest_shared_t *zs = ztest_shared;
	spa_t *spa = ztest_spa;
	vdev_t *rvd = spa->spa_root_vdev;
	spa_aux_vdev_t *sav;
	const char *aux;
	char *path;
	uint64_t guid = 0;
	int error, ignore_err = 0;

	if (ztest_opts.zo_mmp_test)
		return;

	path = kmem_alloc(MAXPATHLEN, KM_SLEEP);

	if (ztest_random(2) == 0) {
		sav = &spa->spa_spares;
		aux = ZPOOL_CONFIG_SPARES;
	} else {
		sav = &spa->spa_l2cache;
		aux = ZPOOL_CONFIG_L2CACHE;
	}

	mutex_enter(&ztest_vdev_lock);

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);

	if (sav->sav_count != 0 && ztest_random(4) == 0) {
		/*
		 * Pick a random device to remove.
		 */
		vdev_t *svd = sav->sav_vdevs[ztest_random(sav->sav_count)];

		/* dRAID spares cannot be removed; try anyways to see ENOTSUP */
		if (strstr(svd->vdev_path, VDEV_TYPE_DRAID) != NULL)
			ignore_err = ENOTSUP;

		guid = svd->vdev_guid;
	} else {
		/*
		 * Find an unused device we can add.
		 */
		zs->zs_vdev_aux = 0;
		for (;;) {
			int c;
			(void) snprintf(path, MAXPATHLEN, ztest_aux_template,
			    ztest_opts.zo_dir, ztest_opts.zo_pool, aux,
			    zs->zs_vdev_aux);
			for (c = 0; c < sav->sav_count; c++)
				if (strcmp(sav->sav_vdevs[c]->vdev_path,
				    path) == 0)
					break;
			if (c == sav->sav_count &&
			    vdev_lookup_by_path(rvd, path) == NULL)
				break;
			zs->zs_vdev_aux++;
		}
	}

	spa_config_exit(spa, SCL_VDEV, FTAG);

	if (guid == 0) {
		/*
		 * Add a new device.
		 */
		nvlist_t *nvroot = make_vdev_root(NULL, aux, NULL,
		    (ztest_opts.zo_vdev_size * 5) / 4, 0, NULL, 0, 0, 1);
		error = spa_vdev_add(spa, nvroot, B_FALSE);

		switch (error) {
		case 0:
			break;
		default:
			fatal(B_FALSE, "spa_vdev_add(%p) = %d", nvroot, error);
		}
		fnvlist_free(nvroot);
	} else {
		/*
		 * Remove an existing device.  Sometimes, dirty its
		 * vdev state first to make sure we handle removal
		 * of devices that have pending state changes.
		 */
		if (ztest_random(2) == 0)
			(void) vdev_online(spa, guid, 0, NULL);

		error = spa_vdev_remove(spa, guid, B_FALSE);

		switch (error) {
		case 0:
		case EBUSY:
		case ZFS_ERR_CHECKPOINT_EXISTS:
		case ZFS_ERR_DISCARDING_CHECKPOINT:
			break;
		default:
			if (error != ignore_err)
				fatal(B_FALSE,
				    "spa_vdev_remove(%"PRIu64") = %d",
				    guid, error);
		}
	}

	mutex_exit(&ztest_vdev_lock);

	kmem_free(path, MAXPATHLEN);
}

/*
 * split a pool if it has mirror tlvdevs
 */
void
ztest_split_pool(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	ztest_shared_t *zs = ztest_shared;
	spa_t *spa = ztest_spa;
	vdev_t *rvd = spa->spa_root_vdev;
	nvlist_t *tree, **child, *config, *split, **schild;
	uint_t c, children, schildren = 0, lastlogid = 0;
	int error = 0;

	if (ztest_opts.zo_mmp_test)
		return;

	mutex_enter(&ztest_vdev_lock);

	/* ensure we have a usable config; mirrors of raidz aren't supported */
	if (zs->zs_mirrors < 3 || ztest_opts.zo_raid_children > 1) {
		mutex_exit(&ztest_vdev_lock);
		return;
	}

	/* clean up the old pool, if any */
	(void) spa_destroy("splitp");

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);

	/* generate a config from the existing config */
	mutex_enter(&spa->spa_props_lock);
	tree = fnvlist_lookup_nvlist(spa->spa_config, ZPOOL_CONFIG_VDEV_TREE);
	mutex_exit(&spa->spa_props_lock);

	VERIFY0(nvlist_lookup_nvlist_array(tree, ZPOOL_CONFIG_CHILDREN,
	    &child, &children));

	schild = kmem_alloc(rvd->vdev_children * sizeof (nvlist_t *),
	    KM_SLEEP);
	for (c = 0; c < children; c++) {
		vdev_t *tvd = rvd->vdev_child[c];
		nvlist_t **mchild;
		uint_t mchildren;

		if (tvd->vdev_islog || tvd->vdev_ops == &vdev_hole_ops) {
			schild[schildren] = fnvlist_alloc();
			fnvlist_add_string(schild[schildren],
			    ZPOOL_CONFIG_TYPE, VDEV_TYPE_HOLE);
			fnvlist_add_uint64(schild[schildren],
			    ZPOOL_CONFIG_IS_HOLE, 1);
			if (lastlogid == 0)
				lastlogid = schildren;
			++schildren;
			continue;
		}
		lastlogid = 0;
		VERIFY0(nvlist_lookup_nvlist_array(child[c],
		    ZPOOL_CONFIG_CHILDREN, &mchild, &mchildren));
		schild[schildren++] = fnvlist_dup(mchild[0]);
	}

	/* OK, create a config that can be used to split */
	split = fnvlist_alloc();
	fnvlist_add_string(split, ZPOOL_CONFIG_TYPE, VDEV_TYPE_ROOT);
	fnvlist_add_nvlist_array(split, ZPOOL_CONFIG_CHILDREN,
	    (const nvlist_t **)schild, lastlogid != 0 ? lastlogid : schildren);

	config = fnvlist_alloc();
	fnvlist_add_nvlist(config, ZPOOL_CONFIG_VDEV_TREE, split);

	for (c = 0; c < schildren; c++)
		fnvlist_free(schild[c]);
	kmem_free(schild, rvd->vdev_children * sizeof (nvlist_t *));
	fnvlist_free(split);

	spa_config_exit(spa, SCL_VDEV, FTAG);

	(void) pthread_rwlock_wrlock(&ztest_name_lock);
	error = spa_vdev_split_mirror(spa, "splitp", config, NULL, B_FALSE);
	(void) pthread_rwlock_unlock(&ztest_name_lock);

	fnvlist_free(config);

	if (error == 0) {
		(void) printf("successful split - results:\n");
		spa_namespace_enter(FTAG);
		show_pool_stats(spa);
		show_pool_stats(spa_lookup("splitp"));
		spa_namespace_exit(FTAG);
		++zs->zs_splits;
		--zs->zs_mirrors;
	}
	mutex_exit(&ztest_vdev_lock);
}

/*
 * Verify that we can attach and detach devices.
 */
void
ztest_vdev_attach_detach(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	ztest_shared_t *zs = ztest_shared;
	spa_t *spa = ztest_spa;
	spa_aux_vdev_t *sav = &spa->spa_spares;
	vdev_t *rvd = spa->spa_root_vdev;
	vdev_t *oldvd, *newvd, *pvd;
	nvlist_t *root;
	uint64_t leaves;
	uint64_t leaf, top;
	uint64_t ashift = ztest_get_ashift();
	uint64_t oldguid, pguid;
	uint64_t oldsize, newsize;
	uint64_t raidz_children;
	char *oldpath, *newpath;
	int replacing;
	int oldvd_has_siblings = B_FALSE;
	int newvd_is_spare = B_FALSE;
	int newvd_is_dspare = B_FALSE;
	int oldvd_is_log;
	int oldvd_is_special;
	int error, expected_error;

	if (ztest_opts.zo_mmp_test)
		return;

	oldpath = kmem_alloc(MAXPATHLEN, KM_SLEEP);
	newpath = kmem_alloc(MAXPATHLEN, KM_SLEEP);

	mutex_enter(&ztest_vdev_lock);
	raidz_children = ztest_get_raidz_children(spa);
	leaves = MAX(zs->zs_mirrors, 1) * raidz_children;

	spa_config_enter(spa, SCL_ALL, FTAG, RW_WRITER);

	/*
	 * If a vdev is in the process of being removed, its removal may
	 * finish while we are in progress, leading to an unexpected error
	 * value.  Don't bother trying to attach while we are in the middle
	 * of removal.
	 */
	if (ztest_device_removal_active) {
		spa_config_exit(spa, SCL_ALL, FTAG);
		goto out;
	}

	/*
	 * RAIDZ leaf VDEV mirrors are not currently supported while a
	 * RAIDZ expansion is in progress.
	 */
	if (ztest_opts.zo_raid_do_expand) {
		spa_config_exit(spa, SCL_ALL, FTAG);
		goto out;
	}

	/*
	 * Decide whether to do an attach or a replace.
	 */
	replacing = ztest_random(2);

	/*
	 * Pick a random top-level vdev.
	 */
	top = ztest_random_vdev_top(spa, B_TRUE);

	/*
	 * Pick a random leaf within it.
	 */
	leaf = ztest_random(leaves);

	/*
	 * Locate this vdev.
	 */
	oldvd = rvd->vdev_child[top];

	/* pick a child from the mirror */
	if (zs->zs_mirrors >= 1) {
		ASSERT3P(oldvd->vdev_ops, ==, &vdev_mirror_ops);
		ASSERT3U(oldvd->vdev_children, >=, zs->zs_mirrors);
		oldvd = oldvd->vdev_child[leaf / raidz_children];
	}

	/* pick a child out of the raidz group */
	if (ztest_opts.zo_raid_children > 1) {
		if (strcmp(oldvd->vdev_ops->vdev_op_type, "raidz") == 0)
			ASSERT3P(oldvd->vdev_ops, ==, &vdev_raidz_ops);
		else if (strcmp(oldvd->vdev_ops->vdev_op_type, "anymirror") ==
		    0)
			ASSERT3P(oldvd->vdev_ops, ==, &vdev_anyraid_ops);
		else
			ASSERT3P(oldvd->vdev_ops, ==, &vdev_draid_ops);
		oldvd = oldvd->vdev_child[leaf % raidz_children];
	}

	if (!replacing && oldvd->vdev_parent->vdev_ops == &vdev_anyraid_ops) {
		oldvd = oldvd->vdev_parent;
	}

	/*
	 * If we're already doing an attach or replace, oldvd may be a
	 * mirror vdev -- in which case, pick a random child. For anyraid vdevs,
	 * attachment occurs at the parent level.
	 */
	while (oldvd->vdev_children != 0 && oldvd->vdev_ops !=
	    &vdev_anyraid_ops) {
		oldvd_has_siblings = B_TRUE;
		ASSERT3U(oldvd->vdev_children, >=, 2);
		oldvd = oldvd->vdev_child[ztest_random(oldvd->vdev_children)];
	}

	oldguid = oldvd->vdev_guid;
	oldsize = (oldvd->vdev_ops == &vdev_anyraid_ops ||
	    oldvd->vdev_ops == &vdev_raidz_ops) ?
	    vdev_get_min_attach_size(oldvd) : vdev_get_min_asize(oldvd);
	boolean_t oldvd_is_anyraid = oldvd->vdev_ops == &vdev_anyraid_ops;
	oldvd_is_log = oldvd->vdev_top->vdev_islog;
	oldvd_is_special =
	    oldvd->vdev_top->vdev_alloc_bias == VDEV_BIAS_SPECIAL ||
	    oldvd->vdev_top->vdev_alloc_bias == VDEV_BIAS_DEDUP;
	if (oldvd->vdev_path == NULL) {
		ASSERT3P(oldvd->vdev_ops, ==, &vdev_anyraid_ops);
		snprintf(oldpath, MAXPATHLEN, "%s-%llu",
		    oldvd->vdev_ops->vdev_op_type,
		    (u_longlong_t)oldvd->vdev_id);
	} else {
		(void) strlcpy(oldpath, oldvd->vdev_path, MAXPATHLEN);
	}
	pvd = oldvd->vdev_parent;
	pguid = pvd->vdev_guid;

	/*
	 * If oldvd has siblings, then half of the time, detach it.  Prior
	 * to the detach the pool is scrubbed in order to prevent creating
	 * unrepairable blocks as a result of the data corruption injection.
	 */
	if (oldvd_has_siblings && oldvd->vdev_ops != &vdev_anyraid_ops &&
	    ztest_random(2) == 0) {
		spa_config_exit(spa, SCL_ALL, FTAG);

		error = ztest_scrub_impl(spa);
		if (error)
			goto out;

		error = spa_vdev_detach(spa, oldguid, pguid, B_FALSE);
		if (error != 0 && error != ENODEV && error != EBUSY &&
		    error != ENOTSUP && error != ZFS_ERR_CHECKPOINT_EXISTS &&
		    error != ZFS_ERR_DISCARDING_CHECKPOINT)
			fatal(B_FALSE, "detach (%s) returned %d",
			    oldpath, error);
		goto out;
	}

	/*
	 * For the new vdev, choose with equal probability between the two
	 * standard paths (ending in either 'a' or 'b') or a random hot spare.
	 */
	if (sav->sav_count != 0 && ztest_random(3) == 0) {
		newvd = sav->sav_vdevs[ztest_random(sav->sav_count)];
		newvd_is_spare = B_TRUE;

		if (newvd->vdev_ops == &vdev_draid_spare_ops)
			newvd_is_dspare = B_TRUE;

		(void) strlcpy(newpath, newvd->vdev_path, MAXPATHLEN);
	} else {
		(void) snprintf(newpath, MAXPATHLEN, ztest_dev_template,
		    ztest_opts.zo_dir, ztest_opts.zo_pool,
		    top * leaves + leaf);
		if (ztest_random(2) == 0)
			newpath[strlen(newpath) - 1] = 'b';
		newvd = vdev_lookup_by_path(rvd, newpath);
	}

	if (newvd) {
		/*
		 * Reopen to ensure the vdev's asize field isn't stale.
		 */
		vdev_reopen(newvd);
		newsize = vdev_get_min_asize(newvd);
	} else {
		/*
		 * Make newsize a little bigger or smaller than oldsize.
		 * If it's smaller, the attach should fail.
		 * If it's larger, and we're doing a replace,
		 * we should get dynamic LUN growth when we're done.
		 */
		newsize = 10 * oldsize / (9 + ztest_random(3));
	}

	/*
	 * If pvd is not a mirror or root, the attach should fail with ENOTSUP,
	 * unless it's a replace; in that case any non-replacing parent is OK.
	 *
	 * If newvd is already part of the pool, it should fail with EBUSY.
	 *
	 * If newvd is too small, it should fail with EOVERFLOW.
	 *
	 * If newvd is a distributed spare and it's being attached to a
	 * dRAID which is not its parent it should fail with ENOTSUP.
	 */
	if (oldvd->vdev_ops == &vdev_anyraid_ops)
		expected_error = 0;
	else if (pvd->vdev_ops != &vdev_mirror_ops &&
	    pvd->vdev_ops != &vdev_root_ops && (!replacing ||
	    pvd->vdev_ops == &vdev_replacing_ops ||
	    pvd->vdev_ops == &vdev_spare_ops))
		expected_error = ENOTSUP;
	else if (newvd_is_spare &&
	    (!replacing || oldvd_is_log || oldvd_is_special))
		expected_error = ENOTSUP;
	else if (newvd == oldvd)
		expected_error = replacing ? 0 : EBUSY;
	else if (vdev_lookup_by_path(rvd, newpath) != NULL)
		expected_error = EBUSY;
	else if (!newvd_is_dspare && newsize < oldsize)
		expected_error = EOVERFLOW;
	else if (ashift > oldvd->vdev_top->vdev_ashift)
		expected_error = EDOM;
	else if (newvd_is_dspare && pvd != vdev_draid_spare_get_parent(newvd))
		expected_error = ENOTSUP;
	else
		expected_error = 0;

	spa_config_exit(spa, SCL_ALL, FTAG);

	/*
	 * Build the nvlist describing newpath.
	 */
	root = make_vdev_root(newpath, NULL, NULL, newvd == NULL ? newsize : 0,
	    ashift, NULL, 0, 0, 1);

	/*
	 * When supported select either a healing or sequential resilver.
	 */
	boolean_t rebuilding = B_FALSE;
	if (oldvd->vdev_ops != &vdev_anyraid_ops &&
	    (pvd->vdev_ops == &vdev_mirror_ops ||
	    pvd->vdev_ops == &vdev_root_ops)) {
		rebuilding = !!ztest_random(2);
	}

	error = spa_vdev_attach(spa, oldguid, root, replacing, rebuilding);

	fnvlist_free(root);

	/*
	 * If our parent was the replacing vdev, but the replace completed,
	 * then instead of failing with ENOTSUP we may either succeed,
	 * fail with ENODEV, or fail with EOVERFLOW.
	 */
	if (expected_error == ENOTSUP &&
	    (error == 0 || error == ENODEV || error == EOVERFLOW))
		expected_error = error;

	/*
	 * If someone grew the LUN, the replacement may be too small.
	 */
	if (error == EOVERFLOW || error == EBUSY)
		expected_error = error;

	/* anyraid expansion: new device too small to hold a tile */
	if (oldvd_is_anyraid && error == ENOLCK)
		expected_error = error;

	if (error == ZFS_ERR_CHECKPOINT_EXISTS ||
	    error == ZFS_ERR_DISCARDING_CHECKPOINT ||
	    error == ZFS_ERR_RESILVER_IN_PROGRESS ||
	    error == ZFS_ERR_REBUILD_IN_PROGRESS)
		expected_error = error;

	if (error != expected_error && expected_error != EBUSY) {
		fatal(B_FALSE, "attach (%s %"PRIu64", %s %"PRIu64", %d) "
		    "returned %d, expected %d",
		    oldpath, oldsize, newpath,
		    newsize, replacing, error, expected_error);
	}
out:
	mutex_exit(&ztest_vdev_lock);

	kmem_free(oldpath, MAXPATHLEN);
	kmem_free(newpath, MAXPATHLEN);
}

static void
raidz_scratch_verify(void)
{
	spa_t *spa;
	uint64_t write_size, logical_size, offset;
	raidz_reflow_scratch_state_t state;
	vdev_raidz_expand_t *vre;
	vdev_t *raidvd;

	ASSERT(raidz_expand_pause_point == RAIDZ_EXPAND_PAUSE_NONE);

	if (ztest_scratch_state->zs_raidz_scratch_verify_pause == 0)
		return;

	kernel_init(SPA_MODE_READ);

	spa_namespace_enter(FTAG);
	spa = spa_lookup(ztest_opts.zo_pool);
	ASSERT(spa);
	spa->spa_import_flags |= ZFS_IMPORT_SKIP_MMP;
	spa_namespace_exit(FTAG);

	VERIFY0(spa_open(ztest_opts.zo_pool, &spa, FTAG));

	ASSERT3U(RRSS_GET_OFFSET(&spa->spa_uberblock), !=, UINT64_MAX);

	mutex_enter(&ztest_vdev_lock);

	spa_config_enter(spa, SCL_ALL, FTAG, RW_READER);

	vre = spa->spa_raidz_expand;
	if (vre == NULL)
		goto out;

	raidvd = vdev_lookup_top(spa, vre->vre_vdev_id);
	offset = RRSS_GET_OFFSET(&spa->spa_uberblock);
	state = RRSS_GET_STATE(&spa->spa_uberblock);
	write_size = P2ALIGN_TYPED(VDEV_BOOT_SIZE, 1 << raidvd->vdev_ashift,
	    uint64_t);
	logical_size = write_size * raidvd->vdev_children;

	switch (state) {
		/*
		 * Initial state of reflow process.  RAIDZ expansion was
		 * requested by user, but scratch object was not created.
		 */
		case RRSS_SCRATCH_NOT_IN_USE:
			ASSERT0(offset);
			break;

		/*
		 * Scratch object was synced and stored in boot area.
		 */
		case RRSS_SCRATCH_VALID:

		/*
		 * Scratch object was synced back to raidz start offset,
		 * raidz is ready for sector by sector reflow process.
		 */
		case RRSS_SCRATCH_INVALID_SYNCED:

		/*
		 * Scratch object was synced back to raidz start offset
		 * on zpool importing, raidz is ready for sector by sector
		 * reflow process.
		 */
		case RRSS_SCRATCH_INVALID_SYNCED_ON_IMPORT:
			ASSERT3U(offset, ==, logical_size);
			break;

		/*
		 * Sector by sector reflow process started.
		 */
		case RRSS_SCRATCH_INVALID_SYNCED_REFLOW:
			ASSERT3U(offset, >=, logical_size);
			break;
	}

out:
	spa_config_exit(spa, SCL_ALL, FTAG);

	mutex_exit(&ztest_vdev_lock);

	ztest_scratch_state->zs_raidz_scratch_verify_pause = 0;

	spa_close(spa, FTAG);
	kernel_fini();
}

static void
ztest_scratch_thread(void *arg)
{
	(void) arg;

	/* wait up to 10 seconds */
	for (int t = 100; t > 0; t -= 1) {
		if (raidz_expand_pause_point == RAIDZ_EXPAND_PAUSE_NONE)
			thread_exit();

		(void) poll(NULL, 0, 100);
	}

	/* killed when the scratch area progress reached a certain point */
	ztest_kill(ztest_shared);
}

/*
 * Verify that we can attach raidz device.
 */
void
ztest_vdev_raidz_attach(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	ztest_shared_t *zs = ztest_shared;
	spa_t *spa = ztest_spa;
	uint64_t leaves, raidz_children, newsize, ashift = ztest_get_ashift();
	kthread_t *scratch_thread = NULL;
	vdev_t *newvd, *pvd;
	nvlist_t *root;
	char *newpath = kmem_alloc(MAXPATHLEN, KM_SLEEP);
	int error, expected_error = 0;

	mutex_enter(&ztest_vdev_lock);

	spa_config_enter(spa, SCL_ALL, FTAG, RW_READER);

	/* Only allow attach when raid-kind = 'eraidz' */
	if (!ztest_opts.zo_raid_do_expand) {
		spa_config_exit(spa, SCL_ALL, FTAG);
		goto out;
	}

	if (ztest_opts.zo_mmp_test) {
		spa_config_exit(spa, SCL_ALL, FTAG);
		goto out;
	}

	if (ztest_device_removal_active) {
		spa_config_exit(spa, SCL_ALL, FTAG);
		goto out;
	}

	pvd = vdev_lookup_top(spa, 0);

	ASSERT(pvd->vdev_ops == &vdev_raidz_ops);

	/*
	 * Get size of a child of the raidz group,
	 * make sure device is a bit bigger
	 */
	newvd = pvd->vdev_child[ztest_random(pvd->vdev_children)];
	newsize = 10 * vdev_get_min_asize(newvd) / (9 + ztest_random(2));

	/*
	 * Get next attached leaf id
	 */
	raidz_children = ztest_get_raidz_children(spa);
	leaves = MAX(zs->zs_mirrors + zs->zs_splits, 1) * raidz_children;
	zs->zs_vdev_next_leaf = spa_num_top_vdevs(spa) * leaves;

	if (spa->spa_raidz_expand)
		expected_error = ZFS_ERR_RAIDZ_EXPAND_IN_PROGRESS;
	else
		expected_error = vdev_raidz_attach_check(pvd);

	spa_config_exit(spa, SCL_ALL, FTAG);

	/*
	 * Path to vdev to be attached
	 */
	(void) snprintf(newpath, MAXPATHLEN, ztest_dev_template,
	    ztest_opts.zo_dir, ztest_opts.zo_pool, zs->zs_vdev_next_leaf);

	/*
	 * Build the nvlist describing newpath.
	 */
	root = make_vdev_root(newpath, NULL, NULL, newsize, ashift, NULL,
	    0, 0, 1);

	/*
	 * 50% of the time, set raidz_expand_pause_point to cause
	 * raidz_reflow_scratch_sync() to pause at a certain point and
	 * then kill the test after 10 seconds so raidz_scratch_verify()
	 * can confirm consistency when the pool is imported.
	 */
	if (ztest_random(2) == 0 && expected_error == 0) {
		raidz_expand_pause_point =
		    ztest_random(RAIDZ_EXPAND_PAUSE_SCRATCH_POST_REFLOW_2) + 1;
		scratch_thread = _thread_create(NULL, 0, ztest_scratch_thread,
		    ztest_shared, 0, NULL, TS_RUN | TS_JOINABLE, defclsyspri);
	}

	error = spa_vdev_attach(spa, pvd->vdev_guid, root, B_FALSE, B_FALSE);

	nvlist_free(root);

	if (error == EOVERFLOW || error == ENXIO ||
	    error == ZFS_ERR_CHECKPOINT_EXISTS ||
	    error == ZFS_ERR_DISCARDING_CHECKPOINT)
		expected_error = error;

	if (error != 0 && error != expected_error) {
		fatal(0, "raidz attach (%s %"PRIu64") returned %d, expected %d",
		    newpath, newsize, error, expected_error);
	}

	if (error == 0 && expected_error == ZFS_ERR_RAIDZ_EXPAND_TOO_WIDE) {
		fatal(0, "raidz attach (%s %"PRIu64") succeeded, expected %d",
		    newpath, newsize, expected_error);
	}

	if (raidz_expand_pause_point) {
		if (error != 0) {
			/*
			 * Do not verify scratch object in case of error
			 * returned by vdev attaching.
			 */
			raidz_expand_pause_point = RAIDZ_EXPAND_PAUSE_NONE;
		}

		VERIFY0(thread_join(scratch_thread));
	}
out:
	mutex_exit(&ztest_vdev_lock);

	kmem_free(newpath, MAXPATHLEN);
}

/*
 * RAID-Z parity epochs, in the usual mix of operations (-Z).
 *
 * Every now and then ztest appends an epoch to the parity-epoch table of a
 * top-level raidz vdev: blocks born from some txg on are laid out with
 * another parity.  The pool then holds blocks of every parity the table
 * names while the other operations go on: gang blocks, the ZIL, scrub,
 * resilver, replace, fault injection, export and import, a kill, and the
 * zdb run that follows every pass.
 *
 * The table is stored by vdev_raidz_parity_epochs_set() from a sync task
 * that is checked in open context first.  A new epoch starts further ahead
 * of the sync task than the open txg can be, so it lies after every block
 * written before the table changed: a table only ever describes the future.
 * It takes a parity of 1 to 3 and, half of the time, a logical width
 * narrower than the vdev, with at least one data column, so that its blocks
 * span several rows of its own width.  It differs from the last epoch in
 * width, parity or both, and is never added to a vdev that has been expanded.
 */
typedef struct ztest_pe_append {
	uint64_t	pa_vdev;	/* id of the top-level vdev */
	uint64_t	pa_width;	/* logical width of the new epoch */
	uint64_t	pa_parity;	/* parity of the new epoch */
	uint64_t	pa_lead;	/* txgs from sync task to epoch */
	uint64_t	pa_nent;	/* entries of the stored table */
	uint64_t	pa_table[ZTEST_PE_WORDS + 3];
} ztest_pe_append_t;

/* Copy out the in-core table of a raidz vdev, up to max entries. */
static uint64_t
ztest_pe_get_table(vdev_t *vd, uint64_t *table, uint64_t max)
{
	vdev_raidz_t *vdrz = vd->vdev_tsd;
	uint64_t n;

	mutex_enter(&vdrz->vd_expand_lock);
	n = MIN(vdrz->vd_parity_epoch_count, max);
	if (n != 0)
		memcpy(table, vdrz->vd_parity_epochs,
		    n * 3 * sizeof (uint64_t));
	mutex_exit(&vdrz->vd_expand_lock);

	return (n);
}

/*
 * The table of vd with an epoch of the given width and parity appended,
 * starting at start or just after the last epoch if that is later.  A vdev
 * that has no table yet gets the entry that describes its own geometry first.
 */
static uint64_t
ztest_pe_extend(vdev_t *vd, uint64_t width, uint64_t parity, uint64_t start,
    uint64_t *table)
{
	vdev_raidz_t *vdrz = vd->vdev_tsd;
	uint64_t n = ztest_pe_get_table(vd, table, ZTEST_PE_MAX_ENTRIES);

	if (n == 0) {
		table[0] = 0;
		table[1] = vdrz->vd_physical_width;
		table[2] = vdrz->vd_nparity;
		n = 1;
	}
	table[3 * n] = MAX(start, table[3 * (n - 1)] + 1);
	table[3 * n + 1] = width;
	table[3 * n + 2] = parity;

	return (n + 1);
}

/*
 * Runs in open context, where a refusal is reported cleanly, and again in
 * syncing context, on the table the sync function stores, where nothing may
 * fail.  EBUSY: the config lock was not free, try again.
 */
static int
ztest_pe_append_check(void *arg, dmu_tx_t *tx)
{
	ztest_pe_append_t *pa = arg;
	spa_t *spa = dmu_tx_pool(tx)->dp_spa;
	boolean_t lock = !dmu_tx_is_syncing(tx);
	uint64_t table[ZTEST_PE_WORDS + 3];
	vdev_t *vd;
	int error;

	/*
	 * spa_sync() holds the config lock already.  In open context only
	 * try: the pool config lock is held, the sync thread needs it for
	 * write while it holds SCL_CONFIG, and a vdev change queued for
	 * SCL_CONFIG would have the three wait on each other.
	 */
	if (lock && !spa_config_tryenter(spa, SCL_CONFIG, FTAG, RW_READER))
		return (SET_ERROR(EBUSY));
	vd = vdev_lookup_top(spa, pa->pa_vdev);
	if (vd == NULL || vd->vdev_ops != &vdev_raidz_ops) {
		error = SET_ERROR(ENOENT);
	} else if (lock) {
		uint64_t n = ztest_pe_extend(vd, pa->pa_width, pa->pa_parity,
		    0, table);

		error = vdev_raidz_parity_epochs_set_check(vd, table, n,
		    NULL);
	} else {
		uint64_t n = ztest_pe_extend(vd, pa->pa_width, pa->pa_parity,
		    dmu_tx_get_txg(tx) + pa->pa_lead, table);

		error = vdev_raidz_parity_epochs_set_check_tx(vd, table, n,
		    tx, NULL);
	}
	if (lock)
		spa_config_exit(spa, SCL_CONFIG, FTAG);

	return (error);
}

static void
ztest_pe_append_sync(void *arg, dmu_tx_t *tx)
{
	ztest_pe_append_t *pa = arg;
	spa_t *spa = dmu_tx_pool(tx)->dp_spa;
	vdev_t *vd = vdev_lookup_top(spa, pa->pa_vdev);

	pa->pa_nent = ztest_pe_extend(vd, pa->pa_width, pa->pa_parity,
	    dmu_tx_get_txg(tx) + pa->pa_lead, pa->pa_table);
	/* Checked above, so this cannot fail. */
	VERIFY0(vdev_raidz_parity_epochs_set(vd, pa->pa_table, pa->pa_nent,
	    tx));
	spa_history_log_internal(spa, "ztest raidz_epochs", tx,
	    "vdev=%llu entries=%llu", (u_longlong_t)pa->pa_vdev,
	    (u_longlong_t)pa->pa_nent);
}

/* The lowest parity any block of this raidz vdev has, or will have. */
static uint64_t
ztest_pe_min_parity(vdev_t *vd)
{
	vdev_raidz_t *vdrz = vd->vdev_tsd;
	uint64_t min = vdrz->vd_nparity;

	mutex_enter(&vdrz->vd_expand_lock);
	for (uint64_t i = 0; i < vdrz->vd_parity_epoch_count; i++)
		min = MIN(min, vdrz->vd_parity_epochs[3 * i + 2]);
	mutex_exit(&vdrz->vd_expand_lock);

	return (min);
}

/*
 * The most faults every block of the pool survives: the lowest parity any
 * raidz vdev has ever written a block with, since a table is never shortened
 * and a block keeps the parity it was born with.  The caller holds SCL_VDEV.
 * A pool without raidz vdevs has no such bound.
 */
static uint64_t
ztest_pe_min_parity_all(spa_t *spa)
{
	vdev_t *rvd = spa->spa_root_vdev;
	uint64_t min = UINT64_MAX;

	for (uint64_t c = 0; c < rvd->vdev_children; c++) {
		vdev_t *tvd = rvd->vdev_child[c];

		if (tvd->vdev_ops == &vdev_raidz_ops)
			min = MIN(min, ztest_pe_min_parity(tvd));
	}

	return (min);
}

static uint64_t
ztest_pe_min_faults(spa_t *spa)
{
	uint64_t min;

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	min = ztest_pe_min_parity_all(spa);
	spa_config_exit(spa, SCL_VDEV, FTAG);

	return (min);
}

/* Whether this run puts parity-epoch tables on its raidz vdevs. */
static boolean_t
ztest_pe_enabled(void)
{
	return (ztest_opts.zo_pe_mix ||
	    ztest_opts.zo_pe_test != ZTEST_PE_NONE ||
	    ztest_opts.zo_raidz_epochs_test != RAIDZ_EPOCHS_NONE);
}

/* A top-level raidz vdev the usual operations allocate from. */
static boolean_t
ztest_pe_candidate(vdev_t *tvd)
{
	vdev_raidz_t *vdrz;
	boolean_t expanded;

	if (tvd->vdev_ops != &vdev_raidz_ops || tvd != tvd->vdev_top ||
	    !vdev_is_concrete(tvd) || tvd->vdev_islog ||
	    tvd->vdev_top_zap == 0 || tvd->vdev_mg == NULL ||
	    tvd->vdev_mg->mg_class == NULL)
		return (B_FALSE);

	vdrz = tvd->vdev_tsd;
	mutex_enter(&vdrz->vd_expand_lock);
	expanded = !avl_is_empty(&vdrz->vd_expand_txgs);
	mutex_exit(&vdrz->vd_expand_lock);

	return (!expanded && vdrz->vn_vre.vre_state == DSS_NONE &&
	    vdrz->vd_original_width == vdrz->vd_physical_width &&
	    tvd->vdev_children == vdrz->vd_physical_width);
}

static void
ztest_pe_collect_offline(vdev_t *vd, uint64_t *guids, int *n, int max)
{
	for (uint64_t c = 0; c < vd->vdev_children; c++)
		ztest_pe_collect_offline(vd->vdev_child[c], guids, n, max);

	if (vd->vdev_ops->vdev_op_leaf && vd->vdev_offline && *n < max)
		guids[(*n)++] = vd->vdev_guid;
}

/*
 * Take back every fault that fault injection left in the pool, and wait for
 * the resilver that follows.  ztest_fault_inject() leaves a leaf offline or
 * unreadable only when the parity allows a second fault on top of the random
 * damage it does to the data.  Once an epoch of lower parity starts that is
 * no longer so, and a block born in it must not meet a fault from before.
 * The caller holds ztest_vdev_lock, which keeps ztest_fault_inject() out
 * until the new table is stored.
 */
static boolean_t
ztest_pe_quiesce(spa_t *spa)
{
	dsl_pool_t *dp = spa_get_dsl(spa);
	uint64_t guids[64];
	int n = 0;

	spa_config_enter(spa, SCL_VDEV | SCL_STATE, FTAG, RW_READER);
	ztest_pe_collect_offline(spa->spa_root_vdev, guids, &n,
	    sizeof (guids) / sizeof (guids[0]));
	spa_config_exit(spa, SCL_VDEV | SCL_STATE, FTAG);

	for (int i = 0; i < n; i++)
		(void) vdev_online(spa, guids[i], 0, NULL);

	/* The same as 'zpool clear': reopen what cannot be read or written. */
	spa_vdev_state_enter(spa, SCL_NONE);
	vdev_clear(spa, NULL);
	(void) spa_vdev_state_exit(spa, NULL, 0);

	for (int i = 0; i < 1200; i++) {
		boolean_t resilver;

		spa_config_enter(spa, SCL_STATE, FTAG, RW_READER);
		resilver = vdev_resilver_needed(spa->spa_root_vdev, NULL, NULL);
		spa_config_exit(spa, SCL_STATE, FTAG);
		if (!resilver && !dsl_scan_resilvering(dp))
			return (B_TRUE);

		txg_wait_synced(dp, 0);
		(void) poll(NULL, 0, 50);
	}

	return (B_FALSE);
}

/*
 * Store the table of a top-level raidz vdev with an epoch of the given width
 * and parity appended, which starts lead txgs after the sync task.  On
 * success *startp is the first txg of the new epoch, and the table is
 * remembered so that the next pass can check that the pool gives it back.
 */
static int
ztest_pe_store(spa_t *spa, uint64_t vdev_id, uint64_t width, uint64_t parity,
    uint64_t lead, uint64_t *startp)
{
	ztest_shared_t *zs = ztest_shared;
	ztest_pe_append_t *pa = kmem_zalloc(sizeof (*pa), KM_SLEEP);
	int error;

	pa->pa_vdev = vdev_id;
	pa->pa_width = width;
	pa->pa_parity = parity;
	pa->pa_lead = lead;
	for (int tries = 0; tries < 100; tries++) {
		error = dsl_sync_task(spa_name(spa), ztest_pe_append_check,
		    ztest_pe_append_sync, pa, 5, ZFS_SPACE_CHECK_NORMAL);
		if (error != EBUSY)
			break;
		(void) poll(NULL, 0, 10);
	}
	if (error != 0)
		goto out;

	/* Stored and synced: the pool has to give it back after a kill. */
	if (vdev_id < ZTEST_PE_MAX_VDEVS) {
		memcpy(zs->zs_pe_table[vdev_id], pa->pa_table,
		    pa->pa_nent * 3 * sizeof (uint64_t));
		zs->zs_pe_entries[vdev_id] = pa->pa_nent;
	}
	*startp = pa->pa_table[3 * (pa->pa_nent - 1)];
	if (ztest_opts.zo_verbose >= 3) {
		(void) printf("parity epochs: vdev %llu now has %llu entries, "
		    "the last is %llu:%llu:%llu\n", (u_longlong_t)vdev_id,
		    (u_longlong_t)pa->pa_nent, (u_longlong_t)*startp,
		    (u_longlong_t)pa->pa_table[3 * (pa->pa_nent - 1) + 1],
		    (u_longlong_t)parity);
	}
out:
	kmem_free(pa, sizeof (*pa));
	return (error);
}

/*
 * Append an epoch to the table of a random top-level raidz vdev.
 */
void
ztest_pe_append(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	spa_t *spa = ztest_spa;
	vdev_t *rvd = spa->spa_root_vdev;
	uint64_t table[ZTEST_PE_WORDS];
	uint64_t cand[ZTEST_PE_MAX_VDEVS];
	uint64_t ncand = 0;
	uint64_t n;
	uint64_t last;
	uint64_t cur;
	uint64_t curw;
	uint64_t maxp;
	uint64_t parity;
	uint64_t phys;
	uint64_t width;
	uint64_t vdev_id;
	uint64_t start;
	boolean_t lowers;
	vdev_t *vd;
	int error;

	if (!ztest_opts.zo_pe_mix)
		return;

	mutex_enter(&ztest_vdev_lock);

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	for (uint64_t c = 0; c < rvd->vdev_children &&
	    c < ZTEST_PE_MAX_VDEVS; c++) {
		if (ztest_pe_candidate(rvd->vdev_child[c]))
			cand[ncand++] = c;
	}
	if (ncand == 0) {
		spa_config_exit(spa, SCL_VDEV, FTAG);
		goto out;
	}
	vdev_id = cand[ztest_random(ncand)];
	vd = rvd->vdev_child[vdev_id];
	phys = ((vdev_raidz_t *)vd->vdev_tsd)->vd_physical_width;
	n = ztest_pe_get_table(vd, table, ZTEST_PE_MAX_ENTRIES);
	cur = n != 0 ? table[3 * (n - 1) + 2] :
	    ((vdev_raidz_t *)vd->vdev_tsd)->vd_nparity;
	curw = n != 0 ? table[3 * (n - 1) + 1] : phys;
	last = n != 0 ? table[3 * (n - 1)] : 0;
	maxp = MIN(VDEV_RAIDZ_MAXPARITY, phys - 1);

	/*
	 * Let the last epoch run for a few txgs before the next one, so each
	 * one holds blocks of its own, and keep the table short.
	 */
	if (maxp < 2 || n >= ZTEST_PE_MAX_ENTRIES ||
	    (n > 1 && spa_last_synced_txg(spa) < last + 2)) {
		spa_config_exit(spa, SCL_VDEV, FTAG);
		goto out;
	}

	/*
	 * A parity from 1 to maxp and, half of the time, a width from one
	 * column more than the parity to the vdev's: any layout the table
	 * accepts but the current one.
	 */
	do {
		parity = 1 + ztest_random(maxp);
		width = ztest_random(2) == 0 ? phys :
		    parity + 1 + ztest_random(phys - parity);
	} while (parity == cur && width == curw);
	lowers = parity < ztest_pe_min_parity_all(spa);
	spa_config_exit(spa, SCL_VDEV, FTAG);

	if (lowers && !ztest_pe_quiesce(spa)) {
		if (ztest_opts.zo_verbose >= 3)
			(void) printf("parity epochs: faults not cleared, "
			    "keeping the table of vdev %llu\n",
			    (u_longlong_t)vdev_id);
		goto out;
	}

	error = ztest_pe_store(spa, vdev_id, width, parity,
	    4 + ztest_random(12), &start);
	switch (error) {
	case 0:
	case EBUSY:	/* the config lock stayed busy, next time */
	case ENOENT:	/* the vdev is gone */
	case ENOTSUP:	/* the feature is off, or the vdev was expanded */
		break;
	case ENXIO:	/* more children are missing than the parity */
		if (ztest_opts.zo_verbose >= 3)
			(void) printf("parity epochs: more children missing "
			    "than parity %llu, keeping the table of vdev "
			    "%llu\n", (u_longlong_t)parity,
			    (u_longlong_t)vdev_id);
		break;
	case ENOSPC:
		ztest_record_enospc(FTAG);
		break;
	default:
		fatal(B_FALSE, "appending width %llu parity %llu to the table "
		    "of vdev %llu returned %d", (u_longlong_t)width,
		    (u_longlong_t)parity, (u_longlong_t)vdev_id, error);
	}
out:
	mutex_exit(&ztest_vdev_lock);
}

/*
 * After a pass has imported the pool: every table that was stored before the
 * last kill must have come back from the pool, entry for entry.
 */
static void
ztest_pe_verify(spa_t *spa)
{
	ztest_shared_t *zs = ztest_shared;
	uint64_t table[ZTEST_PE_WORDS];

	if (!ztest_pe_enabled())
		return;

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	for (uint64_t id = 0; id < ZTEST_PE_MAX_VDEVS; id++) {
		uint64_t want = zs->zs_pe_entries[id];
		vdev_t *vd;
		uint64_t got;

		if (want == 0)
			continue;
		vd = vdev_lookup_top(spa, id);
		if (vd == NULL || vd->vdev_ops != &vdev_raidz_ops)
			fatal(B_FALSE, "raidz vdev %llu has gone since it got "
			    "a parity-epoch table", (u_longlong_t)id);
		got = ztest_pe_get_table(vd, table, ZTEST_PE_MAX_ENTRIES);
		if (got < want || memcmp(table, zs->zs_pe_table[id],
		    want * 3 * sizeof (uint64_t)) != 0)
			fatal(B_FALSE, "vdev %llu has %llu parity-epoch "
			    "entries, the first %llu are not the ones stored",
			    (u_longlong_t)id, (u_longlong_t)got,
			    (u_longlong_t)want);
	}
	spa_config_exit(spa, SCL_VDEV, FTAG);
}

void
ztest_device_removal(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	spa_t *spa = ztest_spa;
	vdev_t *vd;
	uint64_t guid;
	int error;

	mutex_enter(&ztest_vdev_lock);

	if (ztest_device_removal_active) {
		mutex_exit(&ztest_vdev_lock);
		return;
	}

	/*
	 * Remove a random top-level vdev and wait for removal to finish.
	 */
	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	vd = vdev_lookup_top(spa, ztest_random_vdev_top(spa, B_FALSE));
	guid = vd->vdev_guid;
	spa_config_exit(spa, SCL_VDEV, FTAG);

	error = spa_vdev_remove(spa, guid, B_FALSE);
	if (error == 0) {
		ztest_device_removal_active = B_TRUE;
		mutex_exit(&ztest_vdev_lock);

		/*
		 * spa->spa_vdev_removal is created in a sync task that
		 * is initiated via dsl_sync_task_nowait(). Since the
		 * task may not run before spa_vdev_remove() returns, we
		 * must wait at least 1 txg to ensure that the removal
		 * struct has been created.
		 */
		txg_wait_synced(spa_get_dsl(spa), 0);

		while (spa->spa_removing_phys.sr_state == DSS_SCANNING)
			txg_wait_synced(spa_get_dsl(spa), 0);
	} else {
		mutex_exit(&ztest_vdev_lock);
		return;
	}

	/*
	 * The pool needs to be scrubbed after completing device removal.
	 * Failure to do so may result in checksum errors due to the
	 * strategy employed by ztest_fault_inject() when selecting which
	 * offset are redundant and can be damaged.
	 */
	error = spa_scan(spa, POOL_SCAN_SCRUB, 0);
	if (error == 0) {
		while (dsl_scan_scrubbing(spa_get_dsl(spa)))
			txg_wait_synced(spa_get_dsl(spa), 0);
	}

	mutex_enter(&ztest_vdev_lock);
	ztest_device_removal_active = B_FALSE;
	mutex_exit(&ztest_vdev_lock);
}

/*
 * Callback function which expands the physical size of the vdev.
 */
static vdev_t *
grow_vdev(vdev_t *vd, void *arg)
{
	spa_t *spa __maybe_unused = vd->vdev_spa;
	size_t *newsize = arg;
	size_t fsize;
	int fd;

	ASSERT3S(spa_config_held(spa, SCL_STATE, RW_READER), ==, SCL_STATE);
	ASSERT(vd->vdev_ops->vdev_op_leaf);

	if ((fd = open(vd->vdev_path, O_RDWR)) == -1)
		return (vd);

	fsize = lseek(fd, 0, SEEK_END);
	VERIFY0(ftruncate(fd, *newsize));

	if (ztest_opts.zo_verbose >= 6) {
		(void) printf("%s grew from %lu to %lu bytes\n",
		    vd->vdev_path, (ulong_t)fsize, (ulong_t)*newsize);
	}
	(void) close(fd);
	return (NULL);
}

/*
 * Callback function which expands a given vdev by calling vdev_online().
 */
static vdev_t *
online_vdev(vdev_t *vd, void *arg)
{
	(void) arg;
	spa_t *spa = vd->vdev_spa;
	uint64_t guid = vd->vdev_guid;
	uint64_t generation = spa->spa_config_generation + 1;
	vdev_state_t newstate = VDEV_STATE_UNKNOWN;
	int error;

	ASSERT3S(spa_config_held(spa, SCL_STATE, RW_READER), ==, SCL_STATE);
	ASSERT(vd->vdev_ops->vdev_op_leaf);

	/* Calling vdev_online will initialize the new metaslabs */
	spa_config_exit(spa, SCL_STATE, spa);
	error = vdev_online(spa, guid, ZFS_ONLINE_EXPAND, &newstate);
	spa_config_enter(spa, SCL_STATE, spa, RW_READER);

	/*
	 * If vdev_online returned an error or the underlying vdev_open
	 * failed then we abort the expand. The only way to know that
	 * vdev_open fails is by checking the returned newstate. vd may
	 * have been freed while the lock was dropped, so an aborted expand
	 * stops the walk with the root vdev instead.
	 */
	if (error || newstate != VDEV_STATE_HEALTHY) {
		if (ztest_opts.zo_verbose >= 5) {
			(void) printf("Unable to expand vdev, state %u, "
			    "error %d\n", newstate, error);
		}
		return (spa->spa_root_vdev);
	}
	ASSERT3U(newstate, ==, VDEV_STATE_HEALTHY);

	/*
	 * Since we dropped the lock we need to ensure that we're
	 * still talking to the original vdev. It's possible this
	 * vdev may have been detached/replaced while we were
	 * trying to online it.
	 */
	if (generation != spa->spa_config_generation) {
		if (ztest_opts.zo_verbose >= 5) {
			(void) printf("vdev configuration has changed, "
			    "guid %"PRIu64", "
			    "expected gen %"PRIu64", got gen %"PRIu64"\n",
			    guid,
			    generation,
			    spa->spa_config_generation);
		}
		return (spa->spa_root_vdev);
	}
	return (NULL);
}

/*
 * Traverse the vdev tree calling the supplied function.
 * We continue to walk the tree until we either have walked all
 * children or we receive a non-NULL return from the callback.
 * If a NULL callback is passed, then we just return back the first
 * leaf vdev we encounter.
 */
static vdev_t *
vdev_walk_tree(vdev_t *vd, vdev_t *(*func)(vdev_t *, void *), void *arg)
{
	uint_t c;

	if (vd->vdev_ops->vdev_op_leaf) {
		if (func == NULL)
			return (vd);
		else
			return (func(vd, arg));
	}

	for (c = 0; c < vd->vdev_children; c++) {
		vdev_t *cvd = vd->vdev_child[c];
		if ((cvd = vdev_walk_tree(cvd, func, arg)) != NULL)
			return (cvd);
	}
	return (NULL);
}

/*
 * Verify that dynamic LUN growth works as expected.
 */
void
ztest_vdev_LUN_growth(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	spa_t *spa = ztest_spa;
	vdev_t *vd, *tvd;
	metaslab_class_t *mc;
	metaslab_group_t *mg;
	size_t psize, newsize;
	uint64_t top;
	uint64_t old_class_space, new_class_space, old_ms_count, new_ms_count;

	mutex_enter(&ztest_checkpoint_lock);
	mutex_enter(&ztest_vdev_lock);
	spa_config_enter(spa, SCL_STATE, spa, RW_READER);

	/*
	 * If there is a vdev removal in progress, it could complete while
	 * we are running, in which case we would not be able to verify
	 * that the metaslab_class space increased (because it decreases
	 * when the device removal completes).
	 */
	if (ztest_device_removal_active) {
		spa_config_exit(spa, SCL_STATE, spa);
		mutex_exit(&ztest_vdev_lock);
		mutex_exit(&ztest_checkpoint_lock);
		return;
	}

	/*
	 * If we are under raidz expansion, the test can failed because the
	 * metaslabs count will not increase immediately after the vdev is
	 * expanded. It will happen only after raidz expansion completion.
	 */
	if (spa->spa_raidz_expand) {
		spa_config_exit(spa, SCL_STATE, spa);
		mutex_exit(&ztest_vdev_lock);
		mutex_exit(&ztest_checkpoint_lock);
		return;
	}

	top = ztest_random_vdev_top(spa, B_TRUE);

	tvd = spa->spa_root_vdev->vdev_child[top];
	mg = tvd->vdev_mg;
	mc = mg->mg_class;
	old_ms_count = tvd->vdev_ms_count;
	old_class_space = metaslab_class_get_space(mc);

	/*
	 * Determine the size of the first leaf vdev associated with
	 * our top-level device.
	 */
	vd = vdev_walk_tree(tvd, NULL, NULL);
	ASSERT3P(vd, !=, NULL);
	ASSERT(vd->vdev_ops->vdev_op_leaf);

	psize = vd->vdev_psize;

	/*
	 * We only try to expand the vdev if it's healthy, less than 4x its
	 * original size, and it has a valid psize.
	 */
	if (tvd->vdev_state != VDEV_STATE_HEALTHY ||
	    psize == 0 || psize >= 4 * ztest_opts.zo_vdev_size) {
		spa_config_exit(spa, SCL_STATE, spa);
		mutex_exit(&ztest_vdev_lock);
		mutex_exit(&ztest_checkpoint_lock);
		return;
	}
	ASSERT3U(psize, >, 0);
	newsize = psize + MAX(psize / 8, SPA_MAXBLOCKSIZE);
	ASSERT3U(newsize, >, psize);

	if (ztest_opts.zo_verbose >= 6) {
		(void) printf("Expanding LUN %s from %lu to %lu\n",
		    vd->vdev_path, (ulong_t)psize, (ulong_t)newsize);
	}

	/*
	 * Growing the vdev is a two step process:
	 *	1). expand the physical size (i.e. relabel)
	 *	2). online the vdev to create the new metaslabs
	 */
	if (vdev_walk_tree(tvd, grow_vdev, &newsize) != NULL ||
	    vdev_walk_tree(tvd, online_vdev, NULL) != NULL ||
	    tvd->vdev_state != VDEV_STATE_HEALTHY) {
		if (ztest_opts.zo_verbose >= 5) {
			(void) printf("Could not expand LUN because "
			    "the vdev configuration changed.\n");
		}
		spa_config_exit(spa, SCL_STATE, spa);
		mutex_exit(&ztest_vdev_lock);
		mutex_exit(&ztest_checkpoint_lock);
		return;
	}

	spa_config_exit(spa, SCL_STATE, spa);

	/*
	 * Expanding the LUN will update the config asynchronously,
	 * thus we must wait for the async thread to complete any
	 * pending tasks before proceeding.
	 */
	for (;;) {
		boolean_t done;
		mutex_enter(&spa->spa_async_lock);
		done = (spa->spa_async_thread == NULL && !spa->spa_async_tasks);
		mutex_exit(&spa->spa_async_lock);
		if (done)
			break;
		txg_wait_synced(spa_get_dsl(spa), 0);
		(void) poll(NULL, 0, 100);
	}

	spa_config_enter(spa, SCL_STATE, spa, RW_READER);

	tvd = spa->spa_root_vdev->vdev_child[top];
	new_ms_count = tvd->vdev_ms_count;
	new_class_space = metaslab_class_get_space(mc);

	if (tvd->vdev_mg != mg || mg->mg_class != mc) {
		if (ztest_opts.zo_verbose >= 5) {
			(void) printf("Could not verify LUN expansion due to "
			    "intervening vdev offline or remove.\n");
		}
		spa_config_exit(spa, SCL_STATE, spa);
		mutex_exit(&ztest_vdev_lock);
		mutex_exit(&ztest_checkpoint_lock);
		return;
	}

	/*
	 * Make sure we were able to grow the vdev.
	 */
	if (new_ms_count <= old_ms_count) {
		fatal(B_FALSE,
		    "LUN expansion failed: ms_count %"PRIu64" < %"PRIu64"\n",
		    old_ms_count, new_ms_count);
	}

	/*
	 * Make sure we were able to grow the pool.
	 */
	if (new_class_space <= old_class_space) {
		fatal(B_FALSE,
		    "LUN expansion failed: class_space %"PRIu64" < %"PRIu64"\n",
		    old_class_space, new_class_space);
	}

	if (ztest_opts.zo_verbose >= 5) {
		char oldnumbuf[NN_NUMBUF_SZ], newnumbuf[NN_NUMBUF_SZ];

		nicenum(old_class_space, oldnumbuf, sizeof (oldnumbuf));
		nicenum(new_class_space, newnumbuf, sizeof (newnumbuf));
		(void) printf("%s grew from %s to %s\n",
		    spa->spa_name, oldnumbuf, newnumbuf);
	}

	spa_config_exit(spa, SCL_STATE, spa);
	mutex_exit(&ztest_vdev_lock);
	mutex_exit(&ztest_checkpoint_lock);
}

/*
 * Verify that dmu_objset_{create,destroy,open,close} work as expected.
 */
static void
ztest_objset_create_cb(objset_t *os, void *arg, cred_t *cr, dmu_tx_t *tx)
{
	(void) arg, (void) cr;

	/*
	 * Create the objects common to all ztest datasets.
	 */
	VERIFY0(zap_create_claim(os, ZTEST_DIROBJ,
	    DMU_OT_ZAP_OTHER, DMU_OT_NONE, 0, tx));
}

static int
ztest_dataset_create_encrypted(char *dsname, uint64_t encryption)
{
	nvlist_t *crypto_args = fnvlist_alloc();
	nvlist_t *props = fnvlist_alloc();
	dsl_crypto_params_t *dcp;

	fnvlist_add_uint64(props,
	    zfs_prop_to_name(ZFS_PROP_ENCRYPTION), encryption);
	fnvlist_add_uint8_array(crypto_args, "wkeydata",
	    (uint8_t *)ztest_wkeydata, WRAPPING_KEY_LEN);

	/*
	 * These parameters aren't really used by the kernel. They are simply
	 * stored so that userspace knows how to load the wrapping key.
	 */
	fnvlist_add_uint64(props,
	    zfs_prop_to_name(ZFS_PROP_KEYFORMAT), ZFS_KEYFORMAT_RAW);
	fnvlist_add_string(props,
	    zfs_prop_to_name(ZFS_PROP_KEYLOCATION), "prompt");
	fnvlist_add_uint64(props,
	    zfs_prop_to_name(ZFS_PROP_PBKDF2_SALT), 0ULL);
	fnvlist_add_uint64(props,
	    zfs_prop_to_name(ZFS_PROP_PBKDF2_ITERS), 0ULL);

	VERIFY0(dsl_crypto_params_create_nvlist(DCP_CMD_NONE, props,
	    crypto_args, &dcp));

	/*
	 * Cycle through all available encryption implementations to verify
	 * interoperability.
	 */
	VERIFY0(gcm_impl_set("cycle"));
	VERIFY0(aes_impl_set("cycle"));

	fnvlist_free(crypto_args);
	fnvlist_free(props);

	int err = dmu_objset_create(dsname, DMU_OST_OTHER, 0, dcp,
	    ztest_objset_create_cb, NULL);
	dsl_crypto_params_free(dcp, !!err);
	return (err);
}

static int
ztest_dataset_create(char *dsname)
{
	int err;
	uint64_t rand;

	/*
	 * 50% of the time, we create encrypted datasets
	 * using a random cipher suite and a hard-coded
	 * wrapping key.
	 */
	rand = ztest_random(2);
	if (rand != 0) {
		/* slight bias towards the default cipher suite */
		rand = ztest_random(ZIO_CRYPT_FUNCTIONS);
		if (rand < ZIO_CRYPT_AES_128_CCM)
			rand = ZIO_CRYPT_ON;
		err = ztest_dataset_create_encrypted(dsname, rand);
	} else {
		err = dmu_objset_create(dsname, DMU_OST_OTHER, 0, NULL,
		    ztest_objset_create_cb, NULL);
	}

	rand = ztest_random(100);
	if (err || rand < 80)
		return (err);

	if (ztest_opts.zo_verbose >= 5)
		(void) printf("Setting dataset %s to sync always\n", dsname);
	return (ztest_dsl_prop_set_uint64(dsname, ZFS_PROP_SYNC,
	    ZFS_SYNC_ALWAYS, B_FALSE));
}

static int
ztest_objset_destroy_cb(const char *name, void *arg)
{
	(void) arg;
	objset_t *os;
	dmu_object_info_t doi;
	int error;

	/*
	 * Verify that the dataset contains a directory object.
	 */
	VERIFY0(ztest_dmu_objset_own(name, DMU_OST_OTHER, B_TRUE,
	    B_TRUE, FTAG, &os));
	error = dmu_object_info(os, ZTEST_DIROBJ, &doi);
	if (error != ENOENT) {
		/* We could have crashed in the middle of destroying it */
		ASSERT0(error);
		ASSERT3U(doi.doi_type, ==, DMU_OT_ZAP_OTHER);
		ASSERT3S(doi.doi_physical_blocks_512, >=, 0);
	}
	dmu_objset_disown(os, B_TRUE, FTAG);

	/*
	 * Destroy the dataset.
	 */
	if (strchr(name, '@') != NULL) {
		error = dsl_destroy_snapshot(name, B_TRUE);
		if (error != ECHRNG) {
			/*
			 * The program was executed, but encountered a runtime
			 * error, such as insufficient slop, or a hold on the
			 * dataset.
			 */
			ASSERT0(error);
		}
	} else {
		error = dsl_destroy_head(name);
		if (error == ENOSPC) {
			/* There could be checkpoint or insufficient slop */
			ztest_record_enospc(FTAG);
		} else if (error != EBUSY) {
			/* There could be a hold on this dataset */
			ASSERT0(error);
		}
	}
	return (0);
}

static boolean_t
ztest_snapshot_create(char *osname, uint64_t id)
{
	char snapname[ZFS_MAX_DATASET_NAME_LEN];
	int error;

	(void) snprintf(snapname, sizeof (snapname), "%"PRIu64"", id);

	error = dmu_objset_snapshot_one(osname, snapname);
	if (error == ENOSPC) {
		ztest_record_enospc(FTAG);
		return (B_FALSE);
	}
	if (error != 0 && error != EEXIST && error != ECHRNG) {
		fatal(B_FALSE, "ztest_snapshot_create(%s@%s) = %d", osname,
		    snapname, error);
	}
	return (B_TRUE);
}

static boolean_t
ztest_snapshot_destroy(char *osname, uint64_t id)
{
	char snapname[ZFS_MAX_DATASET_NAME_LEN];
	int error;

	(void) snprintf(snapname, sizeof (snapname), "%s@%"PRIu64"",
	    osname, id);

	error = dsl_destroy_snapshot(snapname, B_FALSE);
	if (error != 0 && error != ENOENT && error != ECHRNG)
		fatal(B_FALSE, "ztest_snapshot_destroy(%s) = %d",
		    snapname, error);
	return (B_TRUE);
}

void
ztest_dmu_objset_create_destroy(ztest_ds_t *zd, uint64_t id)
{
	(void) zd;
	ztest_ds_t *zdtmp;
	int iters;
	int error;
	objset_t *os, *os2;
	char name[ZFS_MAX_DATASET_NAME_LEN];
	zilog_t *zilog;
	int i;

	zdtmp = kmem_alloc(sizeof (ztest_ds_t), KM_SLEEP);

	(void) pthread_rwlock_rdlock(&ztest_name_lock);

	(void) snprintf(name, sizeof (name), "%s/temp_%"PRIu64"",
	    ztest_opts.zo_pool, id);

	/*
	 * If this dataset exists from a previous run, process its replay log
	 * half of the time.  If we don't replay it, then dsl_destroy_head()
	 * (invoked from ztest_objset_destroy_cb()) should just throw it away.
	 */
	if (ztest_random(2) == 0 &&
	    ztest_dmu_objset_own(name, DMU_OST_OTHER, B_FALSE,
	    B_TRUE, FTAG, &os) == 0) {
		ztest_zd_init(zdtmp, NULL, os);
		zil_replay(os, zdtmp, ztest_replay_vector);
		ztest_zd_fini(zdtmp);
		dmu_objset_disown(os, B_TRUE, FTAG);
	}

	/*
	 * There may be an old instance of the dataset we're about to
	 * create lying around from a previous run.  If so, destroy it
	 * and all of its snapshots.
	 */
	(void) dmu_objset_find(name, ztest_objset_destroy_cb, NULL,
	    DS_FIND_CHILDREN | DS_FIND_SNAPSHOTS);

	/*
	 * Verify that the destroyed dataset is no longer in the namespace.
	 * It may still be present if the destroy above fails with ENOSPC.
	 */
	error = ztest_dmu_objset_own(name, DMU_OST_OTHER, B_TRUE, B_TRUE,
	    FTAG, &os);
	if (error == 0) {
		dmu_objset_disown(os, B_TRUE, FTAG);
		ztest_record_enospc(FTAG);
		goto out;
	}
	VERIFY3U(ENOENT, ==, error);

	/*
	 * Verify that we can create a new dataset.
	 */
	error = ztest_dataset_create(name);
	if (error) {
		if (error == ENOSPC) {
			ztest_record_enospc(FTAG);
			goto out;
		}
		fatal(B_FALSE, "dmu_objset_create(%s) = %d", name, error);
	}

	VERIFY0(ztest_dmu_objset_own(name, DMU_OST_OTHER, B_FALSE, B_TRUE,
	    FTAG, &os));

	ztest_zd_init(zdtmp, NULL, os);

	/*
	 * Open the intent log for it.
	 */
	zilog = zil_open(os, ztest_get_data, NULL);

	/*
	 * Put some objects in there, do a little I/O to them,
	 * and randomly take a couple of snapshots along the way.
	 */
	iters = ztest_random(5);
	for (i = 0; i < iters; i++) {
		ztest_dmu_object_alloc_free(zdtmp, id);
		if (ztest_random(iters) == 0)
			(void) ztest_snapshot_create(name, i);
	}

	/*
	 * Verify that we cannot create an existing dataset.
	 */
	VERIFY3U(EEXIST, ==,
	    dmu_objset_create(name, DMU_OST_OTHER, 0, NULL, NULL, NULL));

	/*
	 * Verify that we can hold an objset that is also owned.
	 */
	VERIFY0(dmu_objset_hold(name, FTAG, &os2));
	dmu_objset_rele(os2, FTAG);

	/*
	 * Verify that we cannot own an objset that is already owned.
	 */
	VERIFY3U(EBUSY, ==, ztest_dmu_objset_own(name, DMU_OST_OTHER,
	    B_FALSE, B_TRUE, FTAG, &os2));

	zil_close(zilog);
	dmu_objset_disown(os, B_TRUE, FTAG);
	ztest_zd_fini(zdtmp);
out:
	(void) pthread_rwlock_unlock(&ztest_name_lock);

	kmem_free(zdtmp, sizeof (ztest_ds_t));
}

/*
 * Verify that dmu_snapshot_{create,destroy,open,close} work as expected.
 */
void
ztest_dmu_snapshot_create_destroy(ztest_ds_t *zd, uint64_t id)
{
	(void) pthread_rwlock_rdlock(&ztest_name_lock);
	(void) ztest_snapshot_destroy(zd->zd_name, id);
	(void) ztest_snapshot_create(zd->zd_name, id);
	(void) pthread_rwlock_unlock(&ztest_name_lock);
}

/*
 * Cleanup non-standard snapshots and clones.
 */
static void
ztest_dsl_dataset_cleanup(char *osname, uint64_t id)
{
	char *snap1name;
	char *clone1name;
	char *snap2name;
	char *clone2name;
	char *snap3name;
	int error;

	snap1name  = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);
	clone1name = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);
	snap2name  = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);
	clone2name = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);
	snap3name  = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);

	(void) snprintf(snap1name, ZFS_MAX_DATASET_NAME_LEN, "%s@s1_%"PRIu64"",
	    osname, id);
	(void) snprintf(clone1name, ZFS_MAX_DATASET_NAME_LEN, "%s/c1_%"PRIu64"",
	    osname, id);
	(void) snprintf(snap2name, ZFS_MAX_DATASET_NAME_LEN, "%s@s2_%"PRIu64"",
	    clone1name, id);
	(void) snprintf(clone2name, ZFS_MAX_DATASET_NAME_LEN, "%s/c2_%"PRIu64"",
	    osname, id);
	(void) snprintf(snap3name, ZFS_MAX_DATASET_NAME_LEN, "%s@s3_%"PRIu64"",
	    clone1name, id);

	error = dsl_destroy_head(clone2name);
	if (error && error != ENOENT)
		fatal(B_FALSE, "dsl_destroy_head(%s) = %d", clone2name, error);
	error = dsl_destroy_snapshot(snap3name, B_FALSE);
	if (error && error != ENOENT)
		fatal(B_FALSE, "dsl_destroy_snapshot(%s) = %d",
		    snap3name, error);
	error = dsl_destroy_snapshot(snap2name, B_FALSE);
	if (error && error != ENOENT)
		fatal(B_FALSE, "dsl_destroy_snapshot(%s) = %d",
		    snap2name, error);
	error = dsl_destroy_head(clone1name);
	if (error && error != ENOENT)
		fatal(B_FALSE, "dsl_destroy_head(%s) = %d", clone1name, error);
	error = dsl_destroy_snapshot(snap1name, B_FALSE);
	if (error && error != ENOENT)
		fatal(B_FALSE, "dsl_destroy_snapshot(%s) = %d",
		    snap1name, error);

	kmem_free(snap1name, ZFS_MAX_DATASET_NAME_LEN);
	kmem_free(clone1name, ZFS_MAX_DATASET_NAME_LEN);
	kmem_free(snap2name, ZFS_MAX_DATASET_NAME_LEN);
	kmem_free(clone2name, ZFS_MAX_DATASET_NAME_LEN);
	kmem_free(snap3name, ZFS_MAX_DATASET_NAME_LEN);
}

/*
 * Verify dsl_dataset_promote handles EBUSY
 */
void
ztest_dsl_dataset_promote_busy(ztest_ds_t *zd, uint64_t id)
{
	objset_t *os;
	char *snap1name;
	char *clone1name;
	char *snap2name;
	char *clone2name;
	char *snap3name;
	char *osname = zd->zd_name;
	int error;

	snap1name  = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);
	clone1name = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);
	snap2name  = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);
	clone2name = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);
	snap3name  = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);

	(void) pthread_rwlock_rdlock(&ztest_name_lock);

	ztest_dsl_dataset_cleanup(osname, id);

	(void) snprintf(snap1name, ZFS_MAX_DATASET_NAME_LEN, "%s@s1_%"PRIu64"",
	    osname, id);
	(void) snprintf(clone1name, ZFS_MAX_DATASET_NAME_LEN, "%s/c1_%"PRIu64"",
	    osname, id);
	(void) snprintf(snap2name, ZFS_MAX_DATASET_NAME_LEN, "%s@s2_%"PRIu64"",
	    clone1name, id);
	(void) snprintf(clone2name, ZFS_MAX_DATASET_NAME_LEN, "%s/c2_%"PRIu64"",
	    osname, id);
	(void) snprintf(snap3name, ZFS_MAX_DATASET_NAME_LEN, "%s@s3_%"PRIu64"",
	    clone1name, id);

	error = dmu_objset_snapshot_one(osname, strchr(snap1name, '@') + 1);
	if (error && error != EEXIST) {
		if (error == ENOSPC) {
			ztest_record_enospc(FTAG);
			goto out;
		}
		fatal(B_FALSE, "dmu_take_snapshot(%s) = %d", snap1name, error);
	}

	error = dsl_dataset_clone(clone1name, snap1name);
	if (error) {
		if (error == ENOSPC) {
			ztest_record_enospc(FTAG);
			goto out;
		}
		fatal(B_FALSE, "dmu_objset_create(%s) = %d", clone1name, error);
	}

	error = dmu_objset_snapshot_one(clone1name, strchr(snap2name, '@') + 1);
	if (error && error != EEXIST) {
		if (error == ENOSPC) {
			ztest_record_enospc(FTAG);
			goto out;
		}
		fatal(B_FALSE, "dmu_open_snapshot(%s) = %d", snap2name, error);
	}

	error = dmu_objset_snapshot_one(clone1name, strchr(snap3name, '@') + 1);
	if (error && error != EEXIST) {
		if (error == ENOSPC) {
			ztest_record_enospc(FTAG);
			goto out;
		}
		fatal(B_FALSE, "dmu_open_snapshot(%s) = %d", snap3name, error);
	}

	error = dsl_dataset_clone(clone2name, snap3name);
	if (error) {
		if (error == ENOSPC) {
			ztest_record_enospc(FTAG);
			goto out;
		}
		fatal(B_FALSE, "dmu_objset_create(%s) = %d", clone2name, error);
	}

	error = ztest_dmu_objset_own(snap2name, DMU_OST_ANY, B_TRUE, B_TRUE,
	    FTAG, &os);
	if (error)
		fatal(B_FALSE, "dmu_objset_own(%s) = %d", snap2name, error);
	error = dsl_dataset_promote(clone2name, NULL);
	if (error == ENOSPC) {
		dmu_objset_disown(os, B_TRUE, FTAG);
		ztest_record_enospc(FTAG);
		goto out;
	}
	if (error != EBUSY)
		fatal(B_FALSE, "dsl_dataset_promote(%s), %d, not EBUSY",
		    clone2name, error);
	dmu_objset_disown(os, B_TRUE, FTAG);

out:
	ztest_dsl_dataset_cleanup(osname, id);

	(void) pthread_rwlock_unlock(&ztest_name_lock);

	kmem_free(snap1name, ZFS_MAX_DATASET_NAME_LEN);
	kmem_free(clone1name, ZFS_MAX_DATASET_NAME_LEN);
	kmem_free(snap2name, ZFS_MAX_DATASET_NAME_LEN);
	kmem_free(clone2name, ZFS_MAX_DATASET_NAME_LEN);
	kmem_free(snap3name, ZFS_MAX_DATASET_NAME_LEN);
}

#undef OD_ARRAY_SIZE
#define	OD_ARRAY_SIZE	4

/*
 * Verify that dmu_object_{alloc,free} work as expected.
 */
void
ztest_dmu_object_alloc_free(ztest_ds_t *zd, uint64_t id)
{
	ztest_od_t *od;
	int batchsize;
	int size;
	int b;

	size = sizeof (ztest_od_t) * OD_ARRAY_SIZE;
	od = kmem_alloc(size, KM_SLEEP);
	batchsize = OD_ARRAY_SIZE;

	for (b = 0; b < batchsize; b++)
		ztest_od_init(od + b, id, FTAG, b, DMU_OT_UINT64_OTHER,
		    0, 0, 0);

	/*
	 * Destroy the previous batch of objects, create a new batch,
	 * and do some I/O on the new objects.
	 */
	if (ztest_object_init(zd, od, size, B_TRUE) != 0) {
		zd->zd_od = NULL;
		kmem_free(od, size);
		return;
	}

	while (ztest_random(4 * batchsize) != 0)
		ztest_io(zd, od[ztest_random(batchsize)].od_object,
		    ztest_random(ZTEST_RANGE_LOCKS) << SPA_MAXBLOCKSHIFT);

	kmem_free(od, size);
}

/*
 * Rewind the global allocator to verify object allocation backfilling.
 */
void
ztest_dmu_object_next_chunk(ztest_ds_t *zd, uint64_t id)
{
	(void) id;
	objset_t *os = zd->zd_os;
	uint_t dnodes_per_chunk = 1 << dmu_object_alloc_chunk_shift;
	uint64_t object;

	/*
	 * Rewind the global allocator randomly back to a lower object number
	 * to force backfilling and reclamation of recently freed dnodes.
	 */
	mutex_enter(&os->os_obj_lock);
	object = ztest_random(os->os_obj_next_chunk);
	os->os_obj_next_chunk = P2ALIGN_TYPED(object, dnodes_per_chunk,
	    uint64_t);
	mutex_exit(&os->os_obj_lock);
}

#undef OD_ARRAY_SIZE
#define	OD_ARRAY_SIZE	2

/*
 * Verify that dmu_{read,write} work as expected.
 */
void
ztest_dmu_read_write(ztest_ds_t *zd, uint64_t id)
{
	int size;
	ztest_od_t *od;

	objset_t *os = zd->zd_os;
	size = sizeof (ztest_od_t) * OD_ARRAY_SIZE;
	od = kmem_alloc(size, KM_SLEEP);
	dmu_tx_t *tx;
	int freeit, error;
	uint64_t i, n, s, txg;
	bufwad_t *packbuf, *bigbuf, *pack, *bigH, *bigT;
	uint64_t packobj, packoff, packsize, bigobj, bigoff, bigsize;
	uint64_t chunksize = (1000 + ztest_random(1000)) * sizeof (uint64_t);
	uint64_t regions = 997;
	uint64_t stride = 123456789ULL;
	uint64_t width = 40;
	int free_percent = 5;
	dmu_flags_t dmu_read_flags = DMU_READ_PREFETCH;

	/*
	 * We will randomly set when to do O_DIRECT on a read.
	 */
	if (ztest_random(4) == 0)
		dmu_read_flags |= DMU_DIRECTIO;

	/*
	 * This test uses two objects, packobj and bigobj, that are always
	 * updated together (i.e. in the same tx) so that their contents are
	 * in sync and can be compared.  Their contents relate to each other
	 * in a simple way: packobj is a dense array of 'bufwad' structures,
	 * while bigobj is a sparse array of the same bufwads.  Specifically,
	 * for any index n, there are three bufwads that should be identical:
	 *
	 *	packobj, at offset n * sizeof (bufwad_t)
	 *	bigobj, at the head of the nth chunk
	 *	bigobj, at the tail of the nth chunk
	 *
	 * The chunk size is arbitrary. It doesn't have to be a power of two,
	 * and it doesn't have any relation to the object blocksize.
	 * The only requirement is that it can hold at least two bufwads.
	 *
	 * Normally, we write the bufwad to each of these locations.
	 * However, free_percent of the time we instead write zeroes to
	 * packobj and perform a dmu_free_range() on bigobj.  By comparing
	 * bigobj to packobj, we can verify that the DMU is correctly
	 * tracking which parts of an object are allocated and free,
	 * and that the contents of the allocated blocks are correct.
	 */

	/*
	 * Read the directory info.  If it's the first time, set things up.
	 */
	ztest_od_init(od, id, FTAG, 0, DMU_OT_UINT64_OTHER, 0, 0, chunksize);
	ztest_od_init(od + 1, id, FTAG, 1, DMU_OT_UINT64_OTHER, 0, 0,
	    chunksize);

	if (ztest_object_init(zd, od, size, B_FALSE) != 0) {
		kmem_free(od, size);
		return;
	}

	bigobj = od[0].od_object;
	packobj = od[1].od_object;
	chunksize = od[0].od_gen;
	ASSERT3U(chunksize, ==, od[1].od_gen);

	/*
	 * Prefetch a random chunk of the big object.
	 * Our aim here is to get some async reads in flight
	 * for blocks that we may free below; the DMU should
	 * handle this race correctly.
	 */
	n = ztest_random(regions) * stride + ztest_random(width);
	s = 1 + ztest_random(2 * width - 1);
	dmu_prefetch(os, bigobj, 0, n * chunksize, s * chunksize,
	    ZIO_PRIORITY_SYNC_READ);

	/*
	 * Pick a random index and compute the offsets into packobj and bigobj.
	 */
	n = ztest_random(regions) * stride + ztest_random(width);
	s = 1 + ztest_random(width - 1);

	packoff = n * sizeof (bufwad_t);
	packsize = s * sizeof (bufwad_t);

	bigoff = n * chunksize;
	bigsize = s * chunksize;

	packbuf = kmem_alloc(packsize, KM_SLEEP);
	bigbuf = kmem_alloc(bigsize, KM_SLEEP);

	/*
	 * free_percent of the time, free a range of bigobj rather than
	 * overwriting it.
	 */
	freeit = (ztest_random(100) < free_percent);

	/*
	 * Read the current contents of our objects.
	 */
	error = dmu_read(os, packobj, packoff, packsize, packbuf,
	    dmu_read_flags);
	ASSERT0(error);
	error = dmu_read(os, bigobj, bigoff, bigsize, bigbuf,
	    dmu_read_flags);
	ASSERT0(error);

	/*
	 * Get a tx for the mods to both packobj and bigobj.
	 */
	tx = dmu_tx_create(os);

	dmu_tx_hold_write(tx, packobj, packoff, packsize);

	if (freeit)
		dmu_tx_hold_free(tx, bigobj, bigoff, bigsize);
	else
		dmu_tx_hold_write(tx, bigobj, bigoff, bigsize);

	/* This accounts for setting the checksum/compression. */
	dmu_tx_hold_bonus(tx, bigobj);

	txg = ztest_tx_assign(tx, DMU_TX_MIGHTWAIT, FTAG);
	if (txg == 0) {
		kmem_free(packbuf, packsize);
		kmem_free(bigbuf, bigsize);
		kmem_free(od, size);
		return;
	}

	enum zio_checksum cksum;
	do {
		cksum = (enum zio_checksum)
		    ztest_random_dsl_prop(ZFS_PROP_CHECKSUM);
	} while (cksum >= ZIO_CHECKSUM_LEGACY_FUNCTIONS);
	dmu_object_set_checksum(os, bigobj, cksum, tx);

	enum zio_compress comp;
	do {
		comp = (enum zio_compress)
		    ztest_random_dsl_prop(ZFS_PROP_COMPRESSION);
	} while (comp >= ZIO_COMPRESS_LEGACY_FUNCTIONS);
	dmu_object_set_compress(os, bigobj, comp, tx);

	/*
	 * For each index from n to n + s, verify that the existing bufwad
	 * in packobj matches the bufwads at the head and tail of the
	 * corresponding chunk in bigobj.  Then update all three bufwads
	 * with the new values we want to write out.
	 */
	for (i = 0; i < s; i++) {
		/* LINTED */
		pack = (bufwad_t *)((char *)packbuf + i * sizeof (bufwad_t));
		/* LINTED */
		bigH = (bufwad_t *)((char *)bigbuf + i * chunksize);
		/* LINTED */
		bigT = (bufwad_t *)((char *)bigH + chunksize) - 1;

		ASSERT3U((uintptr_t)bigH - (uintptr_t)bigbuf, <, bigsize);
		ASSERT3U((uintptr_t)bigT - (uintptr_t)bigbuf, <, bigsize);

		if (pack->bw_txg > txg)
			fatal(B_FALSE,
			    "future leak: got %"PRIx64", open txg is %"PRIx64"",
			    pack->bw_txg, txg);

		if (pack->bw_data != 0 && pack->bw_index != n + i)
			fatal(B_FALSE, "wrong index: "
			    "got %"PRIx64", wanted %"PRIx64"+%"PRIx64"",
			    pack->bw_index, n, i);

		if (memcmp(pack, bigH, sizeof (bufwad_t)) != 0)
			fatal(B_FALSE, "pack/bigH mismatch in %p/%p",
			    pack, bigH);

		if (memcmp(pack, bigT, sizeof (bufwad_t)) != 0)
			fatal(B_FALSE, "pack/bigT mismatch in %p/%p",
			    pack, bigT);

		if (freeit) {
			memset(pack, 0, sizeof (bufwad_t));
		} else {
			pack->bw_index = n + i;
			pack->bw_txg = txg;
			pack->bw_data = 1 + ztest_random(-2ULL);
		}
		*bigH = *pack;
		*bigT = *pack;
	}

	/*
	 * We've verified all the old bufwads, and made new ones.
	 * Now write them out.
	 */
	dmu_write(os, packobj, packoff, packsize, packbuf, tx,
	    DMU_READ_PREFETCH);

	if (freeit) {
		if (ztest_opts.zo_verbose >= 7) {
			(void) printf("freeing offset %"PRIx64" size %"PRIx64""
			    " txg %"PRIx64"\n",
			    bigoff, bigsize, txg);
		}
		VERIFY0(dmu_free_range(os, bigobj, bigoff, bigsize, tx));
	} else {
		if (ztest_opts.zo_verbose >= 7) {
			(void) printf("writing offset %"PRIx64" size %"PRIx64""
			    " txg %"PRIx64"\n",
			    bigoff, bigsize, txg);
		}
		dmu_write(os, bigobj, bigoff, bigsize, bigbuf, tx,
		    DMU_READ_PREFETCH);
	}

	dmu_tx_commit(tx);

	/*
	 * Sanity check the stuff we just wrote.
	 */
	{
		void *packcheck = kmem_alloc(packsize, KM_SLEEP);
		void *bigcheck = kmem_alloc(bigsize, KM_SLEEP);

		VERIFY0(dmu_read(os, packobj, packoff,
		    packsize, packcheck, dmu_read_flags));
		VERIFY0(dmu_read(os, bigobj, bigoff,
		    bigsize, bigcheck, dmu_read_flags));

		ASSERT0(memcmp(packbuf, packcheck, packsize));
		ASSERT0(memcmp(bigbuf, bigcheck, bigsize));

		kmem_free(packcheck, packsize);
		kmem_free(bigcheck, bigsize);
	}

	kmem_free(packbuf, packsize);
	kmem_free(bigbuf, bigsize);
	kmem_free(od, size);
}

static void
compare_and_update_pbbufs(uint64_t s, bufwad_t *packbuf, bufwad_t *bigbuf,
    uint64_t bigsize, uint64_t n, uint64_t chunksize, uint64_t txg)
{
	uint64_t i;
	bufwad_t *pack;
	bufwad_t *bigH;
	bufwad_t *bigT;

	/*
	 * For each index from n to n + s, verify that the existing bufwad
	 * in packobj matches the bufwads at the head and tail of the
	 * corresponding chunk in bigobj.  Then update all three bufwads
	 * with the new values we want to write out.
	 */
	for (i = 0; i < s; i++) {
		/* LINTED */
		pack = (bufwad_t *)((char *)packbuf + i * sizeof (bufwad_t));
		/* LINTED */
		bigH = (bufwad_t *)((char *)bigbuf + i * chunksize);
		/* LINTED */
		bigT = (bufwad_t *)((char *)bigH + chunksize) - 1;

		ASSERT3U((uintptr_t)bigH - (uintptr_t)bigbuf, <, bigsize);
		ASSERT3U((uintptr_t)bigT - (uintptr_t)bigbuf, <, bigsize);

		if (pack->bw_txg > txg)
			fatal(B_FALSE,
			    "future leak: got %"PRIx64", open txg is %"PRIx64"",
			    pack->bw_txg, txg);

		if (pack->bw_data != 0 && pack->bw_index != n + i)
			fatal(B_FALSE, "wrong index: "
			    "got %"PRIx64", wanted %"PRIx64"+%"PRIx64"",
			    pack->bw_index, n, i);

		if (memcmp(pack, bigH, sizeof (bufwad_t)) != 0)
			fatal(B_FALSE, "pack/bigH mismatch in %p/%p",
			    pack, bigH);

		if (memcmp(pack, bigT, sizeof (bufwad_t)) != 0)
			fatal(B_FALSE, "pack/bigT mismatch in %p/%p",
			    pack, bigT);

		pack->bw_index = n + i;
		pack->bw_txg = txg;
		pack->bw_data = 1 + ztest_random(-2ULL);

		*bigH = *pack;
		*bigT = *pack;
	}
}

#undef OD_ARRAY_SIZE
#define	OD_ARRAY_SIZE	2

void
ztest_dmu_read_write_zcopy(ztest_ds_t *zd, uint64_t id)
{
	objset_t *os = zd->zd_os;
	ztest_od_t *od;
	dmu_tx_t *tx;
	uint64_t i;
	int error;
	int size;
	uint64_t n, s, txg;
	bufwad_t *packbuf, *bigbuf;
	uint64_t packobj, packoff, packsize, bigobj, bigoff, bigsize;
	uint64_t blocksize = ztest_random_blocksize();
	uint64_t chunksize = blocksize;
	uint64_t regions = 997;
	uint64_t stride = 123456789ULL;
	uint64_t width = 9;
	dmu_buf_t *bonus_db;
	arc_buf_t **bigbuf_arcbufs;
	dmu_object_info_t doi;
	uint32_t dmu_read_flags = DMU_READ_PREFETCH;

	/*
	 * We will randomly set when to do O_DIRECT on a read.
	 */
	if (ztest_random(4) == 0)
		dmu_read_flags |= DMU_DIRECTIO;

	size = sizeof (ztest_od_t) * OD_ARRAY_SIZE;
	od = kmem_alloc(size, KM_SLEEP);

	/*
	 * This test uses two objects, packobj and bigobj, that are always
	 * updated together (i.e. in the same tx) so that their contents are
	 * in sync and can be compared.  Their contents relate to each other
	 * in a simple way: packobj is a dense array of 'bufwad' structures,
	 * while bigobj is a sparse array of the same bufwads.  Specifically,
	 * for any index n, there are three bufwads that should be identical:
	 *
	 *	packobj, at offset n * sizeof (bufwad_t)
	 *	bigobj, at the head of the nth chunk
	 *	bigobj, at the tail of the nth chunk
	 *
	 * The chunk size is set equal to bigobj block size so that
	 * dmu_assign_arcbuf_by_dbuf() can be tested for object updates.
	 */

	/*
	 * Read the directory info.  If it's the first time, set things up.
	 */
	ztest_od_init(od, id, FTAG, 0, DMU_OT_UINT64_OTHER, blocksize, 0, 0);
	ztest_od_init(od + 1, id, FTAG, 1, DMU_OT_UINT64_OTHER, 0, 0,
	    chunksize);


	if (ztest_object_init(zd, od, size, B_FALSE) != 0) {
		kmem_free(od, size);
		return;
	}

	bigobj = od[0].od_object;
	packobj = od[1].od_object;
	blocksize = od[0].od_blocksize;
	chunksize = blocksize;
	ASSERT3U(chunksize, ==, od[1].od_gen);

	VERIFY0(dmu_object_info(os, bigobj, &doi));
	VERIFY(ISP2(doi.doi_data_block_size));
	VERIFY3U(chunksize, ==, doi.doi_data_block_size);
	VERIFY3U(chunksize, >=, 2 * sizeof (bufwad_t));

	/*
	 * Pick a random index and compute the offsets into packobj and bigobj.
	 */
	n = ztest_random(regions) * stride + ztest_random(width);
	s = 1 + ztest_random(width - 1);

	packoff = n * sizeof (bufwad_t);
	packsize = s * sizeof (bufwad_t);

	bigoff = n * chunksize;
	bigsize = s * chunksize;

	packbuf = kmem_zalloc(packsize, KM_SLEEP);
	bigbuf = kmem_zalloc(bigsize, KM_SLEEP);

	VERIFY0(dmu_bonus_hold(os, bigobj, FTAG, &bonus_db));

	bigbuf_arcbufs = kmem_zalloc(2 * s * sizeof (arc_buf_t *), KM_SLEEP);

	/*
	 * Iteration 0 test zcopy for DB_UNCACHED dbufs.
	 * Iteration 1 test zcopy to already referenced dbufs.
	 * Iteration 2 test zcopy to dirty dbuf in the same txg.
	 * Iteration 3 test zcopy to dbuf dirty in previous txg.
	 * Iteration 4 test zcopy when dbuf is no longer dirty.
	 * Iteration 5 test zcopy when it can't be done.
	 * Iteration 6 one more zcopy write.
	 */
	for (i = 0; i < 7; i++) {
		uint64_t j;
		uint64_t off;

		/*
		 * In iteration 5 (i == 5) use arcbufs
		 * that don't match bigobj blksz to test
		 * dmu_assign_arcbuf_by_dbuf() when it can't directly
		 * assign an arcbuf to a dbuf.
		 */
		for (j = 0; j < s; j++) {
			if (i != 5 || chunksize < (SPA_MINBLOCKSIZE * 2)) {
				bigbuf_arcbufs[j] =
				    dmu_request_arcbuf(bonus_db, chunksize);
			} else {
				bigbuf_arcbufs[2 * j] =
				    dmu_request_arcbuf(bonus_db, chunksize / 2);
				bigbuf_arcbufs[2 * j + 1] =
				    dmu_request_arcbuf(bonus_db, chunksize / 2);
			}
		}

		/*
		 * Get a tx for the mods to both packobj and bigobj.
		 */
		tx = dmu_tx_create(os);

		dmu_tx_hold_write(tx, packobj, packoff, packsize);
		dmu_tx_hold_write(tx, bigobj, bigoff, bigsize);

		txg = ztest_tx_assign(tx, DMU_TX_MIGHTWAIT, FTAG);
		if (txg == 0) {
			kmem_free(packbuf, packsize);
			kmem_free(bigbuf, bigsize);
			for (j = 0; j < s; j++) {
				if (i != 5 ||
				    chunksize < (SPA_MINBLOCKSIZE * 2)) {
					dmu_return_arcbuf(bigbuf_arcbufs[j]);
				} else {
					dmu_return_arcbuf(
					    bigbuf_arcbufs[2 * j]);
					dmu_return_arcbuf(
					    bigbuf_arcbufs[2 * j + 1]);
				}
			}
			kmem_free(bigbuf_arcbufs, 2 * s * sizeof (arc_buf_t *));
			kmem_free(od, size);
			dmu_buf_rele(bonus_db, FTAG);
			return;
		}

		/*
		 * 50% of the time don't read objects in the 1st iteration to
		 * test dmu_assign_arcbuf_by_dbuf() for the case when there are
		 * no existing dbufs for the specified offsets.
		 */
		if (i != 0 || ztest_random(2) != 0) {
			error = dmu_read(os, packobj, packoff,
			    packsize, packbuf, dmu_read_flags);
			ASSERT0(error);
			error = dmu_read(os, bigobj, bigoff, bigsize,
			    bigbuf, dmu_read_flags);
			ASSERT0(error);
		}
		compare_and_update_pbbufs(s, packbuf, bigbuf, bigsize,
		    n, chunksize, txg);

		/*
		 * We've verified all the old bufwads, and made new ones.
		 * Now write them out.
		 */
		dmu_write(os, packobj, packoff, packsize, packbuf, tx,
		    DMU_READ_PREFETCH);
		if (ztest_opts.zo_verbose >= 7) {
			(void) printf("writing offset %"PRIx64" size %"PRIx64""
			    " txg %"PRIx64"\n",
			    bigoff, bigsize, txg);
		}
		for (off = bigoff, j = 0; j < s; j++, off += chunksize) {
			dmu_buf_t *dbt;
			if (i != 5 || chunksize < (SPA_MINBLOCKSIZE * 2)) {
				memcpy(bigbuf_arcbufs[j]->b_data,
				    (caddr_t)bigbuf + (off - bigoff),
				    chunksize);
			} else {
				memcpy(bigbuf_arcbufs[2 * j]->b_data,
				    (caddr_t)bigbuf + (off - bigoff),
				    chunksize / 2);
				memcpy(bigbuf_arcbufs[2 * j + 1]->b_data,
				    (caddr_t)bigbuf + (off - bigoff) +
				    chunksize / 2,
				    chunksize / 2);
			}

			if (i == 1) {
				VERIFY0(dmu_buf_hold(os, bigobj, off,
				    FTAG, &dbt, DMU_READ_NO_PREFETCH));
			}
			if (i != 5 || chunksize < (SPA_MINBLOCKSIZE * 2)) {
				VERIFY0(dmu_assign_arcbuf_by_dbuf(bonus_db,
				    off, bigbuf_arcbufs[j], tx, 0));
			} else {
				VERIFY0(dmu_assign_arcbuf_by_dbuf(bonus_db,
				    off, bigbuf_arcbufs[2 * j], tx, 0));
				VERIFY0(dmu_assign_arcbuf_by_dbuf(bonus_db,
				    off + chunksize / 2,
				    bigbuf_arcbufs[2 * j + 1], tx, 0));
			}
			if (i == 1) {
				dmu_buf_rele(dbt, FTAG);
			}
		}
		dmu_tx_commit(tx);

		/*
		 * Sanity check the stuff we just wrote.
		 */
		{
			void *packcheck = kmem_alloc(packsize, KM_SLEEP);
			void *bigcheck = kmem_alloc(bigsize, KM_SLEEP);

			VERIFY0(dmu_read(os, packobj, packoff,
			    packsize, packcheck, dmu_read_flags));
			VERIFY0(dmu_read(os, bigobj, bigoff,
			    bigsize, bigcheck, dmu_read_flags));

			ASSERT0(memcmp(packbuf, packcheck, packsize));
			ASSERT0(memcmp(bigbuf, bigcheck, bigsize));

			kmem_free(packcheck, packsize);
			kmem_free(bigcheck, bigsize);
		}
		if (i == 2) {
			txg_wait_open(dmu_objset_pool(os), 0, B_TRUE);
		} else if (i == 3) {
			txg_wait_synced(dmu_objset_pool(os), 0);
		}
	}

	dmu_buf_rele(bonus_db, FTAG);
	kmem_free(packbuf, packsize);
	kmem_free(bigbuf, bigsize);
	kmem_free(bigbuf_arcbufs, 2 * s * sizeof (arc_buf_t *));
	kmem_free(od, size);
}

void
ztest_dmu_write_parallel(ztest_ds_t *zd, uint64_t id)
{
	(void) id;
	ztest_od_t *od;

	od = kmem_alloc(sizeof (ztest_od_t), KM_SLEEP);
	uint64_t offset = (1ULL << (ztest_random(20) + 43)) +
	    (ztest_random(ZTEST_RANGE_LOCKS) << SPA_MAXBLOCKSHIFT);

	/*
	 * Have multiple threads write to large offsets in an object
	 * to verify that parallel writes to an object -- even to the
	 * same blocks within the object -- doesn't cause any trouble.
	 */
	ztest_od_init(od, ID_PARALLEL, FTAG, 0, DMU_OT_UINT64_OTHER, 0, 0, 0);

	if (ztest_object_init(zd, od, sizeof (ztest_od_t), B_FALSE) != 0)
		return;

	while (ztest_random(10) != 0)
		ztest_io(zd, od->od_object, offset);

	kmem_free(od, sizeof (ztest_od_t));
}

/*
 * Verify that zap_{create,destroy,add,remove,update} work as expected.
 */
#define	ZTEST_ZAP_MIN_INTS	1
#define	ZTEST_ZAP_MAX_INTS	4
#define	ZTEST_ZAP_MAX_PROPS	1000

void
ztest_zap(ztest_ds_t *zd, uint64_t id)
{
	objset_t *os = zd->zd_os;
	ztest_od_t *od;
	uint64_t object;
	uint64_t txg, last_txg;
	uint64_t value[ZTEST_ZAP_MAX_INTS];
	uint64_t zl_ints, zl_intsize, prop;
	int i, ints;
	dmu_tx_t *tx;
	char propname[100], txgname[100];
	int error;
	const char *const hc[2] = { "s.acl.h", ".s.open.h.hyLZlg" };

	od = kmem_alloc(sizeof (ztest_od_t), KM_SLEEP);
	ztest_od_init(od, id, FTAG, 0, DMU_OT_ZAP_OTHER, 0, 0, 0);

	if (ztest_object_init(zd, od, sizeof (ztest_od_t),
	    !ztest_random(2)) != 0)
		goto out;

	object = od->od_object;

	/*
	 * Generate a known hash collision, and verify that
	 * we can lookup and remove both entries.
	 */
	tx = dmu_tx_create(os);
	dmu_tx_hold_zap(tx, object, B_TRUE, NULL);
	txg = ztest_tx_assign(tx, DMU_TX_MIGHTWAIT, FTAG);
	if (txg == 0)
		goto out;
	for (i = 0; i < 2; i++) {
		value[i] = i;
		VERIFY0(zap_add(os, object, hc[i], sizeof (uint64_t),
		    1, &value[i], tx));
	}
	for (i = 0; i < 2; i++) {
		VERIFY3U(EEXIST, ==, zap_add(os, object, hc[i],
		    sizeof (uint64_t), 1, &value[i], tx));
		VERIFY0(
		    zap_length(os, object, hc[i], &zl_intsize, &zl_ints));
		ASSERT3U(zl_intsize, ==, sizeof (uint64_t));
		ASSERT3U(zl_ints, ==, 1);
	}
	for (i = 0; i < 2; i++) {
		VERIFY0(zap_remove(os, object, hc[i], tx));
	}
	dmu_tx_commit(tx);

	/*
	 * Generate a bunch of random entries.
	 */
	ints = MAX(ZTEST_ZAP_MIN_INTS, object % ZTEST_ZAP_MAX_INTS);

	prop = ztest_random(ZTEST_ZAP_MAX_PROPS);
	(void) sprintf(propname, "prop_%"PRIu64"", prop);
	(void) sprintf(txgname, "txg_%"PRIu64"", prop);
	memset(value, 0, sizeof (value));
	last_txg = 0;

	/*
	 * If these zap entries already exist, validate their contents.
	 */
	error = zap_length(os, object, txgname, &zl_intsize, &zl_ints);
	if (error == 0) {
		ASSERT3U(zl_intsize, ==, sizeof (uint64_t));
		ASSERT3U(zl_ints, ==, 1);

		VERIFY0(zap_lookup(os, object, txgname, zl_intsize,
		    zl_ints, &last_txg));

		VERIFY0(zap_length(os, object, propname, &zl_intsize,
		    &zl_ints));

		ASSERT3U(zl_intsize, ==, sizeof (uint64_t));
		ASSERT3U(zl_ints, ==, ints);

		VERIFY0(zap_lookup(os, object, propname, zl_intsize,
		    zl_ints, value));

		for (i = 0; i < ints; i++) {
			ASSERT3U(value[i], ==, last_txg + object + i);
		}
	} else {
		ASSERT3U(error, ==, ENOENT);
	}

	/*
	 * Atomically update two entries in our zap object.
	 * The first is named txg_%llu, and contains the txg
	 * in which the property was last updated.  The second
	 * is named prop_%llu, and the nth element of its value
	 * should be txg + object + n.
	 */
	tx = dmu_tx_create(os);
	dmu_tx_hold_zap(tx, object, B_TRUE, NULL);
	txg = ztest_tx_assign(tx, DMU_TX_MIGHTWAIT, FTAG);
	if (txg == 0)
		goto out;

	if (last_txg > txg)
		fatal(B_FALSE, "zap future leak: old %"PRIu64" new %"PRIu64"",
		    last_txg, txg);

	for (i = 0; i < ints; i++)
		value[i] = txg + object + i;

	VERIFY0(zap_update(os, object, txgname, sizeof (uint64_t),
	    1, &txg, tx));
	VERIFY0(zap_update(os, object, propname, sizeof (uint64_t),
	    ints, value, tx));

	dmu_tx_commit(tx);

	/*
	 * Remove a random pair of entries.
	 */
	prop = ztest_random(ZTEST_ZAP_MAX_PROPS);
	(void) sprintf(propname, "prop_%"PRIu64"", prop);
	(void) sprintf(txgname, "txg_%"PRIu64"", prop);

	error = zap_length(os, object, txgname, &zl_intsize, &zl_ints);

	if (error == ENOENT)
		goto out;

	ASSERT0(error);

	tx = dmu_tx_create(os);
	dmu_tx_hold_zap(tx, object, B_TRUE, NULL);
	txg = ztest_tx_assign(tx, DMU_TX_MIGHTWAIT, FTAG);
	if (txg == 0)
		goto out;
	VERIFY0(zap_remove(os, object, txgname, tx));
	VERIFY0(zap_remove(os, object, propname, tx));
	dmu_tx_commit(tx);
out:
	kmem_free(od, sizeof (ztest_od_t));
}

/*
 * Test case to test the upgrading of a microzap to fatzap.
 */
void
ztest_fzap(ztest_ds_t *zd, uint64_t id)
{
	objset_t *os = zd->zd_os;
	ztest_od_t *od;
	uint64_t object, txg, value;

	od = kmem_alloc(sizeof (ztest_od_t), KM_SLEEP);
	ztest_od_init(od, id, FTAG, 0, DMU_OT_ZAP_OTHER, 0, 0, 0);

	if (ztest_object_init(zd, od, sizeof (ztest_od_t),
	    !ztest_random(2)) != 0)
		goto out;
	object = od->od_object;

	/*
	 * Add entries to this ZAP and make sure it spills over
	 * and gets upgraded to a fatzap. Also, since we are adding
	 * 2050 entries we should see ptrtbl growth and leaf-block split.
	 */
	for (value = 0; value < 2050; value++) {
		char name[ZFS_MAX_DATASET_NAME_LEN];
		dmu_tx_t *tx;
		int error;

		(void) snprintf(name, sizeof (name), "fzap-%"PRIu64"-%"PRIu64"",
		    id, value);

		tx = dmu_tx_create(os);
		dmu_tx_hold_zap(tx, object, B_TRUE, name);
		txg = ztest_tx_assign(tx, DMU_TX_MIGHTWAIT, FTAG);
		if (txg == 0)
			goto out;
		error = zap_add(os, object, name, sizeof (uint64_t), 1,
		    &value, tx);
		ASSERT(error == 0 || error == EEXIST);
		dmu_tx_commit(tx);
	}
out:
	kmem_free(od, sizeof (ztest_od_t));
}

void
ztest_zap_parallel(ztest_ds_t *zd, uint64_t id)
{
	(void) id;
	objset_t *os = zd->zd_os;
	ztest_od_t *od;
	uint64_t txg, object, count, wsize, wc, zl_wsize, zl_wc;
	dmu_tx_t *tx;
	int i, namelen, error;
	int micro = ztest_random(2);
	char name[20], string_value[20];
	void *data;

	od = kmem_alloc(sizeof (ztest_od_t), KM_SLEEP);
	ztest_od_init(od, ID_PARALLEL, FTAG, micro, DMU_OT_ZAP_OTHER, 0, 0, 0);

	if (ztest_object_init(zd, od, sizeof (ztest_od_t), B_FALSE) != 0) {
		kmem_free(od, sizeof (ztest_od_t));
		return;
	}

	object = od->od_object;

	/*
	 * Generate a random name of the form 'xxx.....' where each
	 * x is a random printable character and the dots are dots.
	 * There are 94 such characters, and the name length goes from
	 * 6 to 20, so there are 94^3 * 15 = 12,458,760 possible names.
	 */
	namelen = ztest_random(sizeof (name) - 5) + 5 + 1;

	for (i = 0; i < 3; i++)
		name[i] = '!' + ztest_random('~' - '!' + 1);
	for (; i < namelen - 1; i++)
		name[i] = '.';
	name[i] = '\0';

	if ((namelen & 1) || micro) {
		wsize = sizeof (txg);
		wc = 1;
		data = &txg;
	} else {
		wsize = 1;
		wc = namelen;
		data = string_value;
	}

	count = -1ULL;
	VERIFY0(zap_count(os, object, &count));
	ASSERT3S(count, !=, -1ULL);

	/*
	 * Select an operation: length, lookup, add, update, remove.
	 */
	i = ztest_random(5);

	if (i >= 2) {
		tx = dmu_tx_create(os);
		dmu_tx_hold_zap(tx, object, B_TRUE, NULL);
		txg = ztest_tx_assign(tx, DMU_TX_MIGHTWAIT, FTAG);
		if (txg == 0) {
			kmem_free(od, sizeof (ztest_od_t));
			return;
		}
		memcpy(string_value, name, namelen);
	} else {
		tx = NULL;
		txg = 0;
		memset(string_value, 0, namelen);
	}

	switch (i) {

	case 0:
		error = zap_length(os, object, name, &zl_wsize, &zl_wc);
		if (error == 0) {
			ASSERT3U(wsize, ==, zl_wsize);
			ASSERT3U(wc, ==, zl_wc);
		} else {
			ASSERT3U(error, ==, ENOENT);
		}
		break;

	case 1:
		error = zap_lookup(os, object, name, wsize, wc, data);
		if (error == 0) {
			if (data == string_value &&
			    memcmp(name, data, namelen) != 0)
				fatal(B_FALSE, "name '%s' != val '%s' len %d",
				    name, (char *)data, namelen);
		} else {
			ASSERT3U(error, ==, ENOENT);
		}
		break;

	case 2:
		error = zap_add(os, object, name, wsize, wc, data, tx);
		ASSERT(error == 0 || error == EEXIST);
		break;

	case 3:
		VERIFY0(zap_update(os, object, name, wsize, wc, data, tx));
		break;

	case 4:
		error = zap_remove(os, object, name, tx);
		ASSERT(error == 0 || error == ENOENT);
		break;
	}

	if (tx != NULL)
		dmu_tx_commit(tx);

	kmem_free(od, sizeof (ztest_od_t));
}

/*
 * Commit callback data.
 */
typedef struct ztest_cb_data {
	list_node_t		zcd_node;
	uint64_t		zcd_txg;
	int			zcd_expected_err;
	boolean_t		zcd_added;
	boolean_t		zcd_called;
	spa_t			*zcd_spa;
} ztest_cb_data_t;

/* This is the actual commit callback function */
static void
ztest_commit_callback(void *arg, int error)
{
	ztest_cb_data_t *data = arg;
	uint64_t synced_txg;

	VERIFY3P(data, !=, NULL);
	VERIFY3S(data->zcd_expected_err, ==, error);
	VERIFY(!data->zcd_called);

	synced_txg = spa_last_synced_txg(data->zcd_spa);
	if (data->zcd_txg > synced_txg)
		fatal(B_FALSE,
		    "commit callback of txg %"PRIu64" called prematurely, "
		    "last synced txg = %"PRIu64"\n",
		    data->zcd_txg, synced_txg);

	data->zcd_called = B_TRUE;

	if (error == ECANCELED) {
		ASSERT0(data->zcd_txg);
		ASSERT(!data->zcd_added);

		/*
		 * The private callback data should be destroyed here, but
		 * since we are going to check the zcd_called field after
		 * dmu_tx_abort(), we will destroy it there.
		 */
		return;
	}

	ASSERT(data->zcd_added);
	ASSERT3U(data->zcd_txg, !=, 0);

	(void) mutex_enter(&zcl.zcl_callbacks_lock);

	/* See if this cb was called more quickly */
	if ((synced_txg - data->zcd_txg) < zc_min_txg_delay)
		zc_min_txg_delay = synced_txg - data->zcd_txg;

	/* Remove our callback from the list */
	list_remove(&zcl.zcl_callbacks, data);

	(void) mutex_exit(&zcl.zcl_callbacks_lock);

	kmem_free(data, sizeof (ztest_cb_data_t));
}

/* Allocate and initialize callback data structure */
static ztest_cb_data_t *
ztest_create_cb_data(objset_t *os, uint64_t txg)
{
	ztest_cb_data_t *cb_data;

	cb_data = kmem_zalloc(sizeof (ztest_cb_data_t), KM_SLEEP);

	cb_data->zcd_txg = txg;
	cb_data->zcd_spa = dmu_objset_spa(os);
	list_link_init(&cb_data->zcd_node);

	return (cb_data);
}

/*
 * Commit callback test.
 */
void
ztest_dmu_commit_callbacks(ztest_ds_t *zd, uint64_t id)
{
	objset_t *os = zd->zd_os;
	ztest_od_t *od;
	dmu_tx_t *tx;
	ztest_cb_data_t *cb_data[3], *tmp_cb;
	uint64_t old_txg, txg;
	int i, error = 0;

	od = kmem_alloc(sizeof (ztest_od_t), KM_SLEEP);
	ztest_od_init(od, id, FTAG, 0, DMU_OT_UINT64_OTHER, 0, 0, 0);

	if (ztest_object_init(zd, od, sizeof (ztest_od_t), B_FALSE) != 0) {
		kmem_free(od, sizeof (ztest_od_t));
		return;
	}

	tx = dmu_tx_create(os);

	cb_data[0] = ztest_create_cb_data(os, 0);
	dmu_tx_callback_register(tx, ztest_commit_callback, cb_data[0]);

	dmu_tx_hold_write(tx, od->od_object, 0, sizeof (uint64_t));

	/* Every once in a while, abort the transaction on purpose */
	if (ztest_random(100) == 0)
		error = -1;

	if (!error)
		error = dmu_tx_assign(tx, DMU_TX_NOWAIT);

	txg = error ? 0 : dmu_tx_get_txg(tx);

	cb_data[0]->zcd_txg = txg;
	cb_data[1] = ztest_create_cb_data(os, txg);
	dmu_tx_callback_register(tx, ztest_commit_callback, cb_data[1]);

	if (error) {
		/*
		 * It's not a strict requirement to call the registered
		 * callbacks from inside dmu_tx_abort(), but that's what
		 * it's supposed to happen in the current implementation
		 * so we will check for that.
		 */
		for (i = 0; i < 2; i++) {
			cb_data[i]->zcd_expected_err = ECANCELED;
			VERIFY(!cb_data[i]->zcd_called);
		}

		dmu_tx_abort(tx);

		for (i = 0; i < 2; i++) {
			VERIFY(cb_data[i]->zcd_called);
			kmem_free(cb_data[i], sizeof (ztest_cb_data_t));
		}

		kmem_free(od, sizeof (ztest_od_t));
		return;
	}

	cb_data[2] = ztest_create_cb_data(os, txg);
	dmu_tx_callback_register(tx, ztest_commit_callback, cb_data[2]);

	/*
	 * Read existing data to make sure there isn't a future leak.
	 */
	VERIFY0(dmu_read(os, od->od_object, 0, sizeof (uint64_t),
	    &old_txg, DMU_READ_PREFETCH));

	if (old_txg > txg)
		fatal(B_FALSE,
		    "future leak: got %"PRIu64", open txg is %"PRIu64"",
		    old_txg, txg);

	dmu_write(os, od->od_object, 0, sizeof (uint64_t), &txg, tx,
	    DMU_READ_PREFETCH);

	(void) mutex_enter(&zcl.zcl_callbacks_lock);

	/*
	 * Since commit callbacks don't have any ordering requirement and since
	 * it is theoretically possible for a commit callback to be called
	 * after an arbitrary amount of time has elapsed since its txg has been
	 * synced, it is difficult to reliably determine whether a commit
	 * callback hasn't been called due to high load or due to a flawed
	 * implementation.
	 *
	 * In practice, we will assume that if after a certain number of txgs a
	 * commit callback hasn't been called, then most likely there's an
	 * implementation bug..
	 */
	tmp_cb = list_head(&zcl.zcl_callbacks);
	if (tmp_cb != NULL &&
	    tmp_cb->zcd_txg + ZTEST_COMMIT_CB_THRESH < txg) {
		fatal(B_FALSE,
		    "Commit callback threshold exceeded, "
		    "oldest txg: %"PRIu64", open txg: %"PRIu64"\n",
		    tmp_cb->zcd_txg, txg);
	}

	/*
	 * Let's find the place to insert our callbacks.
	 *
	 * Even though the list is ordered by txg, it is possible for the
	 * insertion point to not be the end because our txg may already be
	 * quiescing at this point and other callbacks in the open txg
	 * (from other objsets) may have sneaked in.
	 */
	tmp_cb = list_tail(&zcl.zcl_callbacks);
	while (tmp_cb != NULL && tmp_cb->zcd_txg > txg)
		tmp_cb = list_prev(&zcl.zcl_callbacks, tmp_cb);

	/* Add the 3 callbacks to the list */
	for (i = 0; i < 3; i++) {
		if (tmp_cb == NULL)
			list_insert_head(&zcl.zcl_callbacks, cb_data[i]);
		else
			list_insert_after(&zcl.zcl_callbacks, tmp_cb,
			    cb_data[i]);

		cb_data[i]->zcd_added = B_TRUE;
		VERIFY(!cb_data[i]->zcd_called);

		tmp_cb = cb_data[i];
	}

	zc_cb_counter += 3;

	(void) mutex_exit(&zcl.zcl_callbacks_lock);

	dmu_tx_commit(tx);

	kmem_free(od, sizeof (ztest_od_t));
}

/*
 * Visit each object in the dataset. Verify that its properties
 * are consistent what was stored in the block tag when it was created,
 * and that its unused bonus buffer space has not been overwritten.
 */
void
ztest_verify_dnode_bt(ztest_ds_t *zd, uint64_t id)
{
	(void) id;
	objset_t *os = zd->zd_os;
	uint64_t obj;
	int err = 0;

	for (obj = 0; err == 0; err = dmu_object_next(os, &obj, FALSE, 0)) {
		ztest_block_tag_t *bt = NULL;
		dmu_object_info_t doi;
		dmu_buf_t *db;

		ztest_object_lock(zd, obj, ZTRL_READER);
		if (dmu_bonus_hold(os, obj, FTAG, &db) != 0) {
			ztest_object_unlock(zd, obj);
			continue;
		}

		dmu_object_info_from_db(db, &doi);
		if (doi.doi_bonus_size >= sizeof (*bt))
			bt = ztest_bt_bonus(db);

		if (bt && bt->bt_magic == BT_MAGIC) {
			ztest_bt_verify(bt, os, obj, doi.doi_dnodesize,
			    bt->bt_offset, bt->bt_gen, bt->bt_txg,
			    bt->bt_crtxg);
			ztest_verify_unused_bonus(db, bt, obj, os, bt->bt_gen);
		}

		dmu_buf_rele(db, FTAG);
		ztest_object_unlock(zd, obj);
	}
}

void
ztest_spa_log_flushall_start(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	spa_log_flushall_start(ztest_spa, SPA_LOG_FLUSHALL_REQUEST, 0);
}

void
ztest_spa_log_flushall_cancel(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	spa_log_flushall_cancel(ztest_spa);
}

void
ztest_dsl_prop_get_set(ztest_ds_t *zd, uint64_t id)
{
	(void) id;
	zfs_prop_t proplist[] = {
		ZFS_PROP_CHECKSUM,
		ZFS_PROP_COMPRESSION,
		ZFS_PROP_COPIES,
		ZFS_PROP_DEDUP
	};

	(void) pthread_rwlock_rdlock(&ztest_name_lock);

	for (int p = 0; p < sizeof (proplist) / sizeof (proplist[0]); p++) {
		int error = ztest_dsl_prop_set_uint64(zd->zd_name, proplist[p],
		    ztest_random_dsl_prop(proplist[p]), (int)ztest_random(2));
		ASSERT(error == 0 || error == ENOSPC);
	}

	int error = ztest_dsl_prop_set_uint64(zd->zd_name, ZFS_PROP_RECORDSIZE,
	    ztest_random_blocksize(), (int)ztest_random(2));
	ASSERT(error == 0 || error == ENOSPC);

	(void) pthread_rwlock_unlock(&ztest_name_lock);
}

void
ztest_spa_prop_get_set(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;

	(void) pthread_rwlock_rdlock(&ztest_name_lock);

	(void) ztest_spa_prop_set_uint64(ZPOOL_PROP_AUTOTRIM, ztest_random(2));

	nvlist_t *props = fnvlist_alloc();

	VERIFY0(spa_prop_get(ztest_spa, props));

	if (ztest_opts.zo_verbose >= 6)
		dump_nvlist(props, 4);

	fnvlist_free(props);

	(void) pthread_rwlock_unlock(&ztest_name_lock);
}

static int
user_release_one(const char *snapname, const char *holdname)
{
	nvlist_t *snaps, *holds;
	int error;

	snaps = fnvlist_alloc();
	holds = fnvlist_alloc();
	fnvlist_add_boolean(holds, holdname);
	fnvlist_add_nvlist(snaps, snapname, holds);
	fnvlist_free(holds);
	error = dsl_dataset_user_release(snaps, NULL);
	fnvlist_free(snaps);
	return (error);
}

/*
 * Test snapshot hold/release and deferred destroy.
 */
void
ztest_dmu_snapshot_hold(ztest_ds_t *zd, uint64_t id)
{
	int error;
	objset_t *os = zd->zd_os;
	objset_t *origin;
	char snapname[100];
	char fullname[100];
	char clonename[100];
	char tag[100];
	char osname[ZFS_MAX_DATASET_NAME_LEN];
	nvlist_t *holds;

	(void) pthread_rwlock_rdlock(&ztest_name_lock);

	dmu_objset_name(os, osname);

	(void) snprintf(snapname, sizeof (snapname), "sh1_%"PRIu64"", id);
	(void) snprintf(fullname, sizeof (fullname), "%s@%s", osname, snapname);
	(void) snprintf(clonename, sizeof (clonename), "%s/ch1_%"PRIu64"",
	    osname, id);
	(void) snprintf(tag, sizeof (tag), "tag_%"PRIu64"", id);

	/*
	 * Clean up from any previous run.
	 */
	error = dsl_destroy_head(clonename);
	if (error != ENOENT)
		ASSERT0(error);
	error = user_release_one(fullname, tag);
	if (error != ESRCH && error != ENOENT)
		ASSERT0(error);
	error = dsl_destroy_snapshot(fullname, B_FALSE);
	if (error != ENOENT)
		ASSERT0(error);

	/*
	 * Create snapshot, clone it, mark snap for deferred destroy,
	 * destroy clone, verify snap was also destroyed.
	 */
	error = dmu_objset_snapshot_one(osname, snapname);
	if (error) {
		if (error == ENOSPC) {
			ztest_record_enospc("dmu_objset_snapshot");
			goto out;
		}
		fatal(B_FALSE, "dmu_objset_snapshot(%s) = %d", fullname, error);
	}

	error = dsl_dataset_clone(clonename, fullname);
	if (error) {
		if (error == ENOSPC) {
			ztest_record_enospc("dsl_dataset_clone");
			goto out;
		}
		fatal(B_FALSE, "dsl_dataset_clone(%s) = %d", clonename, error);
	}

	error = dsl_destroy_snapshot(fullname, B_TRUE);
	if (error) {
		fatal(B_FALSE, "dsl_destroy_snapshot(%s, B_TRUE) = %d",
		    fullname, error);
	}

	error = dsl_destroy_head(clonename);
	if (error)
		fatal(B_FALSE, "dsl_destroy_head(%s) = %d", clonename, error);

	error = dmu_objset_hold(fullname, FTAG, &origin);
	if (error != ENOENT)
		fatal(B_FALSE, "dmu_objset_hold(%s) = %d", fullname, error);

	/*
	 * Create snapshot, add temporary hold, verify that we can't
	 * destroy a held snapshot, mark for deferred destroy,
	 * release hold, verify snapshot was destroyed.
	 */
	error = dmu_objset_snapshot_one(osname, snapname);
	if (error) {
		if (error == ENOSPC) {
			ztest_record_enospc("dmu_objset_snapshot");
			goto out;
		}
		fatal(B_FALSE, "dmu_objset_snapshot(%s) = %d", fullname, error);
	}

	holds = fnvlist_alloc();
	fnvlist_add_string(holds, fullname, tag);
	error = dsl_dataset_user_hold(holds, 0, NULL);
	fnvlist_free(holds);

	if (error == ENOSPC) {
		ztest_record_enospc("dsl_dataset_user_hold");
		goto out;
	} else if (error) {
		fatal(B_FALSE, "dsl_dataset_user_hold(%s, %s) = %u",
		    fullname, tag, error);
	}

	error = dsl_destroy_snapshot(fullname, B_FALSE);
	if (error != EBUSY) {
		fatal(B_FALSE, "dsl_destroy_snapshot(%s, B_FALSE) = %d",
		    fullname, error);
	}

	error = dsl_destroy_snapshot(fullname, B_TRUE);
	if (error) {
		fatal(B_FALSE, "dsl_destroy_snapshot(%s, B_TRUE) = %d",
		    fullname, error);
	}

	error = user_release_one(fullname, tag);
	if (error)
		fatal(B_FALSE, "user_release_one(%s, %s) = %d",
		    fullname, tag, error);

	VERIFY3U(dmu_objset_hold(fullname, FTAG, &origin), ==, ENOENT);

out:
	(void) pthread_rwlock_unlock(&ztest_name_lock);
}

/*
 * Inject random faults into the on-disk data.
 */
void
ztest_fault_inject(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	ztest_shared_t *zs = ztest_shared;
	spa_t *spa = ztest_spa;
	int fd;
	uint64_t offset;
	uint64_t leaves;
	uint64_t bad = 0x1990c0ffeedecadeull;
	uint64_t top, leaf;
	uint64_t raidz_children;
	char *path0;
	char *pathrand;
	size_t fsize;
	int bshift = SPA_MAXBLOCKSHIFT + 2;
	int iters = 1000;
	int maxfaults;
	int mirror_save;
	vdev_t *vd0 = NULL;
	uint64_t guid0 = 0;
	boolean_t islog = B_FALSE;
	boolean_t injected = B_FALSE;

	path0 = kmem_alloc(MAXPATHLEN, KM_SLEEP);
	pathrand = kmem_alloc(MAXPATHLEN, KM_SLEEP);

	mutex_enter(&ztest_vdev_lock);

	/*
	 * Device removal is in progress, fault injection must be disabled
	 * until it completes and the pool is scrubbed.  The fault injection
	 * strategy for damaging blocks does not take in to account evacuated
	 * blocks which may have already been damaged.
	 */
	if (ztest_device_removal_active)
		goto out;

	/*
	 * The fault injection strategy for damaging blocks cannot be used
	 * if raidz expansion is in progress. The leaves value
	 * (attached raidz children) is variable and strategy for damaging
	 * blocks will corrupt same data blocks on different child vdevs
	 * because of the reflow process.
	 */
	if (spa->spa_raidz_expand != NULL)
		goto out;

	maxfaults = MAXFAULTS(zs);
	raidz_children = ztest_get_raidz_children(spa);
	leaves = MAX(zs->zs_mirrors, 1) * raidz_children;
	mirror_save = zs->zs_mirrors;

	/*
	 * A block survives as many faults as the parity of the epoch it was
	 * born in, so with parity epochs the lowest parity of any table is
	 * the budget.  A leaf left faulted from a time with a larger budget
	 * was taken back before the epoch of lower parity could start.
	 */
	if (ztest_pe_enabled())
		maxfaults = MIN(maxfaults, ztest_pe_min_faults(spa));

	ASSERT3U(leaves, >=, 1);

	/*
	 * While ztest is running the number of leaves will not change.  This
	 * is critical for the fault injection logic as it determines where
	 * errors can be safely injected such that they are always repairable.
	 *
	 * When restarting ztest a different number of leaves may be requested
	 * which will shift the regions to be damaged.  This is fine as long
	 * as the pool has been scrubbed prior to using the new mapping.
	 * Failure to do can result in non-repairable damage being injected.
	 */
	if (ztest_pool_scrubbed == B_FALSE)
		goto out;

	/*
	 * Grab the name lock as reader. There are some operations
	 * which don't like to have their vdevs changed while
	 * they are in progress (i.e. spa_change_guid). Those
	 * operations will have grabbed the name lock as writer.
	 */
	(void) pthread_rwlock_rdlock(&ztest_name_lock);

	/*
	 * We need SCL_STATE here because we're going to look at vd0->vdev_tsd.
	 */
	spa_config_enter(spa, SCL_STATE, FTAG, RW_READER);

	if (ztest_random(2) == 0) {
		/*
		 * Inject errors on a normal data device or slog device.
		 */
		top = ztest_random_vdev_top(spa, B_TRUE);
		leaf = ztest_random(leaves) + zs->zs_splits;

		/*
		 * Generate paths to the first leaf in this top-level vdev,
		 * and to the random leaf we selected.  We'll induce transient
		 * write failures and random online/offline activity on leaf 0,
		 * and we'll write random garbage to the randomly chosen leaf.
		 */
		(void) snprintf(path0, MAXPATHLEN, ztest_dev_template,
		    ztest_opts.zo_dir, ztest_opts.zo_pool,
		    top * leaves + zs->zs_splits);
		(void) snprintf(pathrand, MAXPATHLEN, ztest_dev_template,
		    ztest_opts.zo_dir, ztest_opts.zo_pool,
		    top * leaves + leaf);

		vd0 = vdev_lookup_by_path(spa->spa_root_vdev, path0);
		if (vd0 != NULL && vd0->vdev_top->vdev_islog)
			islog = B_TRUE;

		/*
		 * If the top-level vdev needs to be resilvered
		 * then we only allow faults on the device that is
		 * resilvering.
		 */
		if (vd0 != NULL && maxfaults != 1 &&
		    (!vdev_resilver_needed(vd0->vdev_top, NULL, NULL) ||
		    vd0->vdev_resilver_txg != 0)) {
			/*
			 * Make vd0 explicitly claim to be unreadable,
			 * or unwritable, or reach behind its back
			 * and close the underlying fd.  We can do this if
			 * maxfaults == 0 because we'll fail and reexecute,
			 * and we can do it if maxfaults >= 2 because we'll
			 * have enough redundancy.  If maxfaults == 1, the
			 * combination of this with injection of random data
			 * corruption below exceeds the pool's fault tolerance.
			 */
			vdev_file_t *vf = vd0->vdev_tsd;

			zfs_dbgmsg("injecting fault to vdev %llu; maxfaults=%d",
			    (long long)vd0->vdev_id, (int)maxfaults);

			if (vf != NULL && ztest_random(3) == 0) {
				zfs_file_close(vf->vf_file);
				vf->vf_file = zfs_file_get(-1);
			} else if (ztest_random(2) == 0) {
				vd0->vdev_cant_read = B_TRUE;
			} else {
				vd0->vdev_cant_write = B_TRUE;
			}
			guid0 = vd0->vdev_guid;
		}
	} else {
		/*
		 * Inject errors on an l2cache device.
		 */
		spa_aux_vdev_t *sav = &spa->spa_l2cache;

		if (sav->sav_count == 0) {
			spa_config_exit(spa, SCL_STATE, FTAG);
			(void) pthread_rwlock_unlock(&ztest_name_lock);
			goto out;
		}
		vd0 = sav->sav_vdevs[ztest_random(sav->sav_count)];
		guid0 = vd0->vdev_guid;
		(void) strlcpy(path0, vd0->vdev_path, MAXPATHLEN);
		(void) strlcpy(pathrand, vd0->vdev_path, MAXPATHLEN);

		leaf = 0;
		leaves = 1;
		maxfaults = INT_MAX;	/* no limit on cache devices */
	}

	spa_config_exit(spa, SCL_STATE, FTAG);
	(void) pthread_rwlock_unlock(&ztest_name_lock);

	/*
	 * If we can tolerate two or more faults, or we're dealing
	 * with a slog, randomly online/offline vd0.
	 */
	if ((maxfaults >= 2 || islog) && guid0 != 0) {
		if (ztest_random(10) < 6) {
			int flags = (ztest_random(2) == 0 ?
			    ZFS_OFFLINE_TEMPORARY : 0);

			/*
			 * We have to grab the zs_name_lock as writer to
			 * prevent a race between offlining a slog and
			 * destroying a dataset. Offlining the slog will
			 * grab a reference on the dataset which may cause
			 * dsl_destroy_head() to fail with EBUSY thus
			 * leaving the dataset in an inconsistent state.
			 */
			if (islog)
				(void) pthread_rwlock_wrlock(&ztest_name_lock);

			VERIFY3U(vdev_offline(spa, guid0, flags), !=, EBUSY);

			if (islog)
				(void) pthread_rwlock_unlock(&ztest_name_lock);
		} else {
			/*
			 * Ideally we would like to be able to randomly
			 * call vdev_[on|off]line without holding locks
			 * to force unpredictable failures but the side
			 * effects of vdev_[on|off]line prevent us from
			 * doing so.
			 */
			(void) vdev_online(spa, guid0, 0, NULL);
		}
	}

	if (maxfaults == 0)
		goto out;

	/*
	 * We have at least single-fault tolerance, so inject data corruption.
	 */
	fd = open(pathrand, O_RDWR);

	if (fd == -1) /* we hit a gap in the device namespace */
		goto out;

	fsize = lseek(fd, 0, SEEK_END);

	while (--iters != 0) {
		/*
		 * The offset must be chosen carefully to ensure that
		 * we do not inject a given logical block with errors
		 * on two different leaf devices, because ZFS can not
		 * tolerate that (if maxfaults==1).
		 *
		 * To achieve this we divide each leaf device into
		 * chunks of size (# leaves * SPA_MAXBLOCKSIZE * 4).
		 * Each chunk is further divided into error-injection
		 * ranges (can accept errors) and clear ranges (we do
		 * not inject errors in those). Each error-injection
		 * range can accept errors only for a single leaf vdev.
		 * Error-injection ranges are separated by clear ranges.
		 *
		 * For example, with 3 leaves, each chunk looks like:
		 *    0 to  32M: injection range for leaf 0
		 *  32M to  64M: clear range - no injection allowed
		 *  64M to  96M: injection range for leaf 1
		 *  96M to 128M: clear range - no injection allowed
		 * 128M to 160M: injection range for leaf 2
		 * 160M to 192M: clear range - no injection allowed
		 *
		 * Each clear range must be large enough such that a
		 * single block cannot straddle it. This way a block
		 * can't be a target in two different injection ranges
		 * (on different leaf vdevs).
		 */
		offset = ztest_random(fsize / (leaves << bshift)) *
		    (leaves << bshift) + (leaf << bshift) +
		    (ztest_random(1ULL << (bshift - 1)) & -8ULL);

		/*
		 * Only allow damage to the labels at one end of the vdev.
		 *
		 * If all labels are damaged, the device will be totally
		 * inaccessible, which will result in loss of data,
		 * because we also damage (parts of) the other side of
		 * the mirror/raidz.
		 *
		 * Additionally, we will always have both an even and an
		 * odd label, so that we can handle crashes in the
		 * middle of vdev_config_sync().
		 */
		if ((leaf & 1) == 0 && offset < VDEV_LABEL_START_SIZE)
			continue;

		/*
		 * The two end labels are stored at the "end" of the disk, but
		 * the end of the disk (vdev_psize) is aligned to
		 * sizeof (vdev_label_t).
		 */
		uint64_t psize = P2ALIGN_TYPED(fsize, sizeof (vdev_label_t),
		    uint64_t);
		if ((leaf & 1) == 1 &&
		    offset + sizeof (bad) > psize - VDEV_LABEL_END_SIZE)
			continue;

		if (mirror_save != zs->zs_mirrors) {
			(void) close(fd);
			goto out;
		}

		if (pwrite(fd, &bad, sizeof (bad), offset) != sizeof (bad))
			fatal(B_TRUE,
			    "can't inject bad word at 0x%"PRIx64" in %s",
			    offset, pathrand);

		if (ztest_opts.zo_verbose >= 7)
			(void) printf("injected bad word into %s,"
			    " offset 0x%"PRIx64"\n", pathrand, offset);

		injected = B_TRUE;
	}

	(void) close(fd);
out:
	mutex_exit(&ztest_vdev_lock);

	if (injected && ztest_opts.zo_raid_do_expand) {
		int error = spa_scan(spa, POOL_SCAN_SCRUB, 0);
		if (error == 0) {
			while (dsl_scan_scrubbing(spa_get_dsl(spa)))
				txg_wait_synced(spa_get_dsl(spa), 0);
		}
	}

	kmem_free(path0, MAXPATHLEN);
	kmem_free(pathrand, MAXPATHLEN);
}

/*
 * By design ztest will never inject uncorrectable damage in to the pool.
 * Issue a scrub, wait for it to complete, and verify there is never any
 * persistent damage.
 *
 * Only after a full scrub has been completed is it safe to start injecting
 * data corruption.  See the comment in zfs_fault_inject().
 *
 * EBUSY may be returned for the following six cases.  It's the callers
 * responsibility to handle them accordingly.
 *
 * Current state                Requested
 * 1. Normal Scrub Running      Normal Scrub or Error Scrub
 * 2. Normal Scrub Paused       Error Scrub
 * 3. Normal Scrub Paused       Pause Normal Scrub
 * 4. Error Scrub Running       Normal Scrub or Error Scrub
 * 5. Error Scrub Paused        Pause Error Scrub
 * 6. Resilvering               Anything else
 */
static int
ztest_scrub_impl(spa_t *spa)
{
	int error = spa_scan(spa, POOL_SCAN_SCRUB, 0);
	if (error)
		return (error);

	while (dsl_scan_scrubbing(spa_get_dsl(spa)))
		txg_wait_synced(spa_get_dsl(spa), 0);

	if (spa_approx_errlog_size(spa) > 0)
		return (ECKSUM);

	ztest_pool_scrubbed = B_TRUE;

	return (0);
}

/*
 * Scrub the pool.
 */
void
ztest_scrub(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	spa_t *spa = ztest_spa;
	int error;

	/*
	 * Scrub in progress by device removal.
	 */
	if (ztest_device_removal_active)
		return;

	/*
	 * Start a scrub, wait a moment, then force a restart.
	 */
	(void) spa_scan(spa, POOL_SCAN_SCRUB, 0);
	(void) poll(NULL, 0, 100);

	error = ztest_scrub_impl(spa);
	if (error == EBUSY)
		error = 0;
	ASSERT0(error);
}

/*
 * Change the guid for the pool.
 */
void
ztest_reguid(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	spa_t *spa = ztest_spa;
	uint64_t orig, load;
	int error;
	ztest_shared_t *zs = ztest_shared;

	if (ztest_opts.zo_mmp_test)
		return;

	orig = spa_guid(spa);
	load = spa_load_guid(spa);

	(void) pthread_rwlock_wrlock(&ztest_name_lock);
	error = spa_change_guid(spa, NULL);
	zs->zs_guid = spa_guid(spa);
	(void) pthread_rwlock_unlock(&ztest_name_lock);

	if (error != 0)
		return;

	if (ztest_opts.zo_verbose >= 4) {
		(void) printf("Changed guid old %"PRIu64" -> %"PRIu64"\n",
		    orig, spa_guid(spa));
	}

	VERIFY3U(orig, !=, spa_guid(spa));
	VERIFY3U(load, ==, spa_load_guid(spa));
}

void
ztest_blake3(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	hrtime_t end = gethrtime() + NANOSEC;
	zio_cksum_salt_t salt;
	void *salt_ptr = &salt.zcs_bytes;
	struct abd *abd_data, *abd_meta;
	void *buf, *templ;
	int i, *ptr;
	uint32_t size;
	BLAKE3_CTX ctx;
	const zfs_impl_t *blake3 = zfs_impl_get_ops("blake3");

	size = ztest_random_blocksize();
	buf = kmem_alloc(size, KM_SLEEP);
	abd_data = abd_alloc(size, B_FALSE);
	abd_meta = abd_alloc(size, B_TRUE);

	for (i = 0, ptr = buf; i < size / sizeof (*ptr); i++, ptr++)
		*ptr = ztest_random(UINT_MAX);
	memset(salt_ptr, 'A', 32);

	abd_copy_from_buf_off(abd_data, buf, 0, size);
	abd_copy_from_buf_off(abd_meta, buf, 0, size);

	while (gethrtime() <= end) {
		int run_count = 100;
		zio_cksum_t zc_ref1, zc_ref2;
		zio_cksum_t zc_res1, zc_res2;

		void *ref1 = &zc_ref1;
		void *ref2 = &zc_ref2;
		void *res1 = &zc_res1;
		void *res2 = &zc_res2;

		/* BLAKE3_KEY_LEN = 32 */
		VERIFY0(blake3->setname("generic"));
		templ = abd_checksum_blake3_tmpl_init(&salt);
		Blake3_InitKeyed(&ctx, salt_ptr);
		Blake3_Update(&ctx, buf, size);
		Blake3_Final(&ctx, ref1);
		zc_ref2 = zc_ref1;
		ZIO_CHECKSUM_BSWAP(&zc_ref2);
		abd_checksum_blake3_tmpl_free(templ);

		VERIFY0(blake3->setname("cycle"));
		while (run_count-- > 0) {

			/* Test current implementation */
			Blake3_InitKeyed(&ctx, salt_ptr);
			Blake3_Update(&ctx, buf, size);
			Blake3_Final(&ctx, res1);
			zc_res2 = zc_res1;
			ZIO_CHECKSUM_BSWAP(&zc_res2);

			VERIFY0(memcmp(ref1, res1, 32));
			VERIFY0(memcmp(ref2, res2, 32));

			/* Test ABD - data */
			templ = abd_checksum_blake3_tmpl_init(&salt);
			abd_checksum_blake3_native(abd_data, size,
			    templ, &zc_res1);
			abd_checksum_blake3_byteswap(abd_data, size,
			    templ, &zc_res2);

			VERIFY0(memcmp(ref1, res1, 32));
			VERIFY0(memcmp(ref2, res2, 32));

			/* Test ABD - metadata */
			abd_checksum_blake3_native(abd_meta, size,
			    templ, &zc_res1);
			abd_checksum_blake3_byteswap(abd_meta, size,
			    templ, &zc_res2);
			abd_checksum_blake3_tmpl_free(templ);

			VERIFY0(memcmp(ref1, res1, 32));
			VERIFY0(memcmp(ref2, res2, 32));

		}
	}

	abd_free(abd_data);
	abd_free(abd_meta);
	kmem_free(buf, size);
}

void
ztest_fletcher(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	hrtime_t end = gethrtime() + NANOSEC;

	while (gethrtime() <= end) {
		int run_count = 100;
		void *buf;
		struct abd *abd_data, *abd_meta;
		uint32_t size;
		int *ptr;
		int i;
		zio_cksum_t zc_ref;
		zio_cksum_t zc_ref_byteswap;

		size = ztest_random_blocksize();

		buf = kmem_alloc(size, KM_SLEEP);
		abd_data = abd_alloc(size, B_FALSE);
		abd_meta = abd_alloc(size, B_TRUE);

		for (i = 0, ptr = buf; i < size / sizeof (*ptr); i++, ptr++)
			*ptr = ztest_random(UINT_MAX);

		abd_copy_from_buf_off(abd_data, buf, 0, size);
		abd_copy_from_buf_off(abd_meta, buf, 0, size);

		VERIFY0(fletcher_4_impl_set("scalar"));
		fletcher_4_native(buf, size, NULL, &zc_ref);
		fletcher_4_byteswap(buf, size, NULL, &zc_ref_byteswap);

		VERIFY0(fletcher_4_impl_set("cycle"));
		while (run_count-- > 0) {
			zio_cksum_t zc;
			zio_cksum_t zc_byteswap;

			fletcher_4_byteswap(buf, size, NULL, &zc_byteswap);
			fletcher_4_native(buf, size, NULL, &zc);

			VERIFY0(memcmp(&zc, &zc_ref, sizeof (zc)));
			VERIFY0(memcmp(&zc_byteswap, &zc_ref_byteswap,
			    sizeof (zc_byteswap)));

			/* Test ABD - data */
			abd_fletcher_4_byteswap(abd_data, size, NULL,
			    &zc_byteswap);
			abd_fletcher_4_native(abd_data, size, NULL, &zc);

			VERIFY0(memcmp(&zc, &zc_ref, sizeof (zc)));
			VERIFY0(memcmp(&zc_byteswap, &zc_ref_byteswap,
			    sizeof (zc_byteswap)));

			/* Test ABD - metadata */
			abd_fletcher_4_byteswap(abd_meta, size, NULL,
			    &zc_byteswap);
			abd_fletcher_4_native(abd_meta, size, NULL, &zc);

			VERIFY0(memcmp(&zc, &zc_ref, sizeof (zc)));
			VERIFY0(memcmp(&zc_byteswap, &zc_ref_byteswap,
			    sizeof (zc_byteswap)));

		}

		kmem_free(buf, size);
		abd_free(abd_data);
		abd_free(abd_meta);
	}
}

void
ztest_fletcher_incr(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	void *buf;
	size_t size;
	int *ptr;
	int i;
	zio_cksum_t zc_ref;
	zio_cksum_t zc_ref_bswap;

	hrtime_t end = gethrtime() + NANOSEC;

	while (gethrtime() <= end) {
		int run_count = 100;

		size = ztest_random_blocksize();
		buf = kmem_alloc(size, KM_SLEEP);

		for (i = 0, ptr = buf; i < size / sizeof (*ptr); i++, ptr++)
			*ptr = ztest_random(UINT_MAX);

		VERIFY0(fletcher_4_impl_set("scalar"));
		fletcher_4_native(buf, size, NULL, &zc_ref);
		fletcher_4_byteswap(buf, size, NULL, &zc_ref_bswap);

		VERIFY0(fletcher_4_impl_set("cycle"));

		while (run_count-- > 0) {
			zio_cksum_t zc;
			zio_cksum_t zc_bswap;
			size_t pos = 0;

			ZIO_SET_CHECKSUM(&zc, 0, 0, 0, 0);
			ZIO_SET_CHECKSUM(&zc_bswap, 0, 0, 0, 0);

			while (pos < size) {
				size_t inc = 64 * ztest_random(size / 67);
				/* sometimes add few bytes to test non-simd */
				if (ztest_random(100) < 10)
					inc += P2ALIGN_TYPED(ztest_random(64),
					    sizeof (uint32_t), uint64_t);

				if (inc > (size - pos))
					inc = size - pos;

				fletcher_4_incremental_native(buf + pos, inc,
				    &zc);
				fletcher_4_incremental_byteswap(buf + pos, inc,
				    &zc_bswap);

				pos += inc;
			}

			VERIFY3U(pos, ==, size);

			VERIFY(ZIO_CHECKSUM_EQUAL(zc, zc_ref));
			VERIFY(ZIO_CHECKSUM_EQUAL(zc_bswap, zc_ref_bswap));

			/*
			 * verify if incremental on the whole buffer is
			 * equivalent to non-incremental version
			 */
			ZIO_SET_CHECKSUM(&zc, 0, 0, 0, 0);
			ZIO_SET_CHECKSUM(&zc_bswap, 0, 0, 0, 0);

			fletcher_4_incremental_native(buf, size, &zc);
			fletcher_4_incremental_byteswap(buf, size, &zc_bswap);

			VERIFY(ZIO_CHECKSUM_EQUAL(zc, zc_ref));
			VERIFY(ZIO_CHECKSUM_EQUAL(zc_bswap, zc_ref_bswap));
		}

		kmem_free(buf, size);
	}
}

void
ztest_pool_prefetch_ddt(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	spa_t *spa;

	(void) pthread_rwlock_rdlock(&ztest_name_lock);
	VERIFY0(spa_open(ztest_opts.zo_pool, &spa, FTAG));

	ddt_prefetch_all(spa);

	spa_close(spa, FTAG);
	(void) pthread_rwlock_unlock(&ztest_name_lock);
}

static int
ztest_set_global_vars(void)
{
	for (size_t i = 0; i < ztest_opts.zo_gvars_count; i++) {
		char *kv = ztest_opts.zo_gvars[i];
		VERIFY3U(strlen(kv), <=, ZO_GVARS_MAX_ARGLEN);
		VERIFY3U(strlen(kv), >, 0);
		int err = handle_tunable_option(kv, B_TRUE);
		if (ztest_opts.zo_verbose > 0) {
			(void) printf("setting global var %s ... %s\n", kv,
			    err ? "failed" : "ok");
		}
		if (err != 0) {
			(void) fprintf(stderr,
			    "failed to set global var '%s'\n", kv);
			return (err);
		}
	}
	return (0);
}

static char **
ztest_global_vars_to_zdb_args(void)
{
	char **args = calloc(2*ztest_opts.zo_gvars_count + 1, sizeof (char *));
	char **cur = args;
	if (args == NULL)
		return (NULL);
	for (size_t i = 0; i < ztest_opts.zo_gvars_count; i++) {
		*cur++ = (char *)"-o";
		*cur++ = ztest_opts.zo_gvars[i];
	}
	ASSERT3P(cur, ==, &args[2*ztest_opts.zo_gvars_count]);
	*cur = NULL;
	return (args);
}

/* The end of strings is indicated by a NULL element */
static char *
join_strings(char **strings, const char *sep)
{
	size_t totallen = 0;
	for (char **sp = strings; *sp != NULL; sp++) {
		totallen += strlen(*sp);
		totallen += strlen(sep);
	}
	if (totallen > 0) {
		ASSERT(totallen >= strlen(sep));
		totallen -= strlen(sep);
	}

	size_t buflen = totallen + 1;
	char *o = kmem_alloc(buflen, KM_SLEEP); /* trailing 0 byte */
	o[0] = '\0';
	for (char **sp = strings; *sp != NULL; sp++) {
		size_t would;
		would = strlcat(o, *sp, buflen);
		VERIFY3U(would, <, buflen);
		if (*(sp+1) == NULL) {
			break;
		}
		would = strlcat(o, sep, buflen);
		VERIFY3U(would, <, buflen);
	}
	ASSERT3S(strlen(o), ==, totallen);
	return (o);
}

static int
ztest_check_path(char *path)
{
	struct stat s;
	/* return true on success */
	return (!stat(path, &s));
}

static void
ztest_get_zdb_bin(char *bin, int len)
{
	char *zdb_path;
	char *resolved;
	/*
	 * Try to use $ZDB and in-tree zdb path. If not successful, just
	 * let popen to search through PATH.
	 */
	if ((zdb_path = getenv("ZDB"))) {
		strlcpy(bin, zdb_path, len); /* In env */
		if (!ztest_check_path(bin)) {
			ztest_dump_core = 0;
			fatal(B_TRUE, "invalid ZDB '%s'", bin);
		}
		return;
	}

	resolved = realpath(getexecname(), NULL);
	VERIFY3P(resolved, !=, NULL);
	strlcpy(bin, resolved, len);
	free(resolved);

	if (strstr(bin, ".libs/ztest")) {
		strstr(bin, ".libs/ztest")[0] = '\0'; /* In-tree */
		strcat(bin, "zdb");
		if (ztest_check_path(bin))
			return;
	}
	strcpy(bin, "zdb");
}

static vdev_t *
ztest_random_concrete_vdev_leaf(vdev_t *vd)
{
	if (vd == NULL)
		return (NULL);

	if (vd->vdev_children == 0)
		return (vd);

	vdev_t *eligible[vd->vdev_children];
	int eligible_idx = 0, i;
	for (i = 0; i < vd->vdev_children; i++) {
		vdev_t *cvd = vd->vdev_child[i];
		if (cvd->vdev_top->vdev_removing)
			continue;
		if (cvd->vdev_children > 0 ||
		    (vdev_is_concrete(cvd) && !cvd->vdev_detached)) {
			eligible[eligible_idx++] = cvd;
		}
	}
	VERIFY3S(eligible_idx, >, 0);

	uint64_t child_no = ztest_random(eligible_idx);
	return (ztest_random_concrete_vdev_leaf(eligible[child_no]));
}

void
ztest_initialize(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	spa_t *spa = ztest_spa;
	int error = 0;

	mutex_enter(&ztest_vdev_lock);

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);

	/* Random leaf vdev */
	vdev_t *rand_vd = ztest_random_concrete_vdev_leaf(spa->spa_root_vdev);
	if (rand_vd == NULL) {
		spa_config_exit(spa, SCL_VDEV, FTAG);
		mutex_exit(&ztest_vdev_lock);
		return;
	}

	/*
	 * The random vdev we've selected may change as soon as we
	 * drop the spa_config_lock. We create local copies of things
	 * we're interested in.
	 */
	uint64_t guid = rand_vd->vdev_guid;
	char *path = strdup(rand_vd->vdev_path);
	boolean_t active = rand_vd->vdev_initialize_thread != NULL;

	zfs_dbgmsg("vd %px, guid %llu", rand_vd, (u_longlong_t)guid);
	spa_config_exit(spa, SCL_VDEV, FTAG);

	uint64_t cmd = ztest_random(POOL_INITIALIZE_FUNCS);

	nvlist_t *vdev_guids = fnvlist_alloc();
	nvlist_t *vdev_errlist = fnvlist_alloc();
	fnvlist_add_uint64(vdev_guids, path, guid);
	error = spa_vdev_initialize(spa, vdev_guids, cmd, 0, B_FALSE,
	    vdev_errlist);
	fnvlist_free(vdev_guids);
	fnvlist_free(vdev_errlist);

	switch (cmd) {
	case POOL_INITIALIZE_CANCEL:
		if (ztest_opts.zo_verbose >= 4) {
			(void) printf("Cancel initialize %s", path);
			if (!active)
				(void) printf(" failed (no initialize active)");
			(void) printf("\n");
		}
		break;
	case POOL_INITIALIZE_START:
		if (ztest_opts.zo_verbose >= 4) {
			(void) printf("Start initialize %s", path);
			if (active && error == 0)
				(void) printf(" failed (already active)");
			else if (error != 0)
				(void) printf(" failed (error %d)", error);
			(void) printf("\n");
		}
		break;
	case POOL_INITIALIZE_SUSPEND:
		if (ztest_opts.zo_verbose >= 4) {
			(void) printf("Suspend initialize %s", path);
			if (!active)
				(void) printf(" failed (no initialize active)");
			(void) printf("\n");
		}
		break;
	}
	free(path);
	mutex_exit(&ztest_vdev_lock);
}

void
ztest_trim(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;
	spa_t *spa = ztest_spa;
	int error = 0;

	mutex_enter(&ztest_vdev_lock);

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);

	/* Random leaf vdev */
	vdev_t *rand_vd = ztest_random_concrete_vdev_leaf(spa->spa_root_vdev);
	if (rand_vd == NULL) {
		spa_config_exit(spa, SCL_VDEV, FTAG);
		mutex_exit(&ztest_vdev_lock);
		return;
	}

	/*
	 * The random vdev we've selected may change as soon as we
	 * drop the spa_config_lock. We create local copies of things
	 * we're interested in.
	 */
	uint64_t guid = rand_vd->vdev_guid;
	char *path = strdup(rand_vd->vdev_path);
	boolean_t active = rand_vd->vdev_trim_thread != NULL;

	zfs_dbgmsg("vd %p, guid %llu", rand_vd, (u_longlong_t)guid);
	spa_config_exit(spa, SCL_VDEV, FTAG);

	uint64_t cmd = ztest_random(POOL_TRIM_FUNCS);
	uint64_t rate = 1 << ztest_random(30);
	boolean_t partial = (ztest_random(5) > 0);
	boolean_t secure = (ztest_random(5) > 0);

	nvlist_t *vdev_guids = fnvlist_alloc();
	nvlist_t *vdev_errlist = fnvlist_alloc();
	fnvlist_add_uint64(vdev_guids, path, guid);
	error = spa_vdev_trim(spa, vdev_guids, cmd, rate, partial,
	    secure, vdev_errlist);
	fnvlist_free(vdev_guids);
	fnvlist_free(vdev_errlist);

	switch (cmd) {
	case POOL_TRIM_CANCEL:
		if (ztest_opts.zo_verbose >= 4) {
			(void) printf("Cancel TRIM %s", path);
			if (!active)
				(void) printf(" failed (no TRIM active)");
			(void) printf("\n");
		}
		break;
	case POOL_TRIM_START:
		if (ztest_opts.zo_verbose >= 4) {
			(void) printf("Start TRIM %s", path);
			if (active && error == 0)
				(void) printf(" failed (already active)");
			else if (error != 0)
				(void) printf(" failed (error %d)", error);
			(void) printf("\n");
		}
		break;
	case POOL_TRIM_SUSPEND:
		if (ztest_opts.zo_verbose >= 4) {
			(void) printf("Suspend TRIM %s", path);
			if (!active)
				(void) printf(" failed (no TRIM active)");
			(void) printf("\n");
		}
		break;
	}
	free(path);
	mutex_exit(&ztest_vdev_lock);
}

void
ztest_ddt_prune(ztest_ds_t *zd, uint64_t id)
{
	(void) zd, (void) id;

	spa_t *spa = ztest_spa;
	uint64_t pct = ztest_random(15) + 1;

	(void) ddt_prune_unique_entries(spa, ZPOOL_DDT_PRUNE_PERCENTAGE, pct);
}

/*
 * Verify pool integrity by running zdb.
 */
static void
ztest_run_zdb(uint64_t guid)
{
	int status;
	char *bin;
	char *zdb;
	char *zbuf;
	const int len = MAXPATHLEN + MAXNAMELEN + 20;
	FILE *fp;
	boolean_t leaked = B_FALSE;
	int nshown = 0;
	char *hit;

	bin = kmem_alloc(len, KM_SLEEP);
	zdb = kmem_alloc(len, KM_SLEEP);
	zbuf = kmem_alloc(1024, KM_SLEEP);

	ztest_get_zdb_bin(bin, len);

	char **set_gvars_args = ztest_global_vars_to_zdb_args();
	if (set_gvars_args == NULL) {
		fatal(B_FALSE, "Failed to allocate memory in "
		    "ztest_global_vars_to_zdb_args(). Cannot run zdb.\n");
	}
	char *set_gvars_args_joined = join_strings(set_gvars_args, " ");
	free(set_gvars_args);

	size_t would = snprintf(zdb, len,
	    "%s -bcc%s%s -G -d -Y -e -y %s -p %s %"PRIu64,
	    bin,
	    ztest_opts.zo_verbose >= 3 ? "s" : "",
	    ztest_opts.zo_verbose >= 4 ? "v" : "",
	    set_gvars_args_joined,
	    ztest_opts.zo_dir,
	    guid);
	ASSERT3U(would, <, len);

	kmem_free(set_gvars_args_joined, strlen(set_gvars_args_joined) + 1);

	if (ztest_opts.zo_verbose >= 5)
		(void) printf("Executing %s\n", zdb);

	fp = popen(zdb, "r");

	while (fgets(zbuf, 1024, fp) != NULL) {
		if (ztest_opts.zo_verbose >= 3)
			(void) printf("%s", zbuf);

		/*
		 * zdb reports space that no block accounts for without failing,
		 * and a block that is freed with another extent than it was
		 * allocated with leaves exactly that.  Say what it found, since
		 * the exit status alone does not.
		 */
		if (!ztest_pe_enabled())
			continue;
		hit = strstr(zbuf, "leaked space");
		if (hit != NULL)
			leaked = B_TRUE;
		else
			hit = strstr(zbuf, "error");
		if (hit != NULL && ztest_opts.zo_verbose < 3 && nshown < 10) {
			/* zdb separates its progress reports with a CR */
			while (hit > zbuf && hit[-1] != '\r')
				hit--;
			(void) printf("zdb: %s%s", hit,
			    strchr(hit, '\n') != NULL ? "" : "\n");
			nshown++;
		}
	}

	status = pclose(fp);

	if (status == 0 && !leaked)
		goto out;

	ztest_dump_core = 0;
	if (status == 0)
		fatal(B_FALSE, "'%s' reported leaked space", zdb);
	if (WIFEXITED(status))
		fatal(B_FALSE, "'%s' exit code %d", zdb, WEXITSTATUS(status));
	else
		fatal(B_FALSE, "'%s' died with signal %d",
		    zdb, WTERMSIG(status));
out:
	kmem_free(bin, len);
	kmem_free(zdb, len);
	kmem_free(zbuf, 1024);
}

static void
ztest_walk_pool_directory(const char *header)
{
	spa_t *spa = NULL;

	if (ztest_opts.zo_verbose >= 6)
		(void) puts(header);

	spa_namespace_enter(FTAG);
	while ((spa = spa_next(spa)) != NULL)
		if (ztest_opts.zo_verbose >= 6)
			(void) printf("\t%s\n", spa_name(spa));
	spa_namespace_exit(FTAG);
}

static void
ztest_spa_import_export(char *oldname, char *newname)
{
	nvlist_t *config, *newconfig;
	uint64_t pool_guid;
	spa_t *spa;
	int error;

	if (ztest_opts.zo_verbose >= 4) {
		(void) printf("import/export: old = %s, new = %s\n",
		    oldname, newname);
	}

	/*
	 * Clean up from previous runs.
	 */
	(void) spa_destroy(newname);

	/*
	 * Get the pool's configuration and guid.
	 */
	VERIFY0(spa_open(oldname, &spa, FTAG));

	/*
	 * Kick off a scrub to tickle scrub/export races.
	 */
	if (ztest_random(2) == 0)
		(void) spa_scan(spa, POOL_SCAN_SCRUB, 0);

	pool_guid = spa_guid(spa);
	spa_close(spa, FTAG);

	ztest_walk_pool_directory("pools before export");

	/*
	 * Export it.
	 */
	VERIFY0(spa_export(oldname, &config, B_FALSE, B_FALSE));

	ztest_walk_pool_directory("pools after export");

	/*
	 * Try to import it.
	 */
	newconfig = spa_tryimport(config);
	ASSERT3P(newconfig, !=, NULL);
	fnvlist_free(newconfig);

	/*
	 * Import it under the new name.
	 */
	error = spa_import(newname, config, NULL, 0);
	if (error != 0) {
		dump_nvlist(config, 0);
		fatal(B_FALSE, "couldn't import pool %s as %s: error %u",
		    oldname, newname, error);
	}

	ztest_walk_pool_directory("pools after import");

	/*
	 * Try to import it again -- should fail with EEXIST.
	 */
	VERIFY3U(EEXIST, ==, spa_import(newname, config, NULL, 0));

	/*
	 * Try to import it under a different name -- should fail with EEXIST.
	 */
	VERIFY3U(EEXIST, ==, spa_import(oldname, config, NULL, 0));

	/*
	 * Verify that the pool is no longer visible under the old name.
	 */
	VERIFY3U(ENOENT, ==, spa_open(oldname, &spa, FTAG));

	/*
	 * Verify that we can open and close the pool using the new name.
	 */
	VERIFY0(spa_open(newname, &spa, FTAG));
	ASSERT3U(pool_guid, ==, spa_guid(spa));
	spa_close(spa, FTAG);

	fnvlist_free(config);
}

static void
ztest_resume(spa_t *spa)
{
	if (spa_suspended(spa) && ztest_opts.zo_verbose >= 6)
		(void) printf("resuming from suspended state\n");
	spa_vdev_state_enter(spa, SCL_NONE);
	vdev_clear(spa, NULL);
	(void) spa_vdev_state_exit(spa, NULL, 0);
	(void) zio_resume(spa);
}

static __attribute__((noreturn)) void
ztest_resume_thread(void *arg)
{
	spa_t *spa = arg;

	/*
	 * Synthesize aged DDT entries for ddt prune testing
	 */
	ddt_prune_artificial_age = B_TRUE;
	if (ztest_opts.zo_verbose >= 3)
		ddt_dump_prune_histogram = B_TRUE;

	while (!ztest_exiting) {
		if (spa_suspended(spa))
			ztest_resume(spa);
		(void) poll(NULL, 0, 100);

		/*
		 * Periodically change the zfs_compressed_arc_enabled setting.
		 */
		if (ztest_random(10) == 0)
			zfs_compressed_arc_enabled = ztest_random(2);

		/*
		 * Periodically change the zfs_abd_scatter_enabled setting.
		 */
		if (ztest_random(10) == 0)
			zfs_abd_scatter_enabled = ztest_random(2);
	}

	thread_exit();
}

static __attribute__((noreturn)) void
ztest_deadman_thread(void *arg)
{
	ztest_shared_t *zs = arg;
	spa_t *spa = ztest_spa;
	hrtime_t delay, overdue, last_run = gethrtime();

	delay = (zs->zs_thread_stop - zs->zs_thread_start) +
	    MSEC2NSEC(zfs_deadman_synctime_ms);

	while (!ztest_exiting) {
		/*
		 * Wait for the delay timer while checking occasionally
		 * if we should stop.
		 */
		if (gethrtime() < last_run + delay) {
			(void) poll(NULL, 0, 1000);
			continue;
		}

		/*
		 * If the pool is suspended then fail immediately. Otherwise,
		 * check to see if the pool is making any progress. If
		 * vdev_deadman() discovers that there hasn't been any recent
		 * I/Os then it will end up aborting the tests.
		 */
		if (spa_suspended(spa) || spa->spa_root_vdev == NULL) {
			fatal(B_FALSE,
			    "aborting test after %llu seconds because "
			    "pool has transitioned to a suspended state.",
			    (u_longlong_t)zfs_deadman_synctime_ms / 1000);
		}
		vdev_deadman(spa->spa_root_vdev, FTAG);

		/*
		 * If the process doesn't complete within a grace period of
		 * zfs_deadman_synctime_ms over the expected finish time,
		 * then it may be hung and is terminated.
		 */
		overdue = zs->zs_proc_stop + MSEC2NSEC(zfs_deadman_synctime_ms);
		if (gethrtime() > overdue) {
			fatal(B_FALSE,
			    "aborting test after %llu seconds because "
			    "the process is overdue for termination.",
			    (gethrtime() - zs->zs_proc_start) / NANOSEC);
		}

		(void) printf("ztest has been running for %lld seconds\n",
		    (gethrtime() - zs->zs_proc_start) / NANOSEC);

		last_run = gethrtime();
		delay = MSEC2NSEC(zfs_deadman_checktime_ms);
	}

	thread_exit();
}

static void
ztest_execute(int test, ztest_info_t *zi, uint64_t id)
{
	ztest_ds_t *zd = &ztest_ds[id % ztest_opts.zo_datasets];
	ztest_shared_callstate_t *zc = ZTEST_GET_SHARED_CALLSTATE(test);
	hrtime_t functime = gethrtime();
	int i;

	for (i = 0; i < zi->zi_iters; i++)
		zi->zi_func(zd, id);

	functime = gethrtime() - functime;

	atomic_add_64(&zc->zc_count, 1);
	atomic_add_64(&zc->zc_time, functime);

	if (ztest_opts.zo_verbose >= 4)
		(void) printf("%6.2f sec in %s\n",
		    (double)functime / NANOSEC, zi->zi_funcname);
}

typedef struct ztest_raidz_expand_io {
	uint64_t	rzx_id;
	uint64_t	rzx_amount;
	uint64_t	rzx_bufsize;
	const void	*rzx_buffer;
	uint64_t	rzx_alloc_max;
	spa_t		*rzx_spa;
} ztest_expand_io_t;

#undef OD_ARRAY_SIZE
#define	OD_ARRAY_SIZE	10

/*
 * Write a request amount of data to some dataset objects.
 * There will be ztest_opts.zo_threads count of these running in parallel.
 */
static __attribute__((noreturn)) void
ztest_rzx_thread(void *arg)
{
	ztest_expand_io_t *info = (ztest_expand_io_t *)arg;
	ztest_od_t *od;
	int batchsize;
	int od_size;
	ztest_ds_t *zd = &ztest_ds[info->rzx_id % ztest_opts.zo_datasets];
	spa_t *spa = info->rzx_spa;

	od_size = sizeof (ztest_od_t) * OD_ARRAY_SIZE;
	od = kmem_alloc(od_size, KM_SLEEP);
	batchsize = OD_ARRAY_SIZE;

	/* Create objects to write to */
	for (int b = 0; b < batchsize; b++) {
		ztest_od_init(od + b, info->rzx_id, FTAG, b,
		    DMU_OT_UINT64_OTHER, 0, 0, 0);
	}
	if (ztest_object_init(zd, od, od_size, B_FALSE) != 0) {
		kmem_free(od, od_size);
		thread_exit();
	}

	for (uint64_t offset = 0, written = 0; written < info->rzx_amount;
	    offset += info->rzx_bufsize) {
		/* write to 10 objects */
		for (int i = 0; i < batchsize && written < info->rzx_amount;
		    i++) {
			(void) pthread_rwlock_rdlock(&zd->zd_zilog_lock);
			ztest_write(zd, od[i].od_object, offset,
			    info->rzx_bufsize, info->rzx_buffer);
			(void) pthread_rwlock_unlock(&zd->zd_zilog_lock);
			written += info->rzx_bufsize;
		}
		txg_wait_synced(spa_get_dsl(spa), 0);
		/* due to inflation, we'll typically bail here */
		if (metaslab_class_get_alloc(spa_normal_class(spa)) >
		    info->rzx_alloc_max) {
			break;
		}
	}

	/* Remove a few objects to leave some holes in allocation space */
	mutex_enter(&zd->zd_dirobj_lock);
	(void) ztest_remove(zd, od, 2);
	mutex_exit(&zd->zd_dirobj_lock);

	kmem_free(od, od_size);

	thread_exit();
}

static __attribute__((noreturn)) void
ztest_thread(void *arg)
{
	int rand;
	uint64_t id = (uintptr_t)arg;
	ztest_shared_t *zs = ztest_shared;
	uint64_t call_next;
	hrtime_t now;
	ztest_info_t *zi;
	ztest_shared_callstate_t *zc;

	while ((now = gethrtime()) < zs->zs_thread_stop) {
		/*
		 * See if it's time to force a crash.
		 */
		if (now > zs->zs_thread_kill &&
		    raidz_expand_pause_point == RAIDZ_EXPAND_PAUSE_NONE) {
			ztest_kill(zs);
		}

		/*
		 * If we're getting ENOSPC with some regularity, stop.
		 */
		if (zs->zs_enospc_count > 10)
			break;

		/*
		 * Pick a random function to execute.
		 */
		rand = ztest_random(ZTEST_FUNCS);
		zi = &ztest_info[rand];
		zc = ZTEST_GET_SHARED_CALLSTATE(rand);
		call_next = zc->zc_next;

		if (now >= call_next &&
		    atomic_cas_64(&zc->zc_next, call_next, call_next +
		    ztest_random(2 * zi->zi_interval[0] + 1)) == call_next) {
			ztest_execute(rand, zi, id);
		}
	}

	thread_exit();
}

static void
ztest_dataset_name(char *dsname, const char *pool, int d)
{
	(void) snprintf(dsname, ZFS_MAX_DATASET_NAME_LEN, "%s/ds_%d", pool, d);
}

static void
ztest_dataset_destroy(int d)
{
	char name[ZFS_MAX_DATASET_NAME_LEN];
	int t;

	ztest_dataset_name(name, ztest_opts.zo_pool, d);

	if (ztest_opts.zo_verbose >= 3)
		(void) printf("Destroying %s to free up space\n", name);

	/*
	 * Cleanup any non-standard clones and snapshots.  In general,
	 * ztest thread t operates on dataset (t % zopt_datasets),
	 * so there may be more than one thing to clean up.
	 */
	for (t = d; t < ztest_opts.zo_threads;
	    t += ztest_opts.zo_datasets)
		ztest_dsl_dataset_cleanup(name, t);

	(void) dmu_objset_find(name, ztest_objset_destroy_cb, NULL,
	    DS_FIND_SNAPSHOTS | DS_FIND_CHILDREN);
}

static void
ztest_dataset_dirobj_verify(ztest_ds_t *zd)
{
	uint64_t usedobjs, dirobjs, scratch;

	/*
	 * ZTEST_DIROBJ is the object directory for the entire dataset.
	 * Therefore, the number of objects in use should equal the
	 * number of ZTEST_DIROBJ entries, +1 for ZTEST_DIROBJ itself.
	 * If not, we have an object leak.
	 *
	 * Note that we can only check this in ztest_dataset_open(),
	 * when the open-context and syncing-context values agree.
	 * That's because zap_count() returns the open-context value,
	 * while dmu_objset_space() returns the rootbp fill count.
	 */
	VERIFY0(zap_count(zd->zd_os, ZTEST_DIROBJ, &dirobjs));
	dmu_objset_space(zd->zd_os, &scratch, &scratch, &usedobjs, &scratch);
	ASSERT3U(dirobjs + 1, ==, usedobjs);
}

static int
ztest_dataset_open(int d)
{
	ztest_ds_t *zd = &ztest_ds[d];
	uint64_t committed_seq = ZTEST_GET_SHARED_DS(d)->zd_seq;
	objset_t *os;
	zilog_t *zilog;
	char name[ZFS_MAX_DATASET_NAME_LEN];
	int error;

	ztest_dataset_name(name, ztest_opts.zo_pool, d);

	if (ztest_opts.zo_verbose >= 6)
		(void) printf("Opening %s\n", name);

	(void) pthread_rwlock_rdlock(&ztest_name_lock);

	error = ztest_dataset_create(name);
	if (error == ENOSPC) {
		(void) pthread_rwlock_unlock(&ztest_name_lock);
		ztest_record_enospc(FTAG);
		return (error);
	}
	ASSERT(error == 0 || error == EEXIST);

	VERIFY0(ztest_dmu_objset_own(name, DMU_OST_OTHER, B_FALSE,
	    B_TRUE, zd, &os));
	(void) pthread_rwlock_unlock(&ztest_name_lock);

	ztest_zd_init(zd, ZTEST_GET_SHARED_DS(d), os);

	zilog = zd->zd_zilog;

	if (zilog->zl_header->zh_claim_lr_seq != 0 &&
	    zilog->zl_header->zh_claim_lr_seq < committed_seq)
		fatal(B_FALSE, "missing log records: "
		    "claimed %"PRIu64" < committed %"PRIu64"",
		    zilog->zl_header->zh_claim_lr_seq, committed_seq);

	ztest_dataset_dirobj_verify(zd);

	zil_replay(os, zd, ztest_replay_vector);

	ztest_dataset_dirobj_verify(zd);

	if (ztest_opts.zo_verbose >= 6)
		(void) printf("%s replay %"PRIu64" blocks, "
		    "%"PRIu64" records, seq %"PRIu64"\n",
		    zd->zd_name,
		    zilog->zl_parse_blk_count,
		    zilog->zl_parse_lr_count,
		    zilog->zl_replaying_seq);

	zilog = zil_open(os, ztest_get_data, NULL);

	if (zilog->zl_replaying_seq != 0 &&
	    zilog->zl_replaying_seq < committed_seq)
		fatal(B_FALSE, "missing log records: "
		    "replayed %"PRIu64" < committed %"PRIu64"",
		    zilog->zl_replaying_seq, committed_seq);

	return (0);
}

static void
ztest_dataset_close(int d)
{
	ztest_ds_t *zd = &ztest_ds[d];

	zil_close(zd->zd_zilog);
	dmu_objset_disown(zd->zd_os, B_TRUE, zd);

	ztest_zd_fini(zd);
}

static int
ztest_replay_zil_cb(const char *name, void *arg)
{
	(void) arg;
	objset_t *os;
	ztest_ds_t *zdtmp;

	VERIFY0(ztest_dmu_objset_own(name, DMU_OST_ANY, B_TRUE,
	    B_TRUE, FTAG, &os));

	zdtmp = kmem_alloc(sizeof (ztest_ds_t), KM_SLEEP);

	ztest_zd_init(zdtmp, NULL, os);
	zil_replay(os, zdtmp, ztest_replay_vector);
	ztest_zd_fini(zdtmp);

	if (dmu_objset_zil(os)->zl_parse_lr_count != 0 &&
	    ztest_opts.zo_verbose >= 6) {
		zilog_t *zilog = dmu_objset_zil(os);

		(void) printf("%s replay %"PRIu64" blocks, "
		    "%"PRIu64" records, seq %"PRIu64"\n",
		    name,
		    zilog->zl_parse_blk_count,
		    zilog->zl_parse_lr_count,
		    zilog->zl_replaying_seq);
	}

	kmem_free(zdtmp, sizeof (ztest_ds_t));

	dmu_objset_disown(os, B_TRUE, FTAG);
	return (0);
}

/* Sector-aligned, non-power-of-two sizes from an observed failure. */
#define	ZTEST_DMU_SYNC_SMALL_SIZE	(340 * 1024)
#define	ZTEST_DMU_SYNC_LARGE_SIZE	(527 * 1024)
#define	ZTEST_DMU_SYNC_PATTERN_WORDS	32

static void
ztest_dmu_sync_fill(void *buf, size_t size, uint64_t state)
{
	uint64_t pattern[ZTEST_DMU_SYNC_PATTERN_WORDS];
	uint64_t *words = buf;

	ASSERT0(size % sizeof (*words));
	for (size_t i = 0; i < ARRAY_SIZE(pattern); i++) {
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;
		pattern[i] = state;
	}
	for (size_t i = 0; i < size / sizeof (*words); i++)
		words[i] = pattern[i % ARRAY_SIZE(pattern)];
}

static int
ztest_dmu_sync_vdev_compare(const void *x1, const void *x2)
{
	const uint64_t v1 = ((const zil_vdev_node_t *)x1)->zv_vdev;
	const uint64_t v2 = ((const zil_vdev_node_t *)x2)->zv_vdev;

	return (TREE_CMP(v1, v2));
}

static lwb_t *
ztest_dmu_sync_lwb_alloc(void)
{
	lwb_t *lwb = kmem_zalloc(sizeof (*lwb), KM_SLEEP);

	lwb->lwb_state = LWB_STATE_CLOSED;
	avl_create(&lwb->lwb_vdev_tree, ztest_dmu_sync_vdev_compare,
	    sizeof (zil_vdev_node_t), offsetof(zil_vdev_node_t, zv_node));
	mutex_init(&lwb->lwb_lock, NULL, MUTEX_DEFAULT, NULL);

	return (lwb);
}

static void
ztest_dmu_sync_lwb_free(lwb_t *lwb)
{
	void *cookie = NULL;
	zil_vdev_node_t *zv;

	while ((zv = avl_destroy_nodes(&lwb->lwb_vdev_tree,
	    &cookie)) != NULL)
		kmem_free(zv, sizeof (*zv));
	mutex_destroy(&lwb->lwb_lock);
	avl_destroy(&lwb->lwb_vdev_tree);
	kmem_free(lwb, sizeof (*lwb));
}

/*
 * Verify that syncing an overridden dirty record uses the size of that
 * record's data, rather than the size of the live dbuf.  The latter may
 * already have changed in a newer transaction group.
 */
static void
ztest_dmu_sync_blocksize_change(spa_t *spa, uint64_t old_size,
    uint64_t new_size, const char *direction)
{
	char name[ZFS_MAX_DATASET_NAME_LEN];
	ztest_ds_t *zd = kmem_zalloc(sizeof (*zd), KM_SLEEP);
	ztest_od_t od;
	objset_t *os;
	dmu_buf_t *dbuf;
	dmu_buf_impl_t *db;
	dnode_t *dn;
	dbuf_dirty_record_t *dr;
	dmu_tx_t *dirty_tx, *resize_tx;
	uint64_t dirty_txg, resize_txg;
	blkptr_t bp, override_bp;
	lr_write_t lr = { 0 };
	zio_prop_t zp;
	zio_t *pio, *sync_gate;
	lwb_t *lwb;
	void *initial = kmem_alloc(old_size, KM_SLEEP);
	void *target = kmem_alloc(old_size, KM_SLEEP);
	void *synced = kmem_alloc(old_size, KM_SLEEP);
	void *result = kmem_alloc(new_size, KM_SLEEP);

	(void) snprintf(name, sizeof (name), "%s/dmu_sync_blocksize_%s",
	    ztest_opts.zo_pool, direction);
	(void) dmu_objset_find(name, ztest_objset_destroy_cb, NULL,
	    DS_FIND_CHILDREN | DS_FIND_SNAPSHOTS);

	VERIFY0(ztest_dataset_create_encrypted(name,
	    ZIO_CRYPT_AES_256_GCM));
	VERIFY0(ztest_dsl_prop_set_uint64(name, ZFS_PROP_DEDUP,
	    ZIO_CHECKSUM_SHA256, B_FALSE));
	VERIFY0(ztest_dsl_prop_set_uint64(name, ZFS_PROP_COMPRESSION,
	    ZIO_COMPRESS_ZSTD, B_FALSE));

	VERIFY0(ztest_dmu_objset_own(name, DMU_OST_OTHER, B_FALSE, B_TRUE,
	    zd, &os));
	ztest_zd_init(zd, NULL, os);
	zilog_t *zilog = zil_open(os, ztest_get_data, NULL);

	ztest_od_init(&od, 0, __func__, 0, DMU_OT_UINT64_OTHER, old_size,
	    0, 0);
	VERIFY0(ztest_object_init(zd, &od, sizeof (od), B_FALSE));

	/* Establish the object and its initial block on disk. */
	ztest_dmu_sync_fill(initial, old_size,
	    0x0123456789abcdefULL);
	VERIFY0(ztest_write(zd, od.od_object, 0, old_size, initial));
	VERIFY0(zil_commit(zilog, od.od_object));
	txg_wait_synced(spa_get_dsl(spa), 0);

	VERIFY0(dmu_buf_hold(os, od.od_object, 0, FTAG, &dbuf,
	    DMU_READ_NO_PREFETCH));
	db = (dmu_buf_impl_t *)dbuf;
	VERIFY0(dnode_hold(os, od.od_object, FTAG, &dn));
	VERIFY(os->os_encrypted);
	dmu_write_policy(os, dn, 0, 0, &zp);
	VERIFY(zp.zp_dedup);
	VERIFY(zp.zp_encrypt);
	VERIFY3U(zp.zp_compress, ==, ZIO_COMPRESS_ZSTD);
	VERIFY3U(zp.zp_type, ==, DMU_OT_UINT64_OTHER);

	ztest_dmu_sync_fill(target, old_size,
	    0xfedcba9876543210ULL);
	dirty_tx = dmu_tx_create(os);
	dmu_tx_hold_write(dirty_tx, od.od_object, 0, old_size);
	VERIFY0(dmu_tx_assign(dirty_tx,
	    DMU_TX_NOWAIT | DMU_TX_NOTHROTTLE));
	dirty_txg = dmu_tx_get_txg(dirty_tx);
	dmu_write(os, od.od_object, 0, old_size, target, dirty_tx,
	    DMU_READ_PREFETCH);

	/*
	 * Call the same get-data callback used by zil_commit(), but drive its
	 * parent ZIO directly.  This gives exact control over dmu_sync()
	 * completion and avoids the ZIL commit machinery, whose fallback
	 * paths may block waiting for the transaction group this test holds
	 * open via the assigned dirty transaction.
	 */
	lr.lr_common.lrc_txg = dirty_txg;
	lr.lr_foid = od.od_object;
	lr.lr_offset = 0;
	lr.lr_length = old_size;
	BP_ZERO(&lr.lr_blkptr);
	lwb = ztest_dmu_sync_lwb_alloc();
	pio = zio_root(spa, NULL, NULL, ZIO_FLAG_CANFAIL);
	int error = ztest_get_data(zd, 0, &lr, NULL, lwb, pio);
	int io_error = zio_wait(pio);
	if (error == 0)
		error = io_error;
	ztest_dmu_sync_lwb_free(lwb);
	VERIFY0(error);

	mutex_enter(&db->db_mtx);
	dr = list_head(&db->db_dirty_records);
	VERIFY3P(dr, !=, NULL);
	VERIFY3U(dr->dr_txg, ==, dirty_txg);
	VERIFY3U(dr->dt.dl.dr_override_state, ==, DR_OVERRIDDEN);
	VERIFY3U(arc_buf_lsize(dr->dt.dl.dr_data), ==, old_size);
	VERIFY3U(arc_buf_size(dr->dt.dl.dr_data), ==, old_size);
	VERIFY(!dr->dt.dl.dr_nopwrite);
	VERIFY(!BP_IS_HOLE(&dr->dt.dl.dr_overridden_by));
	VERIFY(!BP_IS_EMBEDDED(&dr->dt.dl.dr_overridden_by));
	VERIFY(BP_IS_ENCRYPTED(&dr->dt.dl.dr_overridden_by));
	VERIFY(!BP_GET_DEDUP(&dr->dt.dl.dr_overridden_by));
	VERIFY3U(BP_GET_LSIZE(&dr->dt.dl.dr_overridden_by), ==, old_size);
	VERIFY(BP_EQUAL(&dr->dt.dl.dr_overridden_by, &lr.lr_blkptr));
	mutex_exit(&db->db_mtx);

	resize_tx = dmu_tx_create(os);
	dmu_tx_hold_write(resize_tx, od.od_object, 0, new_size);

	/*
	 * spa_sync() waits for this per-txg root before syncing any dbufs.
	 * Leave one child unissued while the old transaction commits and the
	 * resize enters the next txg, then issue it to release syncing.
	 */
	sync_gate = zio_null(spa->spa_txg_zio[dirty_txg & TXG_MASK], spa,
	    NULL, NULL, NULL, 0);
	dmu_tx_commit(dirty_tx);
	txg_wait_open(spa_get_dsl(spa), dirty_txg + 1, B_TRUE);

	VERIFY0(dmu_tx_assign(resize_tx,
	    DMU_TX_NOWAIT | DMU_TX_NOTHROTTLE));
	resize_txg = dmu_tx_get_txg(resize_tx);
	VERIFY3U(resize_txg, >, dirty_txg);

	VERIFY0(dnode_set_blksz(dn, new_size, 0, resize_tx));

	mutex_enter(&db->db_mtx);
	VERIFY3U(db->db.db_size, ==, new_size);
	dr = list_head(&db->db_dirty_records);
	VERIFY3P(dr, !=, NULL);
	VERIFY3U(dr->dr_txg, ==, resize_txg);
	dr = list_next(&db->db_dirty_records, dr);
	VERIFY3P(dr, !=, NULL);
	VERIFY3U(dr->dr_txg, ==, dirty_txg);
	VERIFY3U(dr->dt.dl.dr_override_state, ==, DR_OVERRIDDEN);
	VERIFY3U(arc_buf_lsize(dr->dt.dl.dr_data), ==, old_size);
	VERIFY3U(arc_buf_size(dr->dt.dl.dr_data), ==, old_size);
	VERIFY3P(dr->dt.dl.dr_data, !=, db->db_buf);
	override_bp = dr->dt.dl.dr_overridden_by;
	mutex_exit(&db->db_mtx);

	zio_nowait(sync_gate);
	txg_wait_synced(spa_get_dsl(spa), dirty_txg);

	/* The newer dirty record has not been allowed to sync yet. */
	db_lock_type_t dblt = dmu_buf_lock_parent(db, RW_READER, FTAG);
	VERIFY3P(db->db_blkptr, !=, NULL);
	bp = *db->db_blkptr;
	dmu_buf_unlock_parent(db, dblt, FTAG);
	VERIFY(!BP_IS_HOLE(&bp));
	VERIFY(!BP_EQUAL(&bp, &override_bp));
	VERIFY3U(BP_GET_LSIZE(&bp), ==, old_size);
	VERIFY(BP_IS_ENCRYPTED(&bp));

	zbookmark_phys_t zb;
	SET_BOOKMARK(&zb, dmu_objset_id(os), od.od_object, 0, 0);
	abd_t *abd = abd_get_from_buf(synced, old_size);
	VERIFY0(zio_wait(zio_read(NULL, spa, &bp, abd, old_size, NULL, NULL,
	    ZIO_PRIORITY_SYNC_READ, ZIO_FLAG_CANFAIL, &zb)));
	abd_free(abd);
	VERIFY0(memcmp(synced, target, old_size));

	dmu_tx_commit(resize_tx);
	txg_wait_synced(spa_get_dsl(spa), resize_txg);

	VERIFY0(dmu_read(os, od.od_object, 0, new_size, result,
	    DMU_READ_NO_PREFETCH));
	VERIFY0(memcmp(result, target, MIN(old_size, new_size)));
	for (size_t i = old_size; i < new_size; i++)
		VERIFY3U(((uint8_t *)result)[i], ==, 0);

	dmu_buf_rele(dbuf, FTAG);
	dnode_rele(dn, FTAG);
	zil_close(zilog);
	dmu_objset_disown(os, B_TRUE, zd);
	ztest_zd_fini(zd);
	kmem_free(zd, sizeof (*zd));

	(void) dmu_objset_find(name, ztest_objset_destroy_cb, NULL,
	    DS_FIND_CHILDREN | DS_FIND_SNAPSHOTS);
	txg_wait_synced(spa_get_dsl(spa), 0);

	kmem_free(initial, old_size);
	kmem_free(target, old_size);
	kmem_free(synced, old_size);
	kmem_free(result, new_size);
}

/*
 * Run the blocksize-change scenarios once per pool creation.  The test
 * gates spa_txg_zio to control sync ordering and asserts exact dirty
 * record state, so it must run single-threaded on a quiet pool: a
 * one-shot here in ztest_init(), like ztest_freeze(), rather than a
 * ztest_info_t entry.
 */
static void
ztest_dmu_sync_blocksize_tests(spa_t *spa)
{
	ztest_dmu_sync_blocksize_change(spa, ZTEST_DMU_SYNC_SMALL_SIZE,
	    ZTEST_DMU_SYNC_LARGE_SIZE, "growth");
	ztest_dmu_sync_blocksize_change(spa, ZTEST_DMU_SYNC_LARGE_SIZE,
	    ZTEST_DMU_SYNC_SMALL_SIZE, "shrink");
}

static void
ztest_freeze(void)
{
	ztest_ds_t *zd = &ztest_ds[0];
	spa_t *spa;
	int numloops = 0;

	/* freeze not supported during RAIDZ expansion */
	if (ztest_opts.zo_raid_do_expand)
		return;

	if (ztest_opts.zo_verbose >= 3)
		(void) printf("testing spa_freeze()...\n");

	raidz_scratch_verify();
	kernel_init(SPA_MODE_READ | SPA_MODE_WRITE);
	VERIFY0(spa_open(ztest_opts.zo_pool, &spa, FTAG));
	VERIFY0(ztest_dataset_open(0));
	ztest_spa = spa;

	/*
	 * Force the first log block to be transactionally allocated.
	 * We have to do this before we freeze the pool -- otherwise
	 * the log chain won't be anchored.
	 */
	while (BP_IS_HOLE(&zd->zd_zilog->zl_header->zh_log)) {
		ztest_dmu_object_alloc_free(zd, 0);
		VERIFY0(zil_commit(zd->zd_zilog, 0));
	}

	txg_wait_synced(spa_get_dsl(spa), 0);

	/*
	 * Freeze the pool.  This stops spa_sync() from doing anything,
	 * so that the only way to record changes from now on is the ZIL.
	 */
	spa_freeze(spa);

	/*
	 * Because it is hard to predict how much space a write will actually
	 * require beforehand, we leave ourselves some fudge space to write over
	 * capacity.
	 */
	uint64_t capacity = metaslab_class_get_space(spa_normal_class(spa)) / 2;

	/*
	 * Run tests that generate log records but don't alter the pool config
	 * or depend on DSL sync tasks (snapshots, objset create/destroy, etc).
	 * We do a txg_wait_synced() after each iteration to force the txg
	 * to increase well beyond the last synced value in the uberblock.
	 * The ZIL should be OK with that.
	 *
	 * Run a random number of times less than zo_maxloops and ensure we do
	 * not run out of space on the pool.
	 */
	while (ztest_random(10) != 0 &&
	    numloops++ < ztest_opts.zo_maxloops &&
	    metaslab_class_get_alloc(spa_normal_class(spa)) < capacity) {
		ztest_od_t od;
		ztest_od_init(&od, 0, FTAG, 0, DMU_OT_UINT64_OTHER, 0, 0, 0);
		VERIFY0(ztest_object_init(zd, &od, sizeof (od), B_FALSE));
		ztest_io(zd, od.od_object,
		    ztest_random(ZTEST_RANGE_LOCKS) << SPA_MAXBLOCKSHIFT);
		txg_wait_synced(spa_get_dsl(spa), 0);
	}

	/*
	 * Commit all of the changes we just generated.
	 */
	VERIFY0(zil_commit(zd->zd_zilog, 0));
	txg_wait_synced(spa_get_dsl(spa), 0);

	/*
	 * Close our dataset and close the pool.
	 */
	ztest_dataset_close(0);
	spa_close(spa, FTAG);
	kernel_fini();

	/*
	 * Open and close the pool and dataset to induce log replay.
	 */
	raidz_scratch_verify();
	kernel_init(SPA_MODE_READ | SPA_MODE_WRITE);
	VERIFY0(spa_open(ztest_opts.zo_pool, &spa, FTAG));
	ASSERT3U(spa_freeze_txg(spa), ==, UINT64_MAX);
	VERIFY0(ztest_dataset_open(0));
	ztest_spa = spa;
	txg_wait_synced(spa_get_dsl(spa), 0);
	ztest_dataset_close(0);
	ztest_reguid(NULL, 0);

	spa_close(spa, FTAG);
	kernel_fini();
}

static nvlist_t *
ztest_refresh_config(void *unused, nvlist_t *tryconfig)
{
	(void) unused;
	return (spa_tryimport(tryconfig));
}

/*
 * A pool that ztest created lives in its own directory and only this
 * process imports it, so a pool of that name in the kernel is irrelevant.
 * Asking the kernel, as libzpool_config_ops does, fails when /dev/zfs is
 * absent.  With --use-existing-pool the pool may be one the kernel has
 * imported, so the kernel is still asked then.
 */
static int
ztest_pool_active(void *unused, const char *name, uint64_t guid,
    boolean_t *isactive)
{
	(void) unused, (void) name, (void) guid;
	*isactive = B_FALSE;
	return (0);
}

static pool_config_ops_t ztest_config_ops = {
	.pco_refresh_config = ztest_refresh_config,
	.pco_pool_active = ztest_pool_active,
};

static void
ztest_import_impl(void)
{
	importargs_t args = { 0 };
	nvlist_t *cfg = NULL;
	int nsearch = 1;
	char *searchdirs[nsearch];
	int flags = ZFS_IMPORT_MISSING_LOG;

	searchdirs[0] = ztest_opts.zo_dir;
	args.paths = nsearch;
	args.path = searchdirs;
	args.can_be_active = B_FALSE;

	libpc_handle_t lpch = {
		.lpc_lib_handle = NULL,
		.lpc_ops = ztest_opts.zo_init == 0 ?
		    &libzpool_config_ops : &ztest_config_ops,
		.lpc_printerr = B_TRUE
	};
	VERIFY0(zpool_find_config(&lpch, ztest_opts.zo_pool, &cfg, &args));
	VERIFY0(spa_import(ztest_opts.zo_pool, cfg, NULL, flags));
	fnvlist_free(cfg);
}

/*
 * Import a storage pool with the given name.
 */
static void
ztest_import(ztest_shared_t *zs)
{
	spa_t *spa;

	mutex_init(&ztest_vdev_lock, NULL, MUTEX_DEFAULT, NULL);
	mutex_init(&ztest_checkpoint_lock, NULL, MUTEX_DEFAULT, NULL);
	VERIFY0(pthread_rwlock_init(&ztest_name_lock, NULL));

	raidz_scratch_verify();
	kernel_init(SPA_MODE_READ | SPA_MODE_WRITE);

	ztest_import_impl();

	VERIFY0(spa_open(ztest_opts.zo_pool, &spa, FTAG));
	zs->zs_metaslab_sz =
	    1ULL << spa->spa_root_vdev->vdev_child[0]->vdev_ms_shift;
	zs->zs_guid = spa_guid(spa);
	spa_close(spa, FTAG);

	kernel_fini();

	if (!ztest_opts.zo_mmp_test) {
		ztest_run_zdb(zs->zs_guid);
		ztest_freeze();
		ztest_run_zdb(zs->zs_guid);
	}

	(void) pthread_rwlock_destroy(&ztest_name_lock);
	mutex_destroy(&ztest_vdev_lock);
	mutex_destroy(&ztest_checkpoint_lock);
}

/*
 * After the expansion was killed, check that the pool is healthy
 */
static void
ztest_raidz_expand_check(spa_t *spa)
{
	ASSERT3U(ztest_opts.zo_raidz_expand_test, ==, RAIDZ_EXPAND_KILLED);
	/*
	 * Set pool check done flag, main program will run a zdb check
	 * of the pool when we exit.
	 */
	ztest_shared_opts->zo_raidz_expand_test = RAIDZ_EXPAND_CHECKED;

	/* Wait for reflow to finish */
	if (ztest_opts.zo_verbose >= 1) {
		(void) printf("\nwaiting for reflow to finish ...\n");
	}
	pool_raidz_expand_stat_t rzx_stats;
	pool_raidz_expand_stat_t *pres = &rzx_stats;
	do {
		txg_wait_synced(spa_get_dsl(spa), 0);
		(void) poll(NULL, 0, 500); /* wait 1/2 second */

		spa_config_enter(spa, SCL_CONFIG, FTAG, RW_READER);
		(void) spa_raidz_expand_get_stats(spa, pres);
		spa_config_exit(spa, SCL_CONFIG, FTAG);
	} while (pres->pres_state != DSS_FINISHED &&
	    pres->pres_reflowed < pres->pres_to_reflow);

	if (ztest_opts.zo_verbose >= 1) {
		(void) printf("verifying an interrupted raidz "
		    "expansion using a pool scrub ...\n");
	}

	/* Will fail here if there is non-recoverable corruption detected */
	int error = ztest_scrub_impl(spa);
	if (error == EBUSY)
		error = 0;

	VERIFY0(error);

	if (ztest_opts.zo_verbose >= 1) {
		(void) printf("raidz expansion scrub check complete\n");
	}
}

/*
 * Start a raidz expansion test.  We run some I/O on the pool for a while
 * to get some data in the pool.  Then we grow the raidz and
 * kill the test at the requested offset into the reflow, verifying that
 * doing such does not lead to pool corruption.
 */
static void
ztest_raidz_expand_run(ztest_shared_t *zs, spa_t *spa)
{
	nvlist_t *root;
	pool_raidz_expand_stat_t rzx_stats;
	pool_raidz_expand_stat_t *pres = &rzx_stats;
	kthread_t **run_threads;
	vdev_t *cvd, *rzvd = spa->spa_root_vdev->vdev_child[0];
	int total_disks = rzvd->vdev_children;
	int data_disks = total_disks - vdev_get_nparity(rzvd);
	uint64_t alloc_goal;
	uint64_t csize;
	int error, t;
	int threads = ztest_opts.zo_threads;
	ztest_expand_io_t *thread_args;

	ASSERT3U(ztest_opts.zo_raidz_expand_test, !=, RAIDZ_EXPAND_NONE);
	ASSERT3P(rzvd->vdev_ops, ==, &vdev_raidz_ops);
	ztest_opts.zo_raidz_expand_test = RAIDZ_EXPAND_STARTED;

	/* Setup a 1 MiB buffer of random data */
	uint64_t bufsize = 1024 * 1024;
	void *buffer = kmem_alloc(bufsize, KM_SLEEP);
	ztest_random_bytes((uint8_t *)buffer, bufsize);

	/*
	 * Put some data in the pool and then attach a vdev to initiate
	 * reflow.
	 */
	run_threads = kmem_zalloc(threads * sizeof (kthread_t *), KM_SLEEP);
	thread_args = kmem_zalloc(threads * sizeof (ztest_expand_io_t),
	    KM_SLEEP);
	/* Aim for roughly 25% of allocatable space up to 1GB */
	alloc_goal = (vdev_get_min_asize(rzvd) * data_disks) / total_disks;
	alloc_goal = MIN(alloc_goal >> 2, 1024*1024*1024);
	if (ztest_opts.zo_verbose >= 1) {
		(void) printf("adding data to pool '%s', goal %llu bytes\n",
		    ztest_opts.zo_pool, (u_longlong_t)alloc_goal);
	}

	/*
	 * Kick off all the I/O generators that run in parallel.
	 */
	for (t = 0; t < threads; t++) {
		if (t < ztest_opts.zo_datasets && ztest_dataset_open(t) != 0) {
			kmem_free(run_threads, threads * sizeof (kthread_t *));
			kmem_free(buffer, bufsize);
			return;
		}
		thread_args[t].rzx_id = t;
		thread_args[t].rzx_amount = alloc_goal / threads;
		thread_args[t].rzx_bufsize = bufsize;
		thread_args[t].rzx_buffer = buffer;
		thread_args[t].rzx_alloc_max = alloc_goal;
		thread_args[t].rzx_spa = spa;
		run_threads[t] = _thread_create(NULL, 0, ztest_rzx_thread,
		    &thread_args[t], 0, NULL, TS_RUN | TS_JOINABLE,
		    defclsyspri);
	}

	/*
	 * Wait for all of the writers to complete.
	 */
	for (t = 0; t < threads; t++)
		VERIFY0(thread_join(run_threads[t]));

	/*
	 * Close all datasets. This must be done after all the threads
	 * are joined so we can be sure none of the datasets are in-use
	 * by any of the threads.
	 */
	for (t = 0; t < ztest_opts.zo_threads; t++) {
		if (t < ztest_opts.zo_datasets)
			ztest_dataset_close(t);
	}

	txg_wait_synced(spa_get_dsl(spa), 0);

	zs->zs_alloc = metaslab_class_get_alloc(spa_normal_class(spa));
	zs->zs_space = metaslab_class_get_space(spa_normal_class(spa));

	kmem_free(buffer, bufsize);
	kmem_free(run_threads, threads * sizeof (kthread_t *));
	kmem_free(thread_args, threads * sizeof (ztest_expand_io_t));

	/* Set our reflow target to 25%, 50% or 75% of allocated size */
	uint_t multiple = ztest_random(3) + 1;
	uint64_t reflow_max = (rzvd->vdev_stat.vs_alloc * multiple) / 4;
	raidz_expand_max_reflow_bytes = reflow_max;

	if (ztest_opts.zo_verbose >= 1) {
		(void) printf("running raidz expansion test, killing when "
		    "reflow reaches %llu bytes (%u/4 of allocated space)\n",
		    (u_longlong_t)reflow_max, multiple);
	}

	/* XXX - do we want some I/O load during the reflow? */

	/*
	 * Use a disk size that is larger than existing ones
	 */
	cvd = rzvd->vdev_child[0];
	csize = vdev_get_min_asize(cvd);
	csize += csize / 10;
	/*
	 * Path to vdev to be attached
	 */
	char *newpath = kmem_alloc(MAXPATHLEN, KM_SLEEP);
	(void) snprintf(newpath, MAXPATHLEN, ztest_dev_template,
	    ztest_opts.zo_dir, ztest_opts.zo_pool, rzvd->vdev_children);
	/*
	 * Build the nvlist describing newpath.
	 */
	root = make_vdev_root(newpath, NULL, NULL, csize, ztest_get_ashift(),
	    NULL, 0, 0, 1);
	/*
	 * Expand the raidz vdev by attaching the new disk
	 */
	if (ztest_opts.zo_verbose >= 1) {
		(void) printf("expanding raidz: %d wide to %d wide with '%s'\n",
		    (int)rzvd->vdev_children, (int)rzvd->vdev_children + 1,
		    newpath);
	}
	error = spa_vdev_attach(spa, rzvd->vdev_guid, root, B_FALSE, B_FALSE);
	nvlist_free(root);
	if (error != 0) {
		fatal(0, "raidz expand: attach (%s %llu) returned %d",
		    newpath, (long long)csize, error);
	}

	/*
	 * Wait for reflow to begin
	 */
	while (spa->spa_raidz_expand == NULL) {
		txg_wait_synced(spa_get_dsl(spa), 0);
		(void) poll(NULL, 0, 100); /* wait 1/10 second */
	}
	spa_config_enter(spa, SCL_CONFIG, FTAG, RW_READER);
	(void) spa_raidz_expand_get_stats(spa, pres);
	spa_config_exit(spa, SCL_CONFIG, FTAG);
	while (pres->pres_state != DSS_SCANNING) {
		txg_wait_synced(spa_get_dsl(spa), 0);
		(void) poll(NULL, 0, 100); /* wait 1/10 second */
		spa_config_enter(spa, SCL_CONFIG, FTAG, RW_READER);
		(void) spa_raidz_expand_get_stats(spa, pres);
		spa_config_exit(spa, SCL_CONFIG, FTAG);
	}

	ASSERT3U(pres->pres_state, ==, DSS_SCANNING);
	ASSERT3U(pres->pres_to_reflow, !=, 0);
	/*
	 * Set so when we are killed we go to raidz checking rather than
	 * restarting test.
	 */
	ztest_shared_opts->zo_raidz_expand_test = RAIDZ_EXPAND_KILLED;
	if (ztest_opts.zo_verbose >= 1) {
		(void) printf("raidz expansion reflow started, waiting for "
		    "%llu bytes to be copied\n", (u_longlong_t)reflow_max);
	}

	/*
	 * Wait for reflow maximum to be reached and then kill the test
	 */
	while (pres->pres_reflowed < reflow_max) {
		txg_wait_synced(spa_get_dsl(spa), 0);
		(void) poll(NULL, 0, 100); /* wait 1/10 second */
		spa_config_enter(spa, SCL_CONFIG, FTAG, RW_READER);
		(void) spa_raidz_expand_get_stats(spa, pres);
		spa_config_exit(spa, SCL_CONFIG, FTAG);
	}

	/* Reset the reflow pause before killing */
	raidz_expand_max_reflow_bytes = 0;

	if (ztest_opts.zo_verbose >= 1) {
		(void) printf("killing raidz expansion test after reflow "
		    "reached %llu bytes\n", (u_longlong_t)pres->pres_reflowed);
	}

	/*
	 * Kill ourself to simulate a panic during a reflow.  Our parent will
	 * restart the test and the changed flag value will drive the test
	 * through the scrub/check code to verify the pool is not corrupted.
	 */
	ztest_kill(zs);
}

/*
 * Dedicated RAIDZ parity-epoch allocation test (-Y).
 *
 * Persist a table whose parity changes in step with four consecutive windows
 * of ZTEST_EPOCHS_WINDOW txgs: the base parity of the vdev, the two other
 * parities, then the base parity again.  Blocks born in the middle epochs
 * are therefore both promoted and demoted relative to txg 0, the layout the
 * whole-vdev helpers used to assume.  In every epoch check what depends on
 * the layout of the txg a block is born in:
 *
 *  - the round trip of the allocation factor (pure arithmetic);
 *  - the extent of a gang header, from allocation to un-allocation;
 *  - dynamically sized allocations, as made for ZIL blocks, which must
 *    leave room for the block they will hold;
 *  - gang blocks forced by metaslab_force_ganging_pct, born in every epoch
 *    and freed in a later one.  The zdb(8) run that follows each pass
 *    (ztest_run_zdb()) fails on a leaked or over-claimed gang header.
 *
 * Failures of the first three are counted and reported together at the end:
 * a wrong gang header extent can also stop the run earlier, on a range tree
 * assertion.
 */
#define	ZTEST_EPOCHS_WINDOW	12	/* txgs per epoch */
#define	ZTEST_EPOCHS_ENTRIES	4	/* base, two others, base again */
#define	ZTEST_EPOCHS_ZIL_ALLOCS	800	/* ZIL-like allocations per epoch */
#define	ZTEST_EPOCHS_BLOCKSZ	(128 * 1024)

static uint64_t ztest_epochs_failed;

static __attribute__((format(printf, 2, 3))) void
ztest_epochs_expect(boolean_t ok, const char *message, ...)
{
	va_list args;

	if (ok)
		return;

	(void) fflush(stdout);
	(void) fprintf(stderr, "ztest: raidz parity-epoch check failed: ");
	va_start(args, message);
	(void) vfprintf(stderr, message, args);
	va_end(args);
	(void) fprintf(stderr, "\n");
	ztest_epochs_failed++;
}

/* The epoch (table index) a txg is born in, read from the table alone. */
static uint64_t
ztest_epochs_index(const uint64_t *table, uint64_t n, uint64_t txg)
{
	uint64_t i = 0;

	while (i + 1 < n && table[3 * (i + 1)] <= txg)
		i++;
	return (i);
}

/*
 * Every allocation size the factor allows must still hold the psize it
 * converts to, or the block written to it runs past the DVA.
 */
static void
ztest_epochs_arith_check(vdev_t *vd, const uint64_t *table, uint64_t n)
{
	uint64_t sector = 1ULL << vd->vdev_ashift;

	for (uint64_t i = 0; i < n; i++) {
		uint64_t txg = table[3 * i];
		uint64_t parity = table[3 * i + 2];
		uint64_t factor = vdev_alloc_factor(vd, txg);
		uint64_t violations = 0;
		uint64_t first = 0;

		ztest_epochs_expect(vdev_psize_to_asize_txg(vd,
		    SPA_OLD_GANGBLOCKSIZE, txg) == (parity + 1) * sector,
		    "epoch %llu (parity %llu): gang header asize %llu, "
		    "expected %llu", (u_longlong_t)i, (u_longlong_t)parity,
		    (u_longlong_t)vdev_psize_to_asize_txg(vd,
		    SPA_OLD_GANGBLOCKSIZE, txg),
		    (u_longlong_t)((parity + 1) * sector));

		for (uint64_t asize = factor; asize <= 512 * sector;
		    asize += factor) {
			uint64_t psize = vdev_asize_to_psize_txg(vd, asize,
			    txg);

			if (psize == 0)
				continue;
			if (vdev_psize_to_asize_txg(vd, psize, txg) > asize) {
				if (violations++ == 0)
					first = asize;
			}
		}
		ztest_epochs_expect(violations == 0,
		    "epoch %llu (parity %llu): %llu of the sizes that are "
		    "multiples of the allocation factor (%llu) do not hold "
		    "the psize they convert to, first %llu",
		    (u_longlong_t)i, (u_longlong_t)parity,
		    (u_longlong_t)violations, (u_longlong_t)factor,
		    (u_longlong_t)first);
	}
}

typedef struct ztest_epochs_install {
	vdev_t		*ei_vd;
	uint64_t	*ei_table;
	uint64_t	ei_entries;
	const char	*ei_rule;	/* the rule of the setter it breaks */
} ztest_epochs_install_t;

/* The epochs after the first start one window apart from the first allowed. */
static void
ztest_epochs_install_starts(ztest_epochs_install_t *ei, dmu_tx_t *tx)
{
	uint64_t first = vdev_raidz_parity_epochs_first_start(tx);

	for (uint64_t i = 1; i < ei->ei_entries; i++)
		ei->ei_table[3 * i] = first + (i - 1) * ZTEST_EPOCHS_WINDOW;
}

/*
 * Check the table the way zhack(1) does, in syncing context, where the
 * verdict cannot change before the sync function runs: the setter itself
 * does not refuse an epoch of less parity than the children missing.
 */
static int
ztest_epochs_install_check(void *arg, dmu_tx_t *tx)
{
	ztest_epochs_install_t *ei = arg;

	if (!dmu_tx_is_syncing(tx))
		return (0);
	ztest_epochs_install_starts(ei, tx);
	return (vdev_raidz_parity_epochs_set_check_tx(ei->ei_vd, ei->ei_table,
	    ei->ei_entries, tx, &ei->ei_rule));
}

/*
 * Store the table the way zhack(1) does: the vdev ZAP entry, the feature,
 * the in-core copy and the config, in one txg.
 */
static void
ztest_epochs_install_sync(void *arg, dmu_tx_t *tx)
{
	ztest_epochs_install_t *ei = arg;

	ztest_epochs_install_starts(ei, tx);
	VERIFY0(vdev_raidz_parity_epochs_set(ei->ei_vd, ei->ei_table,
	    ei->ei_entries, tx));
}

/*
 * The bounds checks on a block pointer must use the extent of the gang header
 * of the parity it was born with: a header that ends on the last sector of
 * the vdev is valid, one that ends a sector later is not.
 */
static void
ztest_epochs_bounds_check(spa_t *spa, vdev_t *vd, uint64_t birth,
    uint64_t parity)
{
	uint64_t sector = 1ULL << vd->vdev_ashift;
	uint64_t header = (parity + 1) * sector;

	for (int past = 0; past < 2; past++) {
		blkptr_t bp;
		dva_t *dva = &bp.blk_dva[0];
		boolean_t verified;
		boolean_t valid;

		BP_ZERO(&bp);
		DVA_SET_VDEV(dva, vd->vdev_id);
		DVA_SET_OFFSET(dva, vd->vdev_asize - header + past * sector);
		DVA_SET_ASIZE(dva, 2 * header);
		DVA_SET_GANG(dva, 1);
		BP_SET_TYPE(&bp, DMU_OT_NONE);
		BP_SET_LEVEL(&bp, 0);
		BP_SET_LSIZE(&bp, SPA_OLD_GANGBLOCKSIZE);
		BP_SET_PSIZE(&bp, SPA_OLD_GANGBLOCKSIZE);
		BP_SET_COMPRESS(&bp, ZIO_COMPRESS_OFF);
		BP_SET_CHECKSUM(&bp, ZIO_CHECKSUM_FLETCHER_4);
		BP_SET_BIRTH(&bp, birth, 0);

		verified = zfs_blkptr_verify(spa, &bp, BLK_CONFIG_NEEDED,
		    BLK_VERIFY_ONLY) == 0;
		valid = zfs_dva_valid(spa, dva, &bp);
		ztest_epochs_expect(verified == (past == 0) &&
		    valid == (past == 0), "gang header born at txg %llu in an "
		    "epoch of parity %llu, ending %llu bytes past the vdev: "
		    "zfs_blkptr_verify() says %s and zfs_dva_valid() says %s",
		    (u_longlong_t)birth, (u_longlong_t)parity,
		    (u_longlong_t)(past * sector), verified ? "valid" :
		    "invalid", valid ? "valid" : "invalid");
	}
}

/*
 * A gang header allocated at txg must give back exactly what it took when
 * it is un-allocated in the same txg, whichever parity txg is born in.
 */
static void
ztest_epochs_gang_header_check(spa_t *spa, vdev_t *vd, uint64_t txg,
    uint64_t parity)
{
	zio_alloc_list_t zal;
	blkptr_t bp;
	metaslab_t *msp;
	uint64_t asize;
	uint64_t held;
	uint64_t left;
	int error;

	BP_ZERO(&bp);
	metaslab_trace_init(&zal);
	error = metaslab_alloc(spa, spa_normal_class(spa),
	    SPA_OLD_GANGBLOCKSIZE, &bp, 1, txg, NULL, METASLAB_GANG_HEADER,
	    &zal, 0, FTAG);
	metaslab_trace_fini(&zal);
	if (error != 0) {
		ztest_epochs_expect(B_FALSE, "gang header allocation at "
		    "txg %llu failed: %d", (u_longlong_t)txg, error);
		return;
	}

	ASSERT3U(DVA_GET_VDEV(&bp.blk_dva[0]), ==, vd->vdev_id);
	asize = DVA_GET_ASIZE(&bp.blk_dva[0]);
	ztest_epochs_expect(asize == (parity + 1) * (1ULL << vd->vdev_ashift),
	    "gang header at txg %llu in an epoch of parity %llu was allocated "
	    "%llu bytes", (u_longlong_t)txg, (u_longlong_t)parity,
	    (u_longlong_t)asize);

	msp = vd->vdev_ms[DVA_GET_OFFSET(&bp.blk_dva[0]) >> vd->vdev_ms_shift];
	mutex_enter(&msp->ms_lock);
	held = zfs_range_tree_space(msp->ms_allocating[txg & TXG_MASK]);
	mutex_exit(&msp->ms_lock);

	metaslab_free(spa, &bp, txg, B_TRUE);

	mutex_enter(&msp->ms_lock);
	left = zfs_range_tree_space(msp->ms_allocating[txg & TXG_MASK]);
	mutex_exit(&msp->ms_lock);
	ztest_epochs_expect(held - left == asize,
	    "un-allocating a gang header born at txg %llu in an epoch of "
	    "parity %llu released %llu of the %llu bytes it holds",
	    (u_longlong_t)txg, (u_longlong_t)parity,
	    (u_longlong_t)(held - left), (u_longlong_t)asize);
}

/*
 * Offer the allocators a single free segment, at the end of an otherwise
 * isolated free map, of every length a dynamically sized allocation can be cut
 * to, and check what they hand out.  The allocation must be a multiple of
 * the factor of the epoch, and the block of the psize it converts to must
 * still end inside the metaslab, not in the next one.
 */
static void
ztest_epochs_picker_check(spa_t *spa, vdev_t *vd, uint64_t txg,
    uint64_t epoch, uint64_t parity)
{
	const char *const names[] = { "dynamic", "cursor" };
	const char *active = metaslab_allocator(spa)->msop_name;
	uint64_t sector = 1ULL << vd->vdev_ashift;
	uint64_t factor = (parity + 1) * sector;
	uint64_t min_asize = vdev_psize_to_asize_txg(vd, 12 * 1024, txg);
	uint64_t max_asize = vdev_psize_to_asize_txg(vd,
	    ZTEST_EPOCHS_BLOCKSZ, txg);
	uint64_t lbas[MAX_LBAS];
	uint64_t nbad[2] = { 0 };
	uint64_t first_bad[2] = { 0 };
	metaslab_t *msp = NULL;
	zfs_range_tree_t *saved;

	/* The last metaslab is the least likely to have been used. */
	for (uint64_t m = vd->vdev_ms_count; m > 0 && msp == NULL; m--) {
		metaslab_t *cand = vd->vdev_ms[m - 1];

		taskq_wait(spa->spa_metaslab_taskq);
		mutex_enter(&cand->ms_lock);
		while (cand->ms_loading)
			cv_wait(&cand->ms_load_cv, &cand->ms_lock);
		if (!cand->ms_loaded && metaslab_load(cand) != 0) {
			mutex_exit(&cand->ms_lock);
			continue;
		}
		if (zfs_range_tree_contains(cand->ms_allocatable,
		    cand->ms_start + cand->ms_size - max_asize,
		    max_asize) && cand->ms_disabled == 0 &&
		    !cand->ms_condensing)
			msp = cand;
		else
			mutex_exit(&cand->ms_lock);
	}
	if (msp == NULL) {
		ztest_epochs_expect(B_FALSE, "no free metaslab tail to "
		    "test the allocators with");
		return;
	}
	memcpy(lbas, msp->ms_lbas, sizeof (lbas));
	/*
	 * Pool creation can leave metadata in every metaslab.  Save the
	 * entire free map while holding ms_lock, then offer only a real
	 * free suffix to the picker.  No allocation is committed to disk.
	 */
	saved = zfs_range_tree_create(NULL, ZFS_RANGE_SEG64, NULL, 0, 0);
	zfs_range_tree_vacate(msp->ms_allocatable, zfs_range_tree_add, saved);

	for (int a = 0; a < 2; a++) {
		const metaslab_ops_t *ops;

		spa_set_allocator(spa, names[a]);
		ops = metaslab_allocator(spa);
		for (uint64_t len = min_asize; len < max_asize;
		    len += sector) {
			uint64_t start = msp->ms_start + msp->ms_size - len;
			uint64_t want = len - len % factor;
			uint64_t found = 0;
			uint64_t offset;
			uint64_t psize;

			zfs_range_tree_add(msp->ms_allocatable, start, len);
			offset = ops->msop_alloc(msp, min_asize, max_asize,
			    txg, &found);
			zfs_range_tree_vacate(msp->ms_allocatable, NULL, NULL);
			memcpy(msp->ms_lbas, lbas, sizeof (lbas));

			psize = vdev_asize_to_psize_txg(vd, found, txg);
			if (offset != start || found != want ||
			    vdev_psize_to_asize_txg(vd, psize, txg) > found) {
				if (nbad[a]++ == 0)
					first_bad[a] = len;
			}
		}
	}
	zfs_range_tree_vacate(saved, zfs_range_tree_add, msp->ms_allocatable);
	zfs_range_tree_destroy(saved);
	mutex_exit(&msp->ms_lock);
	spa_set_allocator(spa, active);

	for (int a = 0; a < 2; a++) {
		ztest_epochs_expect(nbad[a] == 0, "epoch %llu (parity %llu): "
		    "the %s allocator cut a free segment at the end of a "
		    "metaslab to a size that is not a multiple of %llu bytes "
		    "or does not hold its psize in %llu cases, first for a "
		    "segment of %llu bytes", (u_longlong_t)epoch,
		    (u_longlong_t)parity, names[a], (u_longlong_t)factor,
		    (u_longlong_t)nbad[a], (u_longlong_t)first_bad[a]);
	}
}

/*
 * Allocate ZIL-like blocks of dynamic size until the metaslabs in use have
 * run out of long enough free segments, so the last ones may be cut short.
 * The psize each allocation reports must fit into its DVA once it is laid
 * out, otherwise the I/O writes padding past the allocation.
 */
static uint64_t
ztest_epochs_zil_check(spa_t *spa, vdev_t *vd, objset_t *os, uint64_t txg,
    uint64_t epoch)
{
	blkptr_t *bps;
	uint64_t nalloc = 0;
	uint64_t nbad = 0;
	uint64_t nshort = 0;
	uint64_t first_bad = 0;
	uint_t old_pct = metaslab_force_ganging_pct;

	bps = kmem_zalloc(ZTEST_EPOCHS_ZIL_ALLOCS * sizeof (blkptr_t),
	    KM_SLEEP);
	/* Forced ganging would also shrink the maximum size asked for. */
	metaslab_force_ganging_pct = 0;
	for (uint64_t i = 0; i < ZTEST_EPOCHS_ZIL_ALLOCS; i++) {
		blkptr_t *bp = &bps[i];
		boolean_t slog;
		uint64_t asize;
		uint64_t footprint;

		if (zio_alloc_zil(spa, os, txg, bp, 12 * 1024,
		    ZTEST_EPOCHS_BLOCKSZ, &slog, B_FALSE) != 0)
			break;
		nalloc++;

		ASSERT3U(DVA_GET_VDEV(&bp->blk_dva[0]), ==, vd->vdev_id);
		asize = DVA_GET_ASIZE(&bp->blk_dva[0]);
		footprint = vdev_psize_to_asize_txg(vd, BP_GET_PSIZE(bp), txg);
		if (footprint > asize) {
			if (nbad++ == 0)
				first_bad = i;
		}
		if (asize < vdev_psize_to_asize_txg(vd, ZTEST_EPOCHS_BLOCKSZ,
		    txg))
			nshort++;
	}
	metaslab_force_ganging_pct = old_pct;
	while (nalloc > 0)
		metaslab_free(spa, &bps[--nalloc], txg, B_TRUE);
	kmem_free(bps, ZTEST_EPOCHS_ZIL_ALLOCS * sizeof (blkptr_t));

	ztest_epochs_expect(nbad == 0, "epoch %llu: %llu dynamically sized "
	    "allocations are smaller than the block they were sized for, "
	    "first is number %llu", (u_longlong_t)epoch, (u_longlong_t)nbad,
	    (u_longlong_t)first_bad);
	return (nshort);
}

/*
 * The contents of a block follow from where it is and how often it has been
 * written, are incompressible so that every block is big enough to gang, and
 * can be told apart after being read back.
 */
static void
ztest_epochs_pattern(void *buf, uint64_t object, uint64_t offset, uint64_t gen)
{
	uint64_t *p = buf;
	uint64_t x = object * 0x9e3779b97f4a7c15ULL ^ offset ^
	    gen * 0xbf58476d1ce4e5b9ULL ^ 0x94d049bb133111ebULL;

	for (size_t i = 0; i < ZTEST_EPOCHS_BLOCKSZ / sizeof (uint64_t); i++) {
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		p[i] = x;
	}
}

static void
ztest_epochs_write(objset_t *os, uint64_t object, uint64_t offset,
    uint64_t gen, dmu_tx_t *tx, void *buf)
{
	ztest_epochs_pattern(buf, object, offset, gen);
	dmu_write(os, object, offset, ZTEST_EPOCHS_BLOCKSZ, buf, tx,
	    DMU_READ_NO_PREFETCH);
}

/* Count the blocks of an object that do not read back as written. */
static uint64_t
ztest_epochs_verify(objset_t *os, uint64_t object, uint64_t nblocks,
    uint64_t gen, void *want, void *got)
{
	uint64_t nbad = 0;

	for (uint64_t b = 0; b < nblocks; b++) {
		ztest_epochs_pattern(want, object, b * ZTEST_EPOCHS_BLOCKSZ,
		    gen);
		if (dmu_read(os, object, b * ZTEST_EPOCHS_BLOCKSZ,
		    ZTEST_EPOCHS_BLOCKSZ, got, DMU_READ_NO_PREFETCH) != 0 ||
		    memcmp(want, got, ZTEST_EPOCHS_BLOCKSZ) != 0)
			nbad++;
	}
	return (nbad);
}

/* Count the gang blocks of an object that were born in the given epoch. */
static uint64_t
ztest_epochs_count_gang(objset_t *os, uint64_t object, uint64_t nblocks,
    const uint64_t *table, uint64_t n, uint64_t epoch)
{
	uint64_t ngang = 0;

	for (uint64_t b = 0; b < nblocks; b++) {
		dmu_buf_t *db;
		const blkptr_t *bp;

		VERIFY0(dmu_buf_hold(os, object, b * ZTEST_EPOCHS_BLOCKSZ,
		    FTAG, &db, DMU_READ_NO_PREFETCH));
		bp = dmu_buf_get_blkptr(db);
		if (bp != NULL && !BP_IS_HOLE(bp) && BP_IS_GANG(bp) &&
		    ztest_epochs_index(table, n,
		    BP_GET_PHYSICAL_BIRTH(bp)) == epoch)
			ngang++;
		dmu_buf_rele(db, FTAG);
	}
	return (ngang);
}

static void
ztest_raidz_epochs_run(ztest_shared_t *zs, spa_t *spa)
{
	vdev_t *rzvd = spa->spa_root_vdev->vdev_child[0];
	vdev_raidz_t *vdrz = rzvd->vdev_tsd;
	dsl_pool_t *dp = spa_get_dsl(spa);
	char dsname[ZFS_MAX_DATASET_NAME_LEN];
	uint64_t table[3 * ZTEST_EPOCHS_ENTRIES];
	uint64_t obj_a[ZTEST_EPOCHS_ENTRIES];
	uint64_t obj_b[ZTEST_EPOCHS_ENTRIES];
	uint64_t nblocks_b[ZTEST_EPOCHS_ENTRIES] = { 0 };
	uint64_t gen_a[ZTEST_EPOCHS_ENTRIES] = { 0 };
	uint64_t ngang[ZTEST_EPOCHS_ENTRIES] = { 0 };
	uint64_t nshort = 0;
	ztest_epochs_install_t ei;
	objset_t *os;
	dmu_tx_t *tx;
	void *buf;
	uint64_t txg;
	uint64_t epoch_parity[ZTEST_EPOCHS_ENTRIES];
	int checks = ztest_opts.zo_raidz_epochs_checks;
	int error;
	uint_t old_pct = metaslab_force_ganging_pct;
	int old_flags = zfs_flags;

	(void) zs;
	ASSERT3U(ztest_opts.zo_raidz_epochs_test, ==, RAIDZ_EPOCHS_REQUESTED);
	ztest_epochs_failed = 0;

	if (rzvd->vdev_ops != &vdev_raidz_ops || vdrz->vd_parity_epochs != NULL)
		fatal(B_FALSE, "the parity-epoch test needs a raidz top-level "
		    "vdev without a table");
	if (rzvd->vdev_children < 4)
		fatal(B_FALSE, "the parity-epoch test needs at least 4 "
		    "raidz children (-r), as it also uses parity 3");
	if (!spa_feature_is_enabled(spa, SPA_FEATURE_RAIDZ_PARITY_EPOCHS))
		fatal(B_FALSE, "feature@raidz_parity_epochs is not enabled");

	(void) snprintf(dsname, sizeof (dsname), "%s/epochs",
	    ztest_opts.zo_pool);
	VERIFY0(dmu_objset_create(dsname, DMU_OST_OTHER, 0, NULL, NULL, NULL));
	VERIFY0(ztest_dmu_objset_own(dsname, DMU_OST_OTHER, B_FALSE, B_TRUE,
	    FTAG, &os));
	buf = kmem_alloc(ZTEST_EPOCHS_BLOCKSZ, KM_SLEEP);

	tx = dmu_tx_create(os);
	for (uint64_t i = 0; i < 2 * ZTEST_EPOCHS_ENTRIES; i++)
		dmu_tx_hold_bonus(tx, DMU_NEW_OBJECT);
	VERIFY0(dmu_tx_assign(tx, DMU_TX_WAIT));
	for (uint64_t i = 0; i < ZTEST_EPOCHS_ENTRIES; i++) {
		obj_a[i] = dmu_object_alloc(os, DMU_OT_UINT64_OTHER,
		    ZTEST_EPOCHS_BLOCKSZ, DMU_OT_NONE, 0, tx);
		obj_b[i] = dmu_object_alloc(os, DMU_OT_UINT64_OTHER,
		    ZTEST_EPOCHS_BLOCKSZ, DMU_OT_NONE, 0, tx);
	}
	txg = dmu_tx_get_txg(tx);
	dmu_tx_commit(tx);
	txg_wait_synced(dp, txg);

	/*
	 * Epoch parities: the base one, the next two in the cycle 1, 2, 3
	 * (one above and one below a base of 2, both above a base of 1,
	 * both below a base of 3), then the base one again.  The first
	 * epoch starts at txg 0 and the second a few txgs from now, at the
	 * first txg after the sync task that stores the table that the
	 * setter allows; nothing else may sync before it.  The sync task
	 * fills in the starts.
	 */
	epoch_parity[0] = epoch_parity[3] = vdrz->vd_nparity;
	epoch_parity[1] = epoch_parity[0] % 3 + 1;
	epoch_parity[2] = epoch_parity[1] % 3 + 1;
	for (uint64_t i = 0; i < ZTEST_EPOCHS_ENTRIES; i++) {
		table[3 * i] = 0;
		table[3 * i + 1] = rzvd->vdev_children;
		table[3 * i + 2] = epoch_parity[i];
	}

	ei.ei_vd = rzvd;
	ei.ei_table = table;
	ei.ei_entries = ZTEST_EPOCHS_ENTRIES;
	ei.ei_rule = NULL;
	error = dsl_sync_task(spa_name(spa), ztest_epochs_install_check,
	    ztest_epochs_install_sync, &ei, 5, ZFS_SPACE_CHECK_NORMAL);
	if (error != 0) {
		fatal(B_FALSE, "the setter refused the table of the "
		    "parity-epoch test (error %d)%s%s", error,
		    ei.ei_rule != NULL ? ": " : "",
		    ei.ei_rule != NULL ? ei.ei_rule : "");
	}
	if (checks & ZTEST_EPOCHS_ARITH)
		ztest_epochs_arith_check(rzvd, table, ZTEST_EPOCHS_ENTRIES);
	if (ztest_opts.zo_verbose >= 1) {
		(void) printf("raidz parity epochs:");
		for (uint64_t i = 0; i < ZTEST_EPOCHS_ENTRIES; i++) {
			(void) printf(" %llu:%llu:%llu",
			    (u_longlong_t)table[3 * i],
			    (u_longlong_t)table[3 * i + 1],
			    (u_longlong_t)table[3 * i + 2]);
		}
		(void) printf("\n");
	}

	/* Force every block of this size or more to gang. */
	metaslab_force_ganging_pct = 100;
	if (checks & ZTEST_EPOCHS_IO)
		zfs_flags |= ZFS_DEBUG_ZIO_FREE;

	for (uint64_t epoch = 0; epoch < ZTEST_EPOCHS_ENTRIES; epoch++) {
		uint64_t end = epoch + 1 < ZTEST_EPOCHS_ENTRIES ?
		    table[3 * (epoch + 1)] : table[3 * epoch] +
		    ZTEST_EPOCHS_WINDOW;
		boolean_t checked = B_FALSE;

		/* Wait for the first txg of the epoch. */
		while (spa_last_synced_txg(spa) + 1 < table[3 * epoch])
			txg_wait_synced(dp, spa_last_synced_txg(spa) + 1);

		/*
		 * One txg after another, each with its own writes, until the
		 * epoch is over.  The first one also runs the allocator
		 * checks, with the txg held open and the one before it synced
		 * so that nothing else touches the metaslabs meanwhile.
		 */
		while (spa_last_synced_txg(spa) + 1 < end) {
			tx = dmu_tx_create(os);
			for (int j = 0; j < 2; j++) {
				dmu_tx_hold_write(tx, obj_a[epoch],
				    j * ZTEST_EPOCHS_BLOCKSZ,
				    ZTEST_EPOCHS_BLOCKSZ);
				dmu_tx_hold_write(tx, obj_b[epoch],
				    (nblocks_b[epoch] + j) *
				    ZTEST_EPOCHS_BLOCKSZ,
				    ZTEST_EPOCHS_BLOCKSZ);
			}
			VERIFY0(dmu_tx_assign(tx, DMU_TX_WAIT));
			txg = dmu_tx_get_txg(tx);

			if (ztest_epochs_index(table, ZTEST_EPOCHS_ENTRIES,
			    txg) != epoch) {
				/* Overshot the window; cannot happen idle. */
				dmu_tx_commit(tx);
				txg_wait_synced(dp, txg);
				break;
			}
			if (!checked) {
				checked = B_TRUE;
				/*
				 * The held tx stops only the sync of txg; the
				 * sync of txg - 1 may still run and condense
				 * (metaslab_condense()) the very metaslabs the
				 * checks edit, allocate from and unallocate
				 * in.  Once it is done, nothing syncs until
				 * this tx commits.
				 */
				txg_wait_synced(dp, txg - 1);
				if (checks & ZTEST_EPOCHS_GANG) {
					ztest_epochs_bounds_check(spa, rzvd,
					    txg, epoch_parity[epoch]);
					ztest_epochs_gang_header_check(spa,
					    rzvd, txg, epoch_parity[epoch]);
				}
				if (checks & ZTEST_EPOCHS_ZIL) {
					ztest_epochs_picker_check(spa, rzvd,
					    txg, epoch, epoch_parity[epoch]);
					nshort += ztest_epochs_zil_check(spa,
					    rzvd, os, txg, epoch);
				}
			}

			/* The object A blocks are rewritten every txg. */
			gen_a[epoch]++;
			for (int j = 0; (checks & ZTEST_EPOCHS_IO) && j < 2;
			    j++) {
				ztest_epochs_write(os, obj_a[epoch],
				    j * ZTEST_EPOCHS_BLOCKSZ, gen_a[epoch], tx,
				    buf);
				ztest_epochs_write(os, obj_b[epoch],
				    nblocks_b[epoch]++ * ZTEST_EPOCHS_BLOCKSZ,
				    0, tx, buf);
			}
			dmu_tx_commit(tx);
			txg_wait_synced(dp, txg);
		}
		if (checks & ZTEST_EPOCHS_IO) {
			ngang[epoch] = ztest_epochs_count_gang(os,
			    obj_a[epoch], 2, table, ZTEST_EPOCHS_ENTRIES,
			    epoch) + ztest_epochs_count_gang(os,
			    obj_b[epoch], nblocks_b[epoch], table,
			    ZTEST_EPOCHS_ENTRIES, epoch);
			ztest_epochs_expect(ngang[epoch] != 0, "no gang "
			    "block was born in epoch %llu, the test checked "
			    "nothing there", (u_longlong_t)epoch);
		}
	}

	/*
	 * Everything written must read back from disk as written: a block
	 * that was given less room than its layout needs has its tail on
	 * the next allocation.
	 */
	if (checks & ZTEST_EPOCHS_IO) {
		void *got = kmem_alloc(ZTEST_EPOCHS_BLOCKSZ, KM_SLEEP);
		uint64_t nbad = 0;

		dmu_objset_evict_dbufs(os);
		arc_flush(spa, B_FALSE);
		for (uint64_t i = 0; i < ZTEST_EPOCHS_ENTRIES; i++) {
			nbad += ztest_epochs_verify(os, obj_a[i], 2, gen_a[i],
			    buf, got);
			nbad += ztest_epochs_verify(os, obj_b[i],
			    nblocks_b[i], 0, buf, got);
		}
		kmem_free(got, ZTEST_EPOCHS_BLOCKSZ);
		ztest_epochs_expect(nbad == 0, "%llu of the blocks written "
		    "do not read back as written", (u_longlong_t)nbad);
	}

	/*
	 * Free the object A blocks, born in every epoch, in the last one.
	 * The object B blocks stay, for zdb to claim.
	 */
	for (uint64_t i = 0; (checks & ZTEST_EPOCHS_IO) &&
	    i < ZTEST_EPOCHS_ENTRIES; i++) {
		VERIFY0(dmu_free_long_range(os, obj_a[i], 0,
		    DMU_OBJECT_END));
		tx = dmu_tx_create(os);
		dmu_tx_hold_free(tx, obj_a[i], 0, DMU_OBJECT_END);
		VERIFY0(dmu_tx_assign(tx, DMU_TX_WAIT));
		VERIFY0(dmu_object_free(os, obj_a[i], tx));
		dmu_tx_commit(tx);
	}
	txg_wait_synced(dp, 0);

	if (ztest_opts.zo_verbose >= 1) {
		(void) printf("raidz parity epochs: gang blocks per epoch");
		for (uint64_t i = 0; i < ZTEST_EPOCHS_ENTRIES; i++)
			(void) printf(" %llu", (u_longlong_t)ngang[i]);
		(void) printf(", %llu cut-short dynamic allocations\n",
		    (u_longlong_t)nshort);
	}

	kmem_free(buf, ZTEST_EPOCHS_BLOCKSZ);
	dmu_objset_disown(os, B_TRUE, FTAG);
	metaslab_force_ganging_pct = old_pct;
	zfs_flags = old_flags;
	txg_wait_synced(dp, 0);

	if (ztest_epochs_failed != 0)
		fatal(B_FALSE, "%llu raidz parity-epoch checks failed",
		    (u_longlong_t)ztest_epochs_failed);
	ztest_shared_opts->zo_raidz_epochs_test = RAIDZ_EPOCHS_DONE;
}

/*
 * Dedicated RAID-Z parity-epoch test (-W).
 *
 * The usual mix of operations (-Z) reaches a bad epoch boundary only by
 * chance, and a defect that needs a particular layout may take many passes
 * to show.  This test builds the layouts and looks at the result, the same
 * way every time.  One raidz vdev gets six epochs in turn: its own parity,
 * the next parity in the cycle 1, 2, 3, the one after that, and the second
 * again, all as wide as the vdev, then two epochs narrower than the vdev, of
 * parities that differ from each other, whose blocks span several rows of
 * their own width.  Blocks are laid out with a higher and with a lower
 * parity than the vdev's own, and neighbours in the pool differ.  In each
 * epoch it:
 *
 *  - writes small objects of many sizes, and in the next epoch frees two
 *    of every three, leaving gaps in the allocations of a parity that is no
 *    longer the current one;
 *  - allocates ZIL-sized blocks of dynamic size until the vdev is nearly
 *    full, which takes in those gaps and the end of the metaslabs it fills,
 *    and each must leave room for the block it will hold;
 *  - writes objects of 256K that are all forced to gang, to be freed later;
 *  - writes the same data to several objects, deduplicated, asking for one
 *    more copy than in the epoch before, so that the entry born in the first
 *    epoch is extended or read in the layout of another;
 *  - writes objects through the ZIL, with commits, and checks the log blocks;
 *  - reads everything back from disk, checks the epoch every block was born
 *    in and that its extent holds its layout.
 *
 * It ends by writing a last burst that only the log holds, 256K writes
 * forced to gang among them, and by killing the process.
 * The next pass imports the pool, so the log is claimed and replayed, and
 * the table comes back from disk.  It reads everything again from a cold
 * cache, scrubs, damages as many children of every block as the block's own
 * parity can lose and reads again, which reconstructs each row with the
 * parity it was written with.  It replaces a child with an empty file, and
 * takes as many children offline as the lowest parity, reads everything
 * and writes more while they are away: the resilver that follows either
 * has to leave nothing for a scrub to repair.  With the children offline
 * again, it damages as many more children of every block as its own parity
 * can lose on top of them and reads everything again.  It checks that the
 * vdev claims no more redundancy than its lowest parity, and frees the gang
 * blocks, born in every epoch.  The zdb run that follows the pass fails on
 * leaked space.
 */
#define	ZTEST_PE_EPOCHS		6	/* base, two others, two narrower */
#define	ZTEST_PE_FULL		4	/* the epochs as wide as the vdev */
#define	ZTEST_PE_PLAIN		48	/* small objects per epoch */
#define	ZTEST_PE_GANG		8	/* objects forced to gang per epoch */
#define	ZTEST_PE_ZIL		20	/* objects written through the ZIL */
#define	ZTEST_PE_LOG		12	/* objects only the log holds */
#define	ZTEST_PE_DEG		72	/* objects written while degraded */
#define	ZTEST_PE_DD		16	/* identical objects per epoch */
#define	ZTEST_PE_BIGSZ		(256 * 1024)
#define	ZTEST_PE_LWBSZ		(128 * 1024)	/* the ZIL's largest block */
#define	ZTEST_PE_DYN_MIN	(12 * 1024)	/* the ZIL's smallest ask */
#define	ZTEST_PE_DYN_KEEP	16	/* 1/16 of the space is left free */
#define	ZTEST_PE_GANG_MIN	(ZTEST_PE_BIGSZ - ZTEST_PE_LWBSZ / 2)

enum ztest_pe_kind {
	ZTEST_PE_K_PLAIN,
	ZTEST_PE_K_GANG,
	ZTEST_PE_K_ZIL,
	ZTEST_PE_K_LOG,
	ZTEST_PE_K_DEG,
	ZTEST_PE_K_DD
};

static const char *const ztest_pe_tag[] = {
	"pe_plain", "pe_gang", "pe_zil", "pe_log", "pe_deg", "pe_dd"
};

static uint64_t ztest_pe_failed;

static __attribute__((format(printf, 2, 3))) void
ztest_pe_expect(boolean_t ok, const char *message, ...)
{
	va_list args;

	if (ok)
		return;

	(void) fflush(stdout);
	(void) fprintf(stderr, "ztest: raidz parity-epoch check failed: ");
	va_start(args, message);
	(void) vfprintf(stderr, message, args);
	va_end(args);
	(void) fprintf(stderr, "\n");
	ztest_pe_failed++;
}

/* Stop here if any check failed: the next step builds on the last. */
static void
ztest_pe_report(const char *step)
{
	if (ztest_pe_failed != 0)
		fatal(B_FALSE, "%llu raidz parity-epoch checks failed in %s",
		    (u_longlong_t)ztest_pe_failed, step);
}

/* The epoch a block born in the given txg belongs to. */
static uint64_t
ztest_pe_epoch_of(const uint64_t *table, uint64_t n, uint64_t birth)
{
	uint64_t i = 0;

	while (i + 1 < n && table[3 * (i + 1)] <= birth)
		i++;

	return (i);
}

/*
 * The logical width and the parity blocks born in the given txg are laid out
 * with, read from the table alone.
 */
static void
ztest_pe_layout_of(const uint64_t *table, uint64_t n, vdev_t *vd,
    uint64_t birth, uint64_t *widthp, uint64_t *parityp)
{
	vdev_raidz_t *vdrz = vd->vdev_tsd;
	uint64_t e;

	if (n == 0) {
		*widthp = vdrz->vd_physical_width;
		*parityp = vdrz->vd_nparity;
		return;
	}
	e = ztest_pe_epoch_of(table, n, birth);
	*widthp = table[3 * e + 1];
	*parityp = table[3 * e + 2];
}

static uint64_t
ztest_pe_size(int kind, uint64_t idx)
{
	static const uint64_t plain[] =
	    { 512, 1024, 2048, 4096, 8192, 16384, 32768 };
	static const uint64_t zil[] = { 4096, 8192, 16384, 32768, 65536 };
	static const uint64_t deg[] =
	    { 1024, 2048, 4096, 8192, 16384, 32768, 65536, 131072, 512 };

	switch (kind) {
	case ZTEST_PE_K_PLAIN:
		return (plain[idx % (sizeof (plain) / sizeof (plain[0]))]);
	case ZTEST_PE_K_ZIL:
		return (zil[idx % (sizeof (zil) / sizeof (zil[0]))]);
	case ZTEST_PE_K_LOG:
		/* The big ones are written indirectly, and gang. */
		return (idx % 2 == 0 ? ZTEST_PE_BIGSZ : zil[idx % 3]);
	case ZTEST_PE_K_DEG:
		return (deg[idx % (sizeof (deg) / sizeof (deg[0]))]);
	case ZTEST_PE_K_DD:
		return (16 * 1024);
	default:
		return (ZTEST_PE_BIGSZ);
	}
}

/*
 * The contents of a block follow from what it is and where it belongs, are
 * incompressible so that every big block gangs, and tell blocks apart.
 */
static void
ztest_pe_fill(void *buf, uint64_t size, int kind, uint64_t epoch, uint64_t idx)
{
	uint64_t *p = buf;
	uint64_t x;

	/* The objects that are to be deduplicated all hold the same data. */
	if (kind == ZTEST_PE_K_DD)
		epoch = idx = 0;
	x = (kind + 1) * 0x9e3779b97f4a7c15ULL ^
	    (epoch + 1) * 0xbf58476d1ce4e5b9ULL ^
	    (idx + 1) * 0x94d049bb133111ebULL;

	for (uint64_t i = 0; i < size / sizeof (uint64_t); i++) {
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		p[i] = x;
	}
}

static void
ztest_pe_od(ztest_od_t *od, int kind, uint64_t epoch, uint64_t idx)
{
	ztest_od_init(od, epoch, ztest_pe_tag[kind], idx, DMU_OT_UINT64_OTHER,
	    ztest_pe_size(kind, idx), 0, 0);
}

/* Create an object and write its one block, logged like any other write. */
static void
ztest_pe_put(ztest_ds_t *zd, int kind, uint64_t epoch, uint64_t idx, void *buf)
{
	ztest_od_t od;
	uint64_t size = ztest_pe_size(kind, idx);

	ztest_pe_od(&od, kind, epoch, idx);
	VERIFY0(ztest_object_init(zd, &od, sizeof (od), B_FALSE));
	ztest_pe_fill(buf, size, kind, epoch, idx);
	(void) pthread_rwlock_rdlock(&zd->zd_zilog_lock);
	VERIFY0(ztest_write(zd, od.od_object, 0, size, buf));
	(void) pthread_rwlock_unlock(&zd->zd_zilog_lock);
}

static void
ztest_pe_free(ztest_ds_t *zd, int kind, uint64_t epoch, uint64_t idx)
{
	ztest_od_t od;

	ztest_pe_od(&od, kind, epoch, idx);
	mutex_enter(&zd->zd_dirobj_lock);
	if (ztest_lookup(zd, &od, 1) == 0)
		VERIFY0(ztest_remove(zd, &od, 1));
	mutex_exit(&zd->zd_dirobj_lock);
}

/* Whether the plain object of that epoch is still there. */
static boolean_t
ztest_pe_plain_live(uint64_t epoch, uint64_t idx, uint64_t current)
{
	return (epoch == current || idx % 3 == 0);
}

static uint64_t
ztest_pe_get_all(vdev_t *vd, uint64_t *table)
{
	return (ztest_pe_get_table(vd, table, ZTEST_PE_MAX_ENTRIES));
}

/*
 * Drop everything cached, so that what is read comes from the disks.
 */
static void
ztest_pe_uncache(spa_t *spa, objset_t *os)
{
	dmu_objset_evict_dbufs(os);
	arc_flush(spa, B_FALSE);
}

typedef struct ztest_pe_ctx {
	spa_t		*ps_spa;
	vdev_t		*ps_vd;
	ztest_ds_t	*ps_zd;
	void		*ps_buf;
	uint64_t	ps_table[ZTEST_PE_WORDS];
	uint64_t	ps_nent;
	uint64_t	ps_ngang[ZTEST_PE_EPOCHS];
	boolean_t	ps_has_log;	/* the log's objects are to be there */
	boolean_t	ps_has_deg;	/* so are those written degraded */
	boolean_t	ps_dd_freed;	/* the deduplicated objects are gone */
	boolean_t	ps_gang_freed;	/* the gang blocks are gone */
} ztest_pe_ctx_t;

/*
 * Read an object back and compare it with what was written.  A block that
 * is on disk, which is to say clean, also has its birth and extent checked:
 * the epoch it was born in must be the one the object was written in, and
 * the extent it was allocated must hold the layout of that epoch.
 */
static void
ztest_pe_check_object(ztest_pe_ctx_t *ps, int kind, uint64_t epoch,
    uint64_t idx, boolean_t synced)
{
	ztest_ds_t *zd = ps->ps_zd;
	objset_t *os = zd->zd_os;
	uint64_t size = ztest_pe_size(kind, idx);
	ztest_od_t od;
	void *got = kmem_alloc(size, KM_SLEEP);
	int error;

	ztest_pe_od(&od, kind, epoch, idx);
	mutex_enter(&zd->zd_dirobj_lock);
	error = ztest_lookup(zd, &od, 1);
	mutex_exit(&zd->zd_dirobj_lock);
	if (error != 0) {
		ztest_pe_expect(B_FALSE, "%s object %llu/%llu has gone",
		    ztest_pe_tag[kind], (u_longlong_t)epoch,
		    (u_longlong_t)idx);
		goto out;
	}

	ztest_pe_fill(ps->ps_buf, size, kind, epoch, idx);
	error = dmu_read(os, od.od_object, 0, size, got,
	    DMU_READ_NO_PREFETCH);
	ztest_pe_expect(error == 0 && memcmp(got, ps->ps_buf, size) == 0,
	    "%s object %llu/%llu (%llu bytes, born in epoch %llu) does not "
	    "read back as written, error %d", ztest_pe_tag[kind],
	    (u_longlong_t)epoch, (u_longlong_t)idx, (u_longlong_t)size,
	    (u_longlong_t)epoch, error);

	if (synced && error == 0) {
		dmu_buf_t *db;
		const blkptr_t *bp;

		VERIFY0(dmu_buf_hold(os, od.od_object, 0, FTAG, &db,
		    DMU_READ_NO_PREFETCH));
		bp = dmu_buf_get_blkptr(db);
		if (bp != NULL && !BP_IS_HOLE(bp) && !BP_IS_EMBEDDED(bp)) {
			uint64_t birth = BP_GET_PHYSICAL_BIRTH(bp);
			uint64_t born = ztest_pe_epoch_of(ps->ps_table,
			    ps->ps_nent, birth);

			ztest_pe_expect(born == epoch ||
			    kind == ZTEST_PE_K_DD, "%s object %llu/%llu "
			    "was written in epoch %llu and born at txg %llu "
			    "in epoch %llu", ztest_pe_tag[kind],
			    (u_longlong_t)epoch, (u_longlong_t)idx,
			    (u_longlong_t)epoch, (u_longlong_t)birth,
			    (u_longlong_t)born);

			if (BP_IS_GANG(bp))
				ps->ps_ngang[epoch]++;
			for (int d = 0; d < BP_GET_NDVAS(bp) &&
			    !BP_IS_GANG(bp); d++) {
				uint64_t asize = DVA_GET_ASIZE(&bp->blk_dva[d]);
				uint64_t need = vdev_psize_to_asize_txg(
				    ps->ps_vd, BP_GET_PSIZE(bp), birth);

				ztest_pe_expect(need <= asize, "%s object "
				    "%llu/%llu: the block has %llu bytes "
				    "and its layout in epoch %llu needs %llu",
				    ztest_pe_tag[kind], (u_longlong_t)epoch,
				    (u_longlong_t)idx, (u_longlong_t)asize,
				    (u_longlong_t)born, (u_longlong_t)need);
			}
		}
		dmu_buf_rele(db, FTAG);
	}
out:
	kmem_free(got, size);
}

/* Check every object that should be there after the given epoch. */
static void
ztest_pe_check_all(ztest_pe_ctx_t *ps, uint64_t current, boolean_t synced)
{
	ztest_ds_t *zd = ps->ps_zd;

	if (synced)
		ztest_pe_uncache(ps->ps_spa, zd->zd_os);
	for (uint64_t e = 0; e < ZTEST_PE_EPOCHS && e <= current; e++) {
		for (uint64_t i = 0; i < ZTEST_PE_PLAIN; i++) {
			if (ztest_pe_plain_live(e, i, current))
				ztest_pe_check_object(ps, ZTEST_PE_K_PLAIN, e,
				    i, synced);
		}
		for (uint64_t i = 0; !ps->ps_gang_freed && i < ZTEST_PE_GANG;
		    i++)
			ztest_pe_check_object(ps, ZTEST_PE_K_GANG, e, i,
			    synced);
		for (uint64_t i = 0; i < ZTEST_PE_ZIL; i++)
			ztest_pe_check_object(ps, ZTEST_PE_K_ZIL, e, i,
			    synced);
		for (uint64_t i = 0; ps->ps_has_log &&
		    e == ZTEST_PE_EPOCHS - 1 && i < ZTEST_PE_LOG; i++)
			ztest_pe_check_object(ps, ZTEST_PE_K_LOG, e, i,
			    synced);
		for (uint64_t i = 0; ps->ps_has_deg &&
		    e == ZTEST_PE_EPOCHS - 1 && i < ZTEST_PE_DEG; i++)
			ztest_pe_check_object(ps, ZTEST_PE_K_DEG, e, i,
			    synced);
		for (uint64_t i = 0; !ps->ps_dd_freed && i < ZTEST_PE_DD; i++) {
			if (e == current || i % 2 == 0)
				ztest_pe_check_object(ps, ZTEST_PE_K_DD, e, i,
				    synced);
		}
	}
}

/*
 * Allocate blocks of the dynamic sizes the ZIL asks for until all but a
 * sixteenth of the free space is taken (a txg that syncs meanwhile needs
 * some).  A request takes a free segment whole when it is shorter than the
 * largest block, so what these meet is the gaps the epoch before left and the
 * end of every metaslab they fill.  Each block is checked against the layout
 * of the epoch it is allocated in: a block laid out in more room than it was
 * given has its zero padding written onto whatever comes next.
 */
static void
ztest_pe_dynamic_check(ztest_pe_ctx_t *ps, uint64_t epoch)
{
	spa_t *spa = ps->ps_spa;
	objset_t *os = ps->ps_zd->zd_os;
	metaslab_class_t *mc = spa_normal_class(spa);
	uint64_t avail;
	uint64_t keep;
	uint64_t budget;
	uint64_t max;
	uint64_t used = 0;
	blkptr_t *bps;
	uint64_t nalloc = 0;
	uint64_t nbad = 0;
	uint64_t first = 0;
	uint64_t nshort = 0;
	uint_t old_pct = metaslab_force_ganging_pct;
	dmu_tx_t *tx;
	uint64_t txg;

	/* The space in use is only up to date after a sync. */
	txg_wait_synced(spa_get_dsl(spa), 0);
	avail = metaslab_class_get_space(mc) - metaslab_class_get_alloc(mc);
	keep = metaslab_class_get_space(mc) / ZTEST_PE_DYN_KEEP;
	budget = avail > keep ? avail - keep : 0;
	max = budget / ZTEST_PE_DYN_MIN + 1;
	bps = kmem_zalloc(max * sizeof (blkptr_t), KM_SLEEP);

	tx = dmu_tx_create(os);
	dmu_tx_hold_bonus(tx, ZTEST_DIROBJ);
	VERIFY0(dmu_tx_assign(tx, DMU_TX_WAIT));
	txg = dmu_tx_get_txg(tx);
	/*
	 * The blocks below are given back at once, in open context; let the
	 * sync of txg - 1 (which may condense their metaslabs) finish first.
	 * The held tx keeps txg from syncing.
	 */
	txg_wait_synced(spa_get_dsl(spa), txg - 1);

	/* Forced ganging would also turn the big requests down. */
	metaslab_force_ganging_pct = 0;
	while (nalloc < max && used < budget) {
		blkptr_t *bp = &bps[nalloc];
		boolean_t slog;
		uint64_t asize;
		uint64_t need;

		if (zio_alloc_zil(spa, os, txg, bp, ZTEST_PE_DYN_MIN,
		    ZTEST_PE_LWBSZ, &slog, B_FALSE) != 0)
			break;
		/*
		 * zio_alloc_zil() rounds the psize it reports down to the
		 * ZIL's own granule, which can hide a short allocation.  Check
		 * the largest psize the allocation can hold instead.
		 */
		asize = DVA_GET_ASIZE(&bp->blk_dva[0]);
		need = vdev_psize_to_asize_txg(ps->ps_vd,
		    vdev_asize_to_psize_txg(ps->ps_vd, asize, txg), txg);
		if (need > asize && nbad++ == 0)
			first = nalloc;
		if (asize < vdev_psize_to_asize_txg(ps->ps_vd,
		    ZTEST_PE_LWBSZ, txg))
			nshort++;
		used += asize;
		nalloc++;
	}
	metaslab_force_ganging_pct = old_pct;
	if (ztest_opts.zo_verbose >= 3)
		(void) printf("parity epochs: epoch %llu, %llu dynamic "
		    "allocations, %llu cut short\n", (u_longlong_t)epoch,
		    (u_longlong_t)nalloc, (u_longlong_t)nshort);
	while (nalloc > 0)
		metaslab_free(spa, &bps[--nalloc], txg, B_TRUE);
	dmu_tx_commit(tx);
	kmem_free(bps, max * sizeof (blkptr_t));

	ztest_pe_expect(nbad == 0, "epoch %llu: %llu dynamically sized "
	    "allocations hold less than the layout of their block needs, "
	    "the first is number %llu", (u_longlong_t)epoch,
	    (u_longlong_t)nbad, (u_longlong_t)first);
}

typedef struct ztest_pe_zil_walk {
	vdev_t		*zw_vd;
	uint64_t	zw_blocks;
	uint64_t	zw_bad;
} ztest_pe_zil_walk_t;

static int
ztest_pe_zil_block(zilog_t *zilog, const blkptr_t *bp, void *arg,
    uint64_t txg)
{
	(void) zilog, (void) txg;
	ztest_pe_zil_walk_t *zw = arg;

	zw->zw_blocks++;
	for (int d = 0; d < BP_GET_NDVAS(bp); d++) {
		if (vdev_psize_to_asize_txg(zw->zw_vd, BP_GET_PSIZE(bp),
		    BP_GET_PHYSICAL_BIRTH(bp)) > DVA_GET_ASIZE(&bp->blk_dva[d]))
			zw->zw_bad++;
	}

	return (0);
}

static int
ztest_pe_zil_record(zilog_t *zilog, const lr_t *lr, void *arg, uint64_t txg)
{
	(void) zilog, (void) lr, (void) arg, (void) txg;

	return (0);
}

/*
 * Write objects through the ZIL in bursts, each followed by a commit, and
 * check that every log block holds its layout.
 */
static void
ztest_pe_zil_burst(ztest_pe_ctx_t *ps, uint64_t epoch)
{
	ztest_ds_t *zd = ps->ps_zd;
	ztest_pe_zil_walk_t zw = { .zw_vd = ps->ps_vd };

	for (uint64_t i = 0; i < ZTEST_PE_ZIL; i++) {
		ztest_pe_put(zd, ZTEST_PE_K_ZIL, epoch, i, ps->ps_buf);
		if (i % 5 == 4)
			VERIFY0(zil_commit(zd->zd_zilog, 0));
	}
	VERIFY0(zil_commit(zd->zd_zilog, 0));

	(void) zil_parse(zd->zd_zilog, ztest_pe_zil_block, ztest_pe_zil_record,
	    &zw, 0, B_FALSE);
	ztest_pe_expect(zw.zw_bad == 0, "epoch %llu: %llu of %llu log blocks "
	    "hold less than the layout of their block needs",
	    (u_longlong_t)epoch, (u_longlong_t)zw.zw_bad,
	    (u_longlong_t)zw.zw_blocks);
}

/* Wait for the first txg of an epoch to be the open one. */
static void
ztest_pe_wait_epoch(spa_t *spa, uint64_t start)
{
	while (spa_last_synced_txg(spa) + 1 < start)
		txg_wait_synced(spa_get_dsl(spa), spa_last_synced_txg(spa) + 1);
}

/* Sync long enough for frees to be reusable, which takes a few txgs. */
static void
ztest_pe_settle(spa_t *spa)
{
	for (int i = 0; i < TXG_DEFER_SIZE + 2; i++)
		txg_wait_synced(spa_get_dsl(spa), 0);
}

/*
 * Write the same data to several objects of the epoch, deduplicated, after
 * freeing half of those of the epoch before.  The number of copies goes 1,
 * 2, 3, 1, ... (an encrypted dataset holds at most 2).  The dedup table
 * entry of the data was born in the first epoch, and with fast dedup it has
 * a single set of DVAs for every number of copies: a write that asks for
 * more copies than the entry has would add DVAs allocated in the layout of
 * another epoch to an entry read in the layout of the first, so it has to
 * be written as a block of its own instead.  The epoch that asks for one
 * copy again reads the entry in the layout of the first epoch.
 */
static void
ztest_pe_dedup_burst(ztest_pe_ctx_t *ps, uint64_t epoch)
{
	ztest_ds_t *zd = ps->ps_zd;

	if (epoch > 0) {
		for (uint64_t i = 1; i < ZTEST_PE_DD; i += 2)
			ztest_pe_free(zd, ZTEST_PE_K_DD, epoch - 1, i);
	}
	(void) ztest_dsl_prop_set_uint64(zd->zd_name, ZFS_PROP_COMPRESSION,
	    ZIO_COMPRESS_OFF, B_FALSE);
	(void) ztest_dsl_prop_set_uint64(zd->zd_name, ZFS_PROP_DEDUP,
	    ZIO_CHECKSUM_SHA256, B_FALSE);
	(void) ztest_dsl_prop_set_uint64(zd->zd_name, ZFS_PROP_COPIES,
	    1 + epoch % 3, B_FALSE);
	for (uint64_t i = 0; i < ZTEST_PE_DD; i++)
		ztest_pe_put(zd, ZTEST_PE_K_DD, epoch, i, ps->ps_buf);
	txg_wait_synced(spa_get_dsl(ps->ps_spa), 0);
	(void) ztest_dsl_prop_set_uint64(zd->zd_name, ZFS_PROP_COPIES, 1,
	    B_TRUE);
	(void) ztest_dsl_prop_set_uint64(zd->zd_name, ZFS_PROP_DEDUP,
	    ZIO_CHECKSUM_OFF, B_TRUE);
	(void) ztest_dsl_prop_set_uint64(zd->zd_name, ZFS_PROP_COMPRESSION,
	    ZIO_COMPRESS_OFF, B_TRUE);
}

static void
ztest_pe_epoch_work(ztest_pe_ctx_t *ps, uint64_t epoch)
{
	spa_t *spa = ps->ps_spa;
	ztest_ds_t *zd = ps->ps_zd;
	uint_t old_pct = metaslab_force_ganging_pct;
	uint64_t old_gang = metaslab_force_ganging;

	/* The gaps left by the epoch before. */
	if (epoch > 0) {
		for (uint64_t i = 0; i < ZTEST_PE_PLAIN; i++) {
			if (!ztest_pe_plain_live(epoch - 1, i, epoch))
				ztest_pe_free(zd, ZTEST_PE_K_PLAIN, epoch - 1,
				    i);
		}
		ztest_pe_settle(spa);
	}
	ztest_pe_dynamic_check(ps, epoch);

	for (uint64_t i = 0; i < ZTEST_PE_PLAIN; i++)
		ztest_pe_put(zd, ZTEST_PE_K_PLAIN, epoch, i, ps->ps_buf);
	txg_wait_synced(spa_get_dsl(spa), 0);
	ztest_pe_dedup_burst(ps, epoch);

	/*
	 * The threshold is above the ZIL's largest block, so that forced
	 * ganging never refuses a log block, which cannot gang.
	 */
	metaslab_force_ganging = ZTEST_PE_GANG_MIN;
	metaslab_force_ganging_pct = 100;
	for (uint64_t i = 0; i < ZTEST_PE_GANG; i++)
		ztest_pe_put(zd, ZTEST_PE_K_GANG, epoch, i, ps->ps_buf);
	txg_wait_synced(spa_get_dsl(spa), 0);
	metaslab_force_ganging_pct = old_pct;
	metaslab_force_ganging = old_gang;

	ztest_pe_zil_burst(ps, epoch);
	txg_wait_synced(spa_get_dsl(spa), 0);
}

/*
 * A vdev that has a table must refuse to be expanded: the combination cannot
 * be imported.
 */
static void
ztest_pe_attach_refused(spa_t *spa, vdev_t *rzvd)
{
	char *newpath = kmem_alloc(MAXPATHLEN, KM_SLEEP);
	uint64_t size = vdev_get_min_asize(rzvd->vdev_child[0]);
	nvlist_t *root;
	int error;

	(void) snprintf(newpath, MAXPATHLEN, ztest_dev_template,
	    ztest_opts.zo_dir, ztest_opts.zo_pool, rzvd->vdev_children);
	root = make_vdev_root(newpath, NULL, NULL, size + size / 10,
	    ztest_get_ashift(), NULL, 0, 0, 1);
	error = spa_vdev_attach(spa, rzvd->vdev_guid, root, B_FALSE, B_FALSE);
	nvlist_free(root);
	kmem_free(newpath, MAXPATHLEN);
	ztest_pe_expect(error == ZFS_ERR_VDEV_NOTSUP, "attaching a disk to a "
	    "raidz vdev that has a parity-epoch table returned %d, expected "
	    "%d", error, ZFS_ERR_VDEV_NOTSUP);
}

static uint64_t
ztest_pe_errors(vdev_t *vd)
{
	uint64_t n = 0;

	for (uint64_t c = 0; c < vd->vdev_children; c++)
		n += ztest_pe_errors(vd->vdev_child[c]);
	if (vd->vdev_ops->vdev_op_leaf) {
		n += vd->vdev_stat.vs_read_errors +
		    vd->vdev_stat.vs_write_errors +
		    vd->vdev_stat.vs_checksum_errors;
	}

	return (n);
}

static void
ztest_pe_clear_errors(spa_t *spa)
{
	spa_vdev_state_enter(spa, SCL_NONE);
	vdev_clear(spa, NULL);
	(void) spa_vdev_state_exit(spa, NULL, 0);
}

/*
 * Scrub, and count the errors the leaves report.  Without damage nothing
 * may be found, so a repair means a block was written wrongly.  After damage
 * the scrub finds what reads did not touch, such as parity columns, and
 * repairs it.
 */
static void
ztest_pe_scrub(ztest_pe_ctx_t *ps, const char *when, boolean_t damaged)
{
	spa_t *spa = ps->ps_spa;
	int error = ztest_scrub_impl(spa);
	uint64_t nerr;

	if (error == EBUSY)
		error = 0;
	spa_config_enter(spa, SCL_VDEV | SCL_STATE, FTAG, RW_READER);
	nerr = ztest_pe_errors(spa->spa_root_vdev);
	spa_config_exit(spa, SCL_VDEV | SCL_STATE, FTAG);
	ztest_pe_expect(error == 0, "the scrub %s ended with error %d", when,
	    error);
	ztest_pe_expect(damaged || nerr == 0, "the scrub %s found %llu "
	    "errors in blocks nobody damaged", when, (u_longlong_t)nerr);
	ztest_pe_clear_errors(spa);
}

/* Invert a range of a leaf, in its file, below the pool's back. */
static void
ztest_pe_invert(vdev_t *cvd, uint64_t offset, uint64_t size)
{
	uint64_t off = offset + VDEV_LABEL_START_SIZE;
	uint8_t *data = malloc(size);
	int fd = open(cvd->vdev_path, O_RDWR);

	if (fd == -1 || data == NULL || pread(fd, data, size, off) != size)
		fatal(B_TRUE, "can't read %s", cvd->vdev_path);
	for (uint64_t b = 0; b < size; b++)
		data[b] = ~data[b];
	if (pwrite(fd, data, size, off) != size)
		fatal(B_TRUE, "can't write %s", cvd->vdev_path);
	(void) close(fd);
	free(data);
}

/*
 * Damage a block on as many children as its own parity can lose, less the
 * children in the mask of those that are missing: every column the block
 * has on them, in every row.  The children are those of the first row, its
 * data columns first.  A block laid out narrower than the vdev has rows of
 * its own width over consecutive children, so a child holds a column of
 * several rows, and each row loses at most as many columns as its parity.
 * Return the number of columns damaged.
 */
static int
ztest_pe_damage_block(ztest_pe_ctx_t *ps, const blkptr_t *bp, uint64_t missing)
{
	vdev_t *vd = ps->ps_vd;
	vdev_raidz_t *vdrz = vd->vdev_tsd;
	uint64_t birth = BP_GET_PHYSICAL_BIRTH(bp);
	uint64_t ashift = vd->vdev_ashift;
	uint64_t width;
	uint64_t parity;
	uint64_t want;
	uint64_t chosen = 0;
	uint64_t nchosen = 0;
	zio_t zio;
	raidz_map_t *rm;
	raidz_row_t *rr;
	int ndamaged = 0;

	VERIFY3U(vd->vdev_children, <=, 64);
	ztest_pe_layout_of(ps->ps_table, ps->ps_nent, vd, birth, &width,
	    &parity);
	want = parity - MIN(parity, (uint64_t)__builtin_popcountll(missing));
	if (want == 0)
		return (0);

	memset(&zio, 0, sizeof (zio));
	zio.io_offset = DVA_GET_OFFSET(&bp->blk_dva[0]);
	zio.io_size = P2ROUNDUP_TYPED(BP_GET_PSIZE(bp), 1ULL << ashift,
	    uint64_t);
	zio.io_type = ZIO_TYPE_READ;
	zio.io_abd = abd_alloc_for_io(zio.io_size, B_FALSE);

	if (width == vdrz->vd_physical_width) {
		rm = vdev_raidz_map_alloc(&zio, ashift, width, parity);
		ASSERT3U(rm->rm_nrows, ==, 1);
	} else {
		rm = vdev_raidz_map_alloc_expanded(&zio, ashift,
		    vdrz->vd_physical_width, width, parity, UINT64_MAX,
		    UINT64_MAX, B_FALSE);
	}
	for (int r = 0; r < rm->rm_nrows; r++)
		ASSERT3U(rm->rm_row[r]->rr_firstdatacol, ==, parity);

	/* Data columns, then parity columns, as far as the parity goes. */
	rr = rm->rm_row[0];
	for (int i = 0; i < rr->rr_cols && nchosen < want; i++) {
		raidz_col_t *rc =
		    &rr->rr_col[(rr->rr_firstdatacol + i) % rr->rr_cols];
		uint64_t bit = 1ULL << rc->rc_devidx;

		if (rc->rc_size == 0 || ((missing | chosen) & bit) != 0)
			continue;
		chosen |= bit;
		nchosen++;
	}

	for (int r = 0; r < rm->rm_nrows; r++) {
		rr = rm->rm_row[r];
		for (int c = 0; c < rr->rr_cols; c++) {
			raidz_col_t *rc = &rr->rr_col[c];

			if (rc->rc_size == 0 ||
			    (chosen & (1ULL << rc->rc_devidx)) == 0)
				continue;
			ztest_pe_invert(vd->vdev_child[rc->rc_devidx],
			    rc->rc_offset, rc->rc_size);
			ndamaged++;
		}
	}

	vdev_raidz_map_free(rm);
	abd_free(zio.io_abd);

	return (ndamaged);
}

/* The number of objects of a kind written in an epoch. */
static uint64_t
ztest_pe_count(int kind)
{
	switch (kind) {
	case ZTEST_PE_K_PLAIN:
		return (ZTEST_PE_PLAIN);
	case ZTEST_PE_K_GANG:
		return (ZTEST_PE_GANG);
	case ZTEST_PE_K_ZIL:
		return (ZTEST_PE_ZIL);
	case ZTEST_PE_K_LOG:
		return (ZTEST_PE_LOG);
	default:
		return (ZTEST_PE_DEG);
	}
}

/*
 * Damage the block of every object that is on disk, as far as its own
 * parity allows on top of the missing children, and return the number of
 * blocks.
 */
static uint64_t
ztest_pe_damage_all(ztest_pe_ctx_t *ps, uint64_t current, uint64_t missing)
{
	ztest_ds_t *zd = ps->ps_zd;
	objset_t *os = zd->zd_os;
	uint64_t ndamaged = 0;
	uint64_t nblocks = 0;

	/* The big blocks that gang are read through their header, not hit. */
	for (int kind = ZTEST_PE_K_PLAIN; kind <= ZTEST_PE_K_DEG; kind++) {
		if (kind == ZTEST_PE_K_GANG ||
		    (kind == ZTEST_PE_K_DEG && !ps->ps_has_deg))
			continue;
		for (uint64_t e = 0; e < ZTEST_PE_EPOCHS; e++) {
			if ((kind == ZTEST_PE_K_LOG ||
			    kind == ZTEST_PE_K_DEG) && e != current)
				continue;
			for (uint64_t i = 0; i < ztest_pe_count(kind); i++) {
				ztest_od_t od;
				dmu_buf_t *db;
				const blkptr_t *bp;

				if (kind == ZTEST_PE_K_PLAIN &&
				    !ztest_pe_plain_live(e, i, current))
					continue;
				ztest_pe_od(&od, kind, e, i);
				mutex_enter(&zd->zd_dirobj_lock);
				if (ztest_lookup(zd, &od, 1) != 0) {
					mutex_exit(&zd->zd_dirobj_lock);
					continue;
				}
				mutex_exit(&zd->zd_dirobj_lock);
				VERIFY0(dmu_buf_hold(os, od.od_object, 0,
				    FTAG, &db, DMU_READ_NO_PREFETCH));
				bp = dmu_buf_get_blkptr(db);
				if (bp != NULL && !BP_IS_HOLE(bp) &&
				    !BP_IS_EMBEDDED(bp) && !BP_IS_GANG(bp) &&
				    BP_GET_NDVAS(bp) == 1) {
					ndamaged += ztest_pe_damage_block(ps,
					    bp, missing);
					nblocks++;
				}
				dmu_buf_rele(db, FTAG);
			}
		}
	}

	if (ztest_opts.zo_verbose >= 1)
		(void) printf("parity epochs: damaged %llu columns of %llu "
		    "blocks\n", (u_longlong_t)ndamaged, (u_longlong_t)nblocks);

	return (nblocks);
}

/*
 * Damage the block of every object that is on disk, as far as its own
 * parity allows, read all of them back and compare.
 */
static void
ztest_pe_reconstruct_check(ztest_pe_ctx_t *ps, uint64_t current)
{
	ztest_pe_expect(ztest_pe_damage_all(ps, current, 0) != 0,
	    "no block to damage");

	/* Everything has to read back as written, from the repaired disks. */
	ztest_pe_check_all(ps, current, B_TRUE);
}

/*
 * Take count children of the vdev offline, at random, and return them as a
 * mask of child ids.
 */
static uint64_t
ztest_pe_offline(ztest_pe_ctx_t *ps, uint64_t count)
{
	spa_t *spa = ps->ps_spa;
	vdev_t *vd = ps->ps_vd;
	uint64_t guids[VDEV_RAIDZ_MAXPARITY];
	uint64_t missing = 0;
	uint64_t n = 0;

	VERIFY3U(count, <=, VDEV_RAIDZ_MAXPARITY);
	VERIFY3U(count, <, vd->vdev_children);
	VERIFY3U(vd->vdev_children, <=, 64);
	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	while (n < count) {
		uint64_t c = ztest_random(vd->vdev_children);

		if ((missing & (1ULL << c)) != 0)
			continue;
		missing |= 1ULL << c;
		guids[n++] = vd->vdev_child[c]->vdev_guid;
	}
	spa_config_exit(spa, SCL_VDEV, FTAG);

	for (uint64_t i = 0; i < n; i++) {
		int error = vdev_offline(spa, guids[i], ZFS_OFFLINE_TEMPORARY);

		ztest_pe_expect(error == 0, "offlining child %llu of %llu of a "
		    "raidz vdev returned %d", (u_longlong_t)i + 1,
		    (u_longlong_t)n, error);
	}
	if (ztest_opts.zo_verbose >= 1)
		(void) printf("parity epochs: children 0x%llx offline\n",
		    (u_longlong_t)missing);

	return (missing);
}

/*
 * Replace a child of the vdev with a new file and wait for the replacement
 * to finish.  The new child starts empty, so the resilver has to rebuild
 * the columns of every block it holds, in every epoch: the scrub that
 * follows may not find anything to repair.
 */
static void
ztest_pe_replace_check(ztest_pe_ctx_t *ps)
{
	spa_t *spa = ps->ps_spa;
	vdev_t *vd = ps->ps_vd;
	char *newpath = kmem_alloc(MAXPATHLEN, KM_SLEEP);
	vdev_t *oldvd;
	uint64_t oldguid;
	uint64_t size;
	nvlist_t *root;
	boolean_t gone = B_FALSE;
	int error;

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	oldvd = vd->vdev_child[ztest_random(vd->vdev_children)];
	oldguid = oldvd->vdev_guid;
	size = vdev_get_min_asize(oldvd);
	(void) strlcpy(newpath, oldvd->vdev_path, MAXPATHLEN);
	spa_config_exit(spa, SCL_VDEV, FTAG);
	newpath[strlen(newpath) - 1] =
	    newpath[strlen(newpath) - 1] == 'a' ? 'b' : 'a';

	root = make_vdev_root(newpath, NULL, NULL, size + size / 10,
	    ztest_get_ashift(), NULL, 0, 0, 1);
	error = spa_vdev_attach(spa, oldguid, root, B_TRUE, B_FALSE);
	nvlist_free(root);
	ztest_pe_expect(error == 0, "replacing a child of a raidz vdev with "
	    "%s returned %d", newpath, error);

	/* The old child goes once the resilver is done. */
	for (int i = 0; error == 0 && !gone && i < 2400; i++) {
		txg_wait_synced(spa_get_dsl(spa), 0);
		spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
		gone = vdev_lookup_by_guid(spa->spa_root_vdev, oldguid) ==
		    NULL;
		spa_config_exit(spa, SCL_VDEV, FTAG);
		if (!gone)
			(void) poll(NULL, 0, 50);
	}
	ztest_pe_expect(error != 0 || gone, "the replacement by %s did not "
	    "finish", newpath);
	if (ztest_opts.zo_verbose >= 1)
		(void) printf("parity epochs: replaced a child by %s\n",
		    newpath);
	kmem_free(newpath, MAXPATHLEN);

	ztest_pe_report("the replacement");
	ztest_pe_scrub(ps, "after the replacement", B_FALSE);
}

/*
 * With as many children offline as the lowest parity of the vdev, read
 * everything back and write more, then bring the children back.  The blocks
 * written meanwhile lack their columns on those children, and the resilver
 * has to find every such block, whatever the layout of its epoch: the scrub
 * that follows may not find anything to repair.
 */
static void
ztest_pe_degraded_check(ztest_pe_ctx_t *ps, uint64_t current)
{
	spa_t *spa = ps->ps_spa;

	(void) ztest_pe_offline(ps, ztest_pe_min_parity(ps->ps_vd));
	ztest_pe_report("the offlining");
	ztest_pe_check_all(ps, current, B_TRUE);
	ztest_pe_report("the degraded reads");

	for (uint64_t i = 0; i < ZTEST_PE_DEG; i++)
		ztest_pe_put(ps->ps_zd, ZTEST_PE_K_DEG, current, i, ps->ps_buf);
	txg_wait_synced(spa_get_dsl(spa), 0);
	ps->ps_has_deg = B_TRUE;
	ztest_pe_check_all(ps, current, B_TRUE);
	ztest_pe_report("the degraded writes");

	ztest_pe_expect(ztest_pe_quiesce(spa), "the children are not back");
	ztest_pe_scrub(ps, "after the resilver", B_FALSE);
}

/*
 * With as many children offline as the lowest parity of the vdev, damage
 * every block on as many other children as its own parity can lose on top
 * of them, read everything back, and bring the children back.  The reads
 * rebuild each row from what is missing and what is wrong together.
 */
static void
ztest_pe_degraded_damage_check(ztest_pe_ctx_t *ps, uint64_t current)
{
	spa_t *spa = ps->ps_spa;
	uint64_t missing;

	missing = ztest_pe_offline(ps, ztest_pe_min_parity(ps->ps_vd));
	ztest_pe_report("the offlining");
	(void) ztest_pe_damage_all(ps, current, missing);
	ztest_pe_check_all(ps, current, B_TRUE);
	ztest_pe_report("the degraded reconstruction");

	ztest_pe_expect(ztest_pe_quiesce(spa), "the children are not back");
	ztest_pe_scrub(ps, "after the degraded damage", B_TRUE);
	ztest_pe_scrub(ps, "after its repair", B_FALSE);
}

/*
 * The vdev must not claim more redundancy than the lowest parity any of its
 * blocks has: offline as many children as that parity, and the next one has
 * to be refused.
 */
static void
ztest_pe_tolerance_check(ztest_pe_ctx_t *ps)
{
	spa_t *spa = ps->ps_spa;
	vdev_t *vd = ps->ps_vd;
	vdev_raidz_t *vdrz = vd->vdev_tsd;
	uint64_t minp = ztest_pe_min_parity(vd);
	uint64_t guids[VDEV_RAIDZ_MAXPARITY + 1];
	int error;

	/* With the vdev's own parity the lowest, nothing differs to claim. */
	if (minp >= vdrz->vd_nparity)
		return;

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	for (uint64_t i = 0; i <= minp; i++)
		guids[i] = vd->vdev_child[i]->vdev_guid;
	spa_config_exit(spa, SCL_VDEV, FTAG);

	for (uint64_t i = 0; i < minp; i++) {
		error = vdev_offline(spa, guids[i], ZFS_OFFLINE_TEMPORARY);
		ztest_pe_expect(error == 0, "offlining child %llu of a raidz "
		    "vdev whose lowest parity is %llu returned %d",
		    (u_longlong_t)i, (u_longlong_t)minp, error);
	}
	error = vdev_offline(spa, guids[minp], ZFS_OFFLINE_TEMPORARY);
	ztest_pe_expect(error == EBUSY, "offlining child %llu of a raidz vdev "
	    "whose lowest parity is %llu, and its own %llu, returned %d, "
	    "expected %d: blocks of parity %llu cannot lose that many",
	    (u_longlong_t)minp, (u_longlong_t)minp,
	    (u_longlong_t)vdrz->vd_nparity, error, EBUSY,
	    (u_longlong_t)minp);

	ztest_pe_expect(ztest_pe_quiesce(spa), "the children are not back");
}

/* Pass 1: build the epochs, check them, and die with the log unsynced. */
static void
ztest_pe_run(ztest_shared_t *zs, spa_t *spa)
{
	vdev_t *rzvd = spa->spa_root_vdev->vdev_child[0];
	vdev_raidz_t *vdrz = rzvd->vdev_tsd;
	ztest_pe_ctx_t *ps = kmem_zalloc(sizeof (*ps), KM_SLEEP);
	uint64_t parity[ZTEST_PE_EPOCHS];
	uint64_t width[ZTEST_PE_EPOCHS];
	uint64_t phys;
	uint64_t maxp;
	uint64_t bufsz = ZTEST_PE_BIGSZ;

	ASSERT3U(ztest_opts.zo_pe_test, ==, ZTEST_PE_REQUESTED);
	ztest_pe_failed = 0;

	if (rzvd->vdev_ops != &vdev_raidz_ops || vdrz->vd_parity_epochs != NULL)
		fatal(B_FALSE, "-W needs a raidz top-level vdev without a "
		    "parity-epoch table");
	if (!spa_feature_is_enabled(spa, SPA_FEATURE_RAIDZ_PARITY_EPOCHS))
		fatal(B_FALSE, "feature@raidz_parity_epochs is not enabled");
	if (spa_maxblocksize(spa) < ZTEST_PE_BIGSZ)
		fatal(B_FALSE, "-W needs blocks of %d bytes, "
		    "feature@large_blocks is not enabled", ZTEST_PE_BIGSZ);

	/*
	 * The vdev's own parity, the next two in the cycle 1, 2, 3, then the
	 * second again.  Whatever the vdev's own parity is, one epoch is above
	 * it or below it, and the last one is not its own.
	 */
	phys = vdrz->vd_physical_width;
	parity[0] = vdrz->vd_nparity;
	parity[1] = parity[0] % 3 + 1;
	parity[2] = parity[1] % 3 + 1;
	parity[3] = parity[1];
	for (uint64_t e = 0; e < ZTEST_PE_FULL; e++)
		width[e] = phys;

	/*
	 * Then two epochs narrower than the vdev, of parities that differ from
	 * the epoch before; the vdev has four children or more, so there are
	 * two such parities.  The last one has a single data column, so that
	 * a block spans as many rows as it has sectors: the log and the writes
	 * made while children are missing are born in it.
	 */
	VERIFY3U(phys, >=, 4);
	maxp = MIN(VDEV_RAIDZ_MAXPARITY, phys - 2);
	for (uint64_t e = ZTEST_PE_FULL; e < ZTEST_PE_EPOCHS; e++) {
		do {
			parity[e] = 1 + ztest_random(maxp);
		} while (parity[e] == parity[e - 1]);
		width[e] = parity[e] + 1;
		if (e + 1 < ZTEST_PE_EPOCHS)
			width[e] += ztest_random(phys - 1 - parity[e]);
	}

	ps->ps_spa = spa;
	ps->ps_vd = rzvd;
	ps->ps_zd = &ztest_ds[0];
	ps->ps_buf = kmem_alloc(bufsz, KM_SLEEP);
	VERIFY0(ztest_dataset_open(0));

	for (uint64_t epoch = 0; epoch < ZTEST_PE_EPOCHS; epoch++) {
		uint64_t start;

		if (epoch > 0) {
			VERIFY0(ztest_pe_store(spa, 0, width[epoch],
			    parity[epoch], 4 + ztest_random(4), &start));
			ztest_pe_wait_epoch(spa, start);
		}
		ps->ps_nent = ztest_pe_get_all(rzvd, ps->ps_table);
		if (ztest_opts.zo_verbose >= 1)
			(void) printf("parity epochs: epoch %llu, width %llu, "
			    "parity %llu, %llu entries\n", (u_longlong_t)epoch,
			    (u_longlong_t)width[epoch],
			    (u_longlong_t)parity[epoch],
			    (u_longlong_t)ps->ps_nent);

		ztest_pe_epoch_work(ps, epoch);
		ztest_pe_check_all(ps, epoch, B_TRUE);
		ztest_pe_report("an epoch");
	}

	for (uint64_t e = 1; e < ZTEST_PE_EPOCHS; e++) {
		ztest_pe_expect(ps->ps_ngang[e] != 0, "no gang block was born "
		    "in epoch %llu, the test checked nothing there",
		    (u_longlong_t)e);
	}
	ztest_pe_scrub(ps, "after the epochs", B_FALSE);
	ztest_pe_attach_refused(spa, rzvd);
	ztest_pe_report("the epochs");

	/*
	 * The last burst, in the last epoch, written to the log and not
	 * synced: small writes are copied into the log and big ones written
	 * as blocks of their own, which gang, and the log points at them.  The
	 * kill that follows leaves them to the next pass, which claims the
	 * blocks and replays the records.
	 */
	txg_wait_synced(spa_get_dsl(spa), 0);
	metaslab_force_ganging = ZTEST_PE_GANG_MIN;
	metaslab_force_ganging_pct = 100;
	for (uint64_t i = 0; i < ZTEST_PE_LOG; i++) {
		ztest_pe_put(ps->ps_zd, ZTEST_PE_K_LOG, ZTEST_PE_EPOCHS - 1, i,
		    ps->ps_buf);
	}
	VERIFY0(zil_commit(ps->ps_zd->zd_zilog, 0));

	if (ztest_opts.zo_verbose >= 1)
		(void) printf("killing the parity-epoch test with the log "
		    "unsynced\n");
	ztest_shared_opts->zo_pe_test = ZTEST_PE_KILLED;
	ztest_kill(zs);
}

/* Pass 2: the pool, its table and its log have come back from the dead. */
static void
ztest_pe_check(ztest_shared_t *zs, spa_t *spa)
{
	vdev_t *rzvd = spa->spa_root_vdev->vdev_child[0];
	ztest_pe_ctx_t *ps = kmem_zalloc(sizeof (*ps), KM_SLEEP);
	uint64_t current = ZTEST_PE_EPOCHS - 1;

	(void) zs;
	ASSERT3U(ztest_opts.zo_pe_test, ==, ZTEST_PE_KILLED);
	ztest_pe_failed = 0;
	ztest_shared_opts->zo_pe_test = ZTEST_PE_CHECKED;

	ps->ps_spa = spa;
	ps->ps_vd = rzvd;
	ps->ps_zd = &ztest_ds[0];
	ps->ps_buf = kmem_alloc(ZTEST_PE_BIGSZ, KM_SLEEP);
	ps->ps_has_log = B_TRUE;
	ps->ps_nent = ztest_pe_get_all(rzvd, ps->ps_table);
	ztest_pe_expect(ps->ps_nent == ZTEST_PE_EPOCHS, "the table has %llu "
	    "entries, expected %d", (u_longlong_t)ps->ps_nent,
	    ZTEST_PE_EPOCHS);
	ztest_pe_report("the table");
	ztest_pe_clear_errors(spa);
	VERIFY0(ztest_dataset_open(0));

	/*
	 * What the log held, then everything, from a cold cache once the
	 * replayed writes are on disk.
	 */
	for (uint64_t i = 0; i < ZTEST_PE_LOG; i++)
		ztest_pe_check_object(ps, ZTEST_PE_K_LOG, current, i, B_FALSE);
	txg_wait_synced(spa_get_dsl(spa), 0);
	ztest_pe_check_all(ps, current, B_TRUE);
	ztest_pe_report("the first read");
	ztest_pe_scrub(ps, "after the kill", B_FALSE);

	/* Every row reconstructed with the parity it was written with. */
	ztest_pe_reconstruct_check(ps, current);
	ztest_pe_report("the reconstruction");
	ztest_pe_scrub(ps, "after the damage", B_TRUE);
	ztest_pe_scrub(ps, "after the repair", B_FALSE);

	/* A new child, children missing, and missing with others damaged. */
	ztest_pe_replace_check(ps);
	ztest_pe_report("the replacement scrub");
	ztest_pe_degraded_check(ps, current);
	ztest_pe_report("the resilver");
	ztest_pe_degraded_damage_check(ps, current);
	ztest_pe_report("the degraded damage");

	ztest_pe_attach_refused(spa, rzvd);
	ztest_pe_tolerance_check(ps);
	ztest_pe_report("the tolerance");

	/* Free the gang blocks, born in every epoch. */
	for (uint64_t e = 0; e < ZTEST_PE_EPOCHS; e++) {
		for (uint64_t i = 0; i < ZTEST_PE_GANG; i++)
			ztest_pe_free(ps->ps_zd, ZTEST_PE_K_GANG, e, i);
		for (uint64_t i = 0; i < ZTEST_PE_DD; i++)
			ztest_pe_free(ps->ps_zd, ZTEST_PE_K_DD, e, i);
	}
	txg_wait_synced(spa_get_dsl(spa), 0);
	ps->ps_gang_freed = B_TRUE;
	ps->ps_dd_freed = B_TRUE;
	ztest_pe_check_all(ps, current, B_TRUE);
	ztest_pe_report("the frees");

	ztest_dataset_close(0);
	kmem_free(ps->ps_buf, ZTEST_PE_BIGSZ);
	kmem_free(ps, sizeof (*ps));
	txg_wait_synced(spa_get_dsl(spa), 0);
	if (ztest_opts.zo_verbose >= 1)
		(void) printf("raidz parity-epoch test complete\n");
}

static void
ztest_generic_run(ztest_shared_t *zs, spa_t *spa)
{
	kthread_t **run_threads;
	int i, ndatasets;

	run_threads = kmem_zalloc(ztest_opts.zo_threads * sizeof (kthread_t *),
	    KM_SLEEP);

	/*
	 * Actual number of datasets to be used.
	 */
	ndatasets = MIN(ztest_opts.zo_datasets, ztest_opts.zo_threads);

	/*
	 * Prepare the datasets first.
	 */
	for (i = 0; i < ndatasets; i++)
		VERIFY0(ztest_dataset_open(i));

	/*
	 * Kick off all the tests that run in parallel.
	 */
	for (i = 0; i < ztest_opts.zo_threads; i++) {
		run_threads[i] = _thread_create(NULL, 0, ztest_thread,
		    (void *)(uintptr_t)i, 0, NULL, TS_RUN | TS_JOINABLE,
		    defclsyspri);
	}

	/*
	 * Wait for all of the tests to complete.
	 */
	for (i = 0; i < ztest_opts.zo_threads; i++)
		VERIFY0(thread_join(run_threads[i]));

	/*
	 * Close all datasets. This must be done after all the threads
	 * are joined so we can be sure none of the datasets are in-use
	 * by any of the threads.
	 */
	for (i = 0; i < ndatasets; i++)
		ztest_dataset_close(i);

	txg_wait_synced(spa_get_dsl(spa), 0);

	zs->zs_alloc = metaslab_class_get_alloc(spa_normal_class(spa));
	zs->zs_space = metaslab_class_get_space(spa_normal_class(spa));

	kmem_free(run_threads, ztest_opts.zo_threads * sizeof (kthread_t *));
}

/*
 * Setup our test context and kick off threads to run tests on all datasets
 * in parallel.
 */
static void
ztest_run(ztest_shared_t *zs)
{
	spa_t *spa;
	objset_t *os;
	kthread_t *resume_thread, *deadman_thread;
	uint64_t object;
	int error;
	int t, d;

	ztest_exiting = B_FALSE;

	/*
	 * Initialize parent/child shared state.
	 */
	mutex_init(&ztest_vdev_lock, NULL, MUTEX_DEFAULT, NULL);
	mutex_init(&ztest_checkpoint_lock, NULL, MUTEX_DEFAULT, NULL);
	VERIFY0(pthread_rwlock_init(&ztest_name_lock, NULL));

	zs->zs_thread_start = gethrtime();
	zs->zs_thread_stop =
	    zs->zs_thread_start + ztest_opts.zo_passtime * NANOSEC;
	zs->zs_thread_stop = MIN(zs->zs_thread_stop, zs->zs_proc_stop);
	zs->zs_thread_kill = zs->zs_thread_stop;
	if (ztest_random(100) < ztest_opts.zo_killrate) {
		zs->zs_thread_kill -=
		    ztest_random(ztest_opts.zo_passtime * NANOSEC);
	}

	mutex_init(&zcl.zcl_callbacks_lock, NULL, MUTEX_DEFAULT, NULL);

	list_create(&zcl.zcl_callbacks, sizeof (ztest_cb_data_t),
	    offsetof(ztest_cb_data_t, zcd_node));

	/*
	 * Open our pool.  It may need to be imported first depending on
	 * what tests were running when the previous pass was terminated.
	 */
	raidz_scratch_verify();
	kernel_init(SPA_MODE_READ | SPA_MODE_WRITE);
	error = spa_open(ztest_opts.zo_pool, &spa, FTAG);
	if (error) {
		VERIFY3S(error, ==, ENOENT);
		ztest_import_impl();
		VERIFY0(spa_open(ztest_opts.zo_pool, &spa, FTAG));
		zs->zs_metaslab_sz =
		    1ULL << spa->spa_root_vdev->vdev_child[0]->vdev_ms_shift;
	}

	metaslab_preload_limit = ztest_random(20) + 1;
	ztest_spa = spa;
	ztest_pe_verify(spa);

	/*
	 * XXX - BUGBUG raidz expansion do not run this for generic for now
	 */
	if (ztest_opts.zo_raidz_expand_test != RAIDZ_EXPAND_NONE ||
	    ztest_opts.zo_pe_test != ZTEST_PE_NONE)
		VERIFY0(vdev_raidz_impl_set("cycle"));

	dmu_objset_stats_t dds;
	VERIFY0(ztest_dmu_objset_own(ztest_opts.zo_pool,
	    DMU_OST_ANY, B_TRUE, B_TRUE, FTAG, &os));
	dsl_pool_config_enter(dmu_objset_pool(os), FTAG);
	dmu_objset_fast_stat(os, &dds);
	dsl_pool_config_exit(dmu_objset_pool(os), FTAG);
	dmu_objset_disown(os, B_TRUE, FTAG);

	/* Give the dedicated raidz expansion test more grace time */
	if (ztest_opts.zo_raidz_expand_test != RAIDZ_EXPAND_NONE)
		zfs_deadman_synctime_ms *= 2;

	/*
	 * Create a thread to periodically resume suspended I/O.
	 */
	resume_thread = _thread_create(NULL, 0, ztest_resume_thread,
	    spa, 0, NULL, TS_RUN | TS_JOINABLE, defclsyspri);

	/*
	 * Create a deadman thread and set to panic if we hang.
	 */
	deadman_thread = _thread_create(NULL, 0, ztest_deadman_thread,
	    zs, 0, NULL, TS_RUN | TS_JOINABLE, defclsyspri);

	spa->spa_deadman_failmode = ZIO_FAILURE_MODE_PANIC;

	/*
	 * Verify that we can safely inquire about any object,
	 * whether it's allocated or not.  To make it interesting,
	 * we probe a 5-wide window around each power of two.
	 * This hits all edge cases, including zero and the max.
	 */
	for (t = 0; t < 64; t++) {
		for (d = -5; d <= 5; d++) {
			error = dmu_object_info(spa->spa_meta_objset,
			    (1ULL << t) + d, NULL);
			ASSERT(error == 0 || error == ENOENT ||
			    error == EINVAL);
		}
	}

	/*
	 * If we got any ENOSPC errors on the previous run, destroy something.
	 */
	if (zs->zs_enospc_count != 0) {
		/* Not expecting ENOSPC errors during raidz expansion tests */
		ASSERT3U(ztest_opts.zo_raidz_expand_test, ==,
		    RAIDZ_EXPAND_NONE);

		int d = ztest_random(ztest_opts.zo_datasets);
		ztest_dataset_destroy(d);
		txg_wait_synced(spa_get_dsl(spa), 0);
	}
	zs->zs_enospc_count = 0;

	/*
	 * If we were in the middle of ztest_device_removal() and were killed
	 * we need to ensure the removal and scrub complete before running
	 * any tests that check ztest_device_removal_active. The removal will
	 * be restarted automatically when the spa is opened, but we need to
	 * initiate the scrub manually if it is not already in progress. Note
	 * that we always run the scrub whenever an indirect vdev exists
	 * because we have no way of knowing for sure if ztest_device_removal()
	 * fully completed its scrub before the pool was reimported.
	 *
	 * Does not apply for the RAIDZ expansion specific test runs
	 */
	if (ztest_opts.zo_raidz_expand_test == RAIDZ_EXPAND_NONE &&
	    (spa->spa_removing_phys.sr_state == DSS_SCANNING ||
	    spa->spa_removing_phys.sr_prev_indirect_vdev != -1)) {
		while (spa->spa_removing_phys.sr_state == DSS_SCANNING)
			txg_wait_synced(spa_get_dsl(spa), 0);

		error = ztest_scrub_impl(spa);
		if (error == EBUSY)
			error = 0;
		ASSERT0(error);
	}

	if (ztest_opts.zo_verbose >= 4)
		(void) printf("starting main threads...\n");

	/*
	 * Replay all logs of all datasets in the pool. This is primarily for
	 * temporary datasets which wouldn't otherwise get replayed, which
	 * can trigger failures when attempting to offline a SLOG in
	 * ztest_fault_inject().
	 */
	(void) dmu_objset_find(ztest_opts.zo_pool, ztest_replay_zil_cb,
	    NULL, DS_FIND_CHILDREN);

	if (ztest_opts.zo_raidz_expand_test == RAIDZ_EXPAND_REQUESTED)
		ztest_raidz_expand_run(zs, spa);
	else if (ztest_opts.zo_raidz_expand_test == RAIDZ_EXPAND_KILLED)
		ztest_raidz_expand_check(spa);
	else if (ztest_opts.zo_raidz_epochs_test == RAIDZ_EPOCHS_REQUESTED)
		ztest_raidz_epochs_run(zs, spa);
	else if (ztest_opts.zo_pe_test == ZTEST_PE_REQUESTED)
		ztest_pe_run(zs, spa);
	else if (ztest_opts.zo_pe_test == ZTEST_PE_KILLED)
		ztest_pe_check(zs, spa);
	else
		ztest_generic_run(zs, spa);

	/* Kill the resume and deadman threads */
	ztest_exiting = B_TRUE;
	VERIFY0(thread_join(resume_thread));
	VERIFY0(thread_join(deadman_thread));
	ztest_resume(spa);

	/*
	 * Right before closing the pool, kick off a bunch of async I/O;
	 * spa_close() should wait for it to complete.
	 */
	for (object = 1; object < 50; object++) {
		dmu_prefetch(spa->spa_meta_objset, object, 0, 0, 1ULL << 20,
		    ZIO_PRIORITY_SYNC_READ);
	}

	/* Verify that at least one commit cb was called in a timely fashion */
	if (zc_cb_counter >= ZTEST_COMMIT_CB_MIN_REG)
		VERIFY0(zc_min_txg_delay);

	spa_close(spa, FTAG);

	/*
	 * Verify that we can loop over all pools.
	 */
	spa_namespace_enter(FTAG);
	for (spa = spa_next(NULL); spa != NULL; spa = spa_next(spa))
		if (ztest_opts.zo_verbose > 3)
			(void) printf("spa_next: found %s\n", spa_name(spa));
	spa_namespace_exit(FTAG);

	/*
	 * Verify that we can export the pool and reimport it under a
	 * different name.
	 */
	if ((ztest_random(2) == 0) && !ztest_opts.zo_mmp_test) {
		char name[ZFS_MAX_DATASET_NAME_LEN];
		(void) snprintf(name, sizeof (name), "%s_import",
		    ztest_opts.zo_pool);
		ztest_spa_import_export(ztest_opts.zo_pool, name);
		ztest_spa_import_export(name, ztest_opts.zo_pool);
	}

	kernel_fini();

	list_destroy(&zcl.zcl_callbacks);
	mutex_destroy(&zcl.zcl_callbacks_lock);
	(void) pthread_rwlock_destroy(&ztest_name_lock);
	mutex_destroy(&ztest_vdev_lock);
	mutex_destroy(&ztest_checkpoint_lock);
}

static void
print_time(hrtime_t t, char *timebuf)
{
	hrtime_t s = t / NANOSEC;
	hrtime_t m = s / 60;
	hrtime_t h = m / 60;
	hrtime_t d = h / 24;

	s -= m * 60;
	m -= h * 60;
	h -= d * 24;

	timebuf[0] = '\0';

	if (d)
		(void) sprintf(timebuf,
		    "%llud%02lluh%02llum%02llus", d, h, m, s);
	else if (h)
		(void) sprintf(timebuf, "%lluh%02llum%02llus", h, m, s);
	else if (m)
		(void) sprintf(timebuf, "%llum%02llus", m, s);
	else
		(void) sprintf(timebuf, "%llus", s);
}

static nvlist_t *
make_random_pool_props(void)
{
	nvlist_t *props;

	props = fnvlist_alloc();

	/* Twenty percent of the time enable ZPOOL_PROP_DEDUP_TABLE_QUOTA */
	if (ztest_random(5) == 0) {
		fnvlist_add_uint64(props,
		    zpool_prop_to_name(ZPOOL_PROP_DEDUP_TABLE_QUOTA),
		    2 * 1024 * 1024);
	}

	/* Fifty percent of the time enable ZPOOL_PROP_AUTOREPLACE */
	if (ztest_random(2) == 0) {
		fnvlist_add_uint64(props,
		    zpool_prop_to_name(ZPOOL_PROP_AUTOREPLACE), 1);
	}

	return (props);
}

/*
 * Create a storage pool with the given name and initial vdev size.
 * Then test spa_freeze() functionality.
 */
static void
ztest_init(ztest_shared_t *zs)
{
	spa_t *spa;
	nvlist_t *nvroot, *props;
	int i;

	mutex_init(&ztest_vdev_lock, NULL, MUTEX_DEFAULT, NULL);
	mutex_init(&ztest_checkpoint_lock, NULL, MUTEX_DEFAULT, NULL);
	VERIFY0(pthread_rwlock_init(&ztest_name_lock, NULL));

	raidz_scratch_verify();
	kernel_init(SPA_MODE_READ | SPA_MODE_WRITE);

	/*
	 * Create the storage pool.
	 */
	(void) spa_destroy(ztest_opts.zo_pool);
	ztest_shared->zs_vdev_next_leaf = 0;
	zs->zs_splits = 0;
	zs->zs_mirrors = ztest_opts.zo_mirrors;
	nvroot = make_vdev_root(NULL, NULL, NULL, ztest_opts.zo_vdev_size, 0,
	    NULL, ztest_opts.zo_raid_children, zs->zs_mirrors, 1);
	props = make_random_pool_props();

	/*
	 * We don't expect the pool to suspend unless maxfaults == 0,
	 * in which case ztest_fault_inject() temporarily takes away
	 * the only valid replica.
	 */
	fnvlist_add_uint64(props,
	    zpool_prop_to_name(ZPOOL_PROP_FAILUREMODE),
	    MAXFAULTS(zs) ? ZIO_FAILURE_MODE_PANIC : ZIO_FAILURE_MODE_WAIT);

	/*
	 * Set the multihost property at creation time under -M so that every
	 * subsequent import runs the MMP activity check, which is the point
	 * of the option.  Setting the property (rather than the in-core
	 * spa_multihost) keeps it persistent and requires a non-zero hostid,
	 * which zloop.sh supplies through ZFS_HOSTID.
	 */
	if (ztest_opts.zo_mmp_test) {
		fnvlist_add_uint64(props,
		    zpool_prop_to_name(ZPOOL_PROP_MULTIHOST), 1);
	}

	for (i = 0; i < SPA_FEATURES; i++) {
		char *buf;

		if (!spa_feature_table[i].fi_zfs_mod_supported)
			continue;

		/*
		 * 75% chance of using the log space map feature. We want ztest
		 * to exercise both the code paths that use the log space map
		 * feature and the ones that don't.
		 */
		if (i == SPA_FEATURE_LOG_SPACEMAP && ztest_random(4) == 0)
			continue;

		/*
		 * split 50/50 between legacy and fast dedup; the dedicated
		 * parity-epoch test needs the entries of fast dedup, which
		 * can gain DVAs in another epoch than they were born in
		 */
		if (i == SPA_FEATURE_FAST_DEDUP && ztest_random(2) != 0 &&
		    ztest_opts.zo_pe_test == ZTEST_PE_NONE)
			continue;

		VERIFY3S(-1, !=, asprintf(&buf, "feature@%s",
		    spa_feature_table[i].fi_uname));
		fnvlist_add_uint64(props, buf, 0);
		free(buf);
	}

	VERIFY0(spa_create(ztest_opts.zo_pool, nvroot, props,
	    NULL, NULL, NULL));
	fnvlist_free(nvroot);
	fnvlist_free(props);

	VERIFY0(spa_open(ztest_opts.zo_pool, &spa, FTAG));
	ztest_spa = spa;
	ztest_dmu_sync_blocksize_tests(spa);
	zs->zs_metaslab_sz =
	    1ULL << spa->spa_root_vdev->vdev_child[0]->vdev_ms_shift;
	zs->zs_guid = spa_guid(spa);
	spa_close(spa, FTAG);

	kernel_fini();

	if (!ztest_opts.zo_mmp_test) {
		ztest_run_zdb(zs->zs_guid);
		ztest_freeze();
		ztest_run_zdb(zs->zs_guid);
	}

	(void) pthread_rwlock_destroy(&ztest_name_lock);
	mutex_destroy(&ztest_vdev_lock);
	mutex_destroy(&ztest_checkpoint_lock);
}

static void
setup_data_fd(void)
{
	static char ztest_name_data[] = "/tmp/ztest.data.XXXXXX";

	ztest_fd_data = mkstemp(ztest_name_data);
	ASSERT3S(ztest_fd_data, >=, 0);
	(void) unlink(ztest_name_data);
}

static int
shared_data_size(ztest_shared_hdr_t *hdr)
{
	int size;

	size = hdr->zh_hdr_size;
	size += hdr->zh_opts_size;
	size += hdr->zh_size;
	size += hdr->zh_stats_size * hdr->zh_stats_count;
	size += hdr->zh_ds_size * hdr->zh_ds_count;
	size += hdr->zh_scratch_state_size;
	size += hdr->zh_prng_state_size;

	return (size);
}

static void
setup_hdr(void)
{
	int size;
	ztest_shared_hdr_t *hdr;

	hdr = (void *)mmap(0, P2ROUNDUP(sizeof (*hdr), getpagesize()),
	    PROT_READ | PROT_WRITE, MAP_SHARED, ztest_fd_data, 0);
	ASSERT3P(hdr, !=, MAP_FAILED);

	VERIFY0(ftruncate(ztest_fd_data, sizeof (ztest_shared_hdr_t)));

	hdr->zh_hdr_size = sizeof (ztest_shared_hdr_t);
	hdr->zh_opts_size = sizeof (ztest_shared_opts_t);
	hdr->zh_size = sizeof (ztest_shared_t);
	hdr->zh_stats_size = sizeof (ztest_shared_callstate_t);
	hdr->zh_stats_count = ZTEST_FUNCS;
	hdr->zh_ds_size = sizeof (ztest_shared_ds_t);
	hdr->zh_ds_count = ztest_opts.zo_datasets;
	hdr->zh_scratch_state_size = sizeof (ztest_shared_scratch_state_t);
	hdr->zh_prng_state_size = sizeof (ztest_shared_prng_state_t);

	size = shared_data_size(hdr);
	VERIFY0(ftruncate(ztest_fd_data, size));

	(void) munmap((caddr_t)hdr, P2ROUNDUP(sizeof (*hdr), getpagesize()));
}

static void
setup_data(void)
{
	int size, offset;
	ztest_shared_hdr_t *hdr;
	uint8_t *buf;

	hdr = (void *)mmap(0, P2ROUNDUP(sizeof (*hdr), getpagesize()),
	    PROT_READ, MAP_SHARED, ztest_fd_data, 0);
	ASSERT3P(hdr, !=, MAP_FAILED);

	size = shared_data_size(hdr);

	(void) munmap((caddr_t)hdr, P2ROUNDUP(sizeof (*hdr), getpagesize()));
	hdr = ztest_shared_hdr = (void *)mmap(0, P2ROUNDUP(size, getpagesize()),
	    PROT_READ | PROT_WRITE, MAP_SHARED, ztest_fd_data, 0);
	ASSERT3P(hdr, !=, MAP_FAILED);
	buf = (uint8_t *)hdr;

	offset = hdr->zh_hdr_size;
	ztest_shared_opts = (void *)&buf[offset];
	offset += hdr->zh_opts_size;
	ztest_shared = (void *)&buf[offset];
	offset += hdr->zh_size;
	ztest_shared_callstate = (void *)&buf[offset];
	offset += hdr->zh_stats_size * hdr->zh_stats_count;
	ztest_shared_ds = (void *)&buf[offset];
	offset += hdr->zh_ds_size * hdr->zh_ds_count;
	ztest_scratch_state = (void *)&buf[offset];
	offset += hdr->zh_scratch_state_size;
	ztest_prng_state = (void *)&buf[offset];
}

static boolean_t
exec_child(char *cmd, char *libpath, boolean_t ignorekill, int *statusp)
{
	pid_t pid;
	int status;
	char *cmdbuf = NULL;

	pid = fork();

	if (cmd == NULL) {
		cmdbuf = kmem_alloc(MAXPATHLEN, KM_SLEEP);
		(void) strlcpy(cmdbuf, getexecname(), MAXPATHLEN);
		cmd = cmdbuf;
	}

	if (pid == -1)
		fatal(B_TRUE, "fork failed");

	if (pid == 0) {	/* child */
		char fd_data_str[12];

		VERIFY3S(11, >=,
		    snprintf(fd_data_str, 12, "%d", ztest_fd_data));
		VERIFY0(setenv("ZTEST_FD_DATA", fd_data_str, 1));

		if (libpath != NULL) {
			const char *curlp = getenv("LD_LIBRARY_PATH");
			if (curlp == NULL)
				VERIFY0(setenv("LD_LIBRARY_PATH", libpath, 1));
			else {
				char *newlp = NULL;
				VERIFY3S(-1, !=,
				    asprintf(&newlp, "%s:%s", libpath, curlp));
				VERIFY0(setenv("LD_LIBRARY_PATH", newlp, 1));
				free(newlp);
			}
		}
		(void) execl(cmd, cmd, (char *)NULL);
		ztest_dump_core = B_FALSE;
		fatal(B_TRUE, "exec failed: %s", cmd);
	}

	if (cmdbuf != NULL) {
		kmem_free(cmdbuf, MAXPATHLEN);
		cmd = NULL;
	}

	while (waitpid(pid, &status, 0) != pid)
		continue;
	if (statusp != NULL)
		*statusp = status;

	if (WIFEXITED(status)) {
		if (WEXITSTATUS(status) != 0) {
			(void) fprintf(stderr, "child exited with code %d\n",
			    WEXITSTATUS(status));
			exit(2);
		}
		return (B_FALSE);
	} else if (WIFSIGNALED(status)) {
		if (!ignorekill || WTERMSIG(status) != SIGKILL) {
			(void) fprintf(stderr, "child died with signal %d\n",
			    WTERMSIG(status));
			exit(3);
		}
		return (B_TRUE);
	} else {
		(void) fprintf(stderr, "something strange happened to child\n");
		exit(4);
	}
}

static void
ztest_run_init(void)
{
	int i;

	ztest_shared_t *zs = ztest_shared;

	/*
	 * Blow away any existing copy of zpool.cache
	 */
	(void) remove(spa_config_path);

	if (ztest_opts.zo_init == 0) {
		if (ztest_opts.zo_verbose >= 1)
			(void) printf("Importing pool %s\n",
			    ztest_opts.zo_pool);
		ztest_import(zs);
		return;
	}

	/*
	 * Create and initialize our storage pool.
	 */
	for (i = 1; i <= ztest_opts.zo_init; i++) {
		memset(zs, 0, sizeof (*zs));
		if (ztest_opts.zo_verbose >= 3 &&
		    ztest_opts.zo_init != 1) {
			(void) printf("ztest_init(), pass %d\n", i);
		}
		ztest_init(zs);
	}
}

int
main(int argc, char **argv)
{
	int kills = 0;
	int iters = 0;
	int older = 0;
	int newer = 0;
	ztest_shared_t *zs;
	ztest_info_t *zi;
	ztest_shared_callstate_t *zc;
	char timebuf[100];
	char numbuf[NN_NUMBUF_SZ];
	char *cmd;
	boolean_t hasalt;
	int f, err;
	char *fd_data_str = getenv("ZTEST_FD_DATA");
	struct sigaction action;

	(void) setvbuf(stdout, NULL, _IOLBF, 0);

	dprintf_setup(&argc, argv);
	zfs_deadman_synctime_ms = 300000;
	zfs_deadman_checktime_ms = 30000;
	/*
	 * As two-word space map entries may not come up often (especially
	 * if pool and vdev sizes are small) we want to force at least some
	 * of them so the feature get tested.
	 */
	zfs_force_some_double_word_sm_entries = B_TRUE;

	/*
	 * Verify that even extensively damaged split blocks with many
	 * segments can be reconstructed in a reasonable amount of time
	 * when reconstruction is known to be possible.
	 *
	 * Note: the lower this value is, the more damage we inflict, and
	 * the more time ztest spends in recovering that damage. We chose
	 * to induce damage 1/100th of the time so recovery is tested but
	 * not so frequently that ztest doesn't get to test other code paths.
	 */
	zfs_reconstruct_indirect_damage_fraction = 100;

	action.sa_handler = sig_handler;
	sigemptyset(&action.sa_mask);
	action.sa_flags = 0;

	if (sigaction(SIGSEGV, &action, NULL) < 0) {
		(void) fprintf(stderr, "ztest: cannot catch SIGSEGV: %s.\n",
		    strerror(errno));
		exit(EXIT_FAILURE);
	}

	if (sigaction(SIGABRT, &action, NULL) < 0) {
		(void) fprintf(stderr, "ztest: cannot catch SIGABRT: %s.\n",
		    strerror(errno));
		exit(EXIT_FAILURE);
	}

	libspl_init();

	/*
	 * Force random_get_bytes() to use /dev/urandom in order to prevent
	 * ztest from needlessly depleting the system entropy pool.
	 */
	random_force_pseudo(B_TRUE);

	if (!fd_data_str) {
		process_options(argc, argv);

		setup_data_fd();
		setup_hdr();
		setup_data();
		memcpy(ztest_shared_opts, &ztest_opts,
		    sizeof (*ztest_shared_opts));
	} else {
		ztest_fd_data = atoi(fd_data_str);
		setup_data();
		memcpy(&ztest_opts, ztest_shared_opts, sizeof (ztest_opts));
	}
	ASSERT3U(ztest_opts.zo_datasets, ==, ztest_shared_hdr->zh_ds_count);

	err = ztest_set_global_vars();
	if (err != 0 && !fd_data_str) {
		/* error message done by ztest_set_global_vars */
		exit(EXIT_FAILURE);
	} else {
		/* children should not be spawned if setting gvars fails */
		VERIFY0(err);
	}

	/* Override location of zpool.cache */
	VERIFY3S(asprintf((char **)&spa_config_path, "%s/zpool.cache",
	    ztest_opts.zo_dir), !=, -1);

	ztest_ds = kmem_alloc(ztest_opts.zo_datasets * sizeof (ztest_ds_t),
	    KM_SLEEP);
	zs = ztest_shared;

	if (fd_data_str) {
		metaslab_force_ganging = ztest_opts.zo_metaslab_force_ganging;
		metaslab_df_alloc_threshold =
		    zs->zs_metaslab_df_alloc_threshold;

		/*
		 * Under -M the pool runs with multihost enabled for the whole
		 * run.  Suppress the MMP write-failure suspension: ztest sets
		 * failmode to panic whenever it can tolerate faults, so a
		 * stalled MMP write would panic the run rather than suspend
		 * the pool, and ztest_fault_inject() makes such stalls an
		 * expected event.  This has to happen here rather than in
		 * process_options(), which only the parent runs.
		 *
		 * Shorten the MMP interval as well.  Every pass imports the
		 * pool, and each import watches the uberblock for
		 * zfs_multihost_import_intervals * (interval + mmp_delay).
		 * At the default one second interval that check can outlast
		 * the pass itself.
		 */
		if (ztest_opts.zo_mmp_test) {
			zfs_multihost_fail_intervals = 0;
			zfs_multihost_interval = MMP_MIN_INTERVAL;
		}
		vdev_anyraid_min_tile_size = MIN(vdev_anyraid_min_tile_size,
		    ztest_opts.zo_vdev_size / 8);

		if (zs->zs_do_init)
			ztest_run_init();
		else
			ztest_run(zs);
		exit(0);
	}

	hasalt = (strlen(ztest_opts.zo_alt_ztest) != 0);

	if (ztest_opts.zo_verbose >= 1) {
		(void) printf("%"PRIu64" vdevs, %d datasets, %d threads, "
		    "%d %s disks, parity %d, %"PRIu64" seconds...\n\n",
		    ztest_opts.zo_vdevs,
		    ztest_opts.zo_datasets,
		    ztest_opts.zo_threads,
		    ztest_opts.zo_raid_children,
		    ztest_opts.zo_raid_type,
		    ztest_opts.zo_raid_parity,
		    ztest_opts.zo_time);
	}

	cmd = kmem_alloc(MAXNAMELEN, KM_SLEEP);
	(void) strlcpy(cmd, getexecname(), MAXNAMELEN);

	zs->zs_do_init = B_TRUE;
	if (strlen(ztest_opts.zo_alt_ztest) != 0) {
		if (ztest_opts.zo_verbose >= 1) {
			(void) printf("Executing older ztest for "
			    "initialization: %s\n", ztest_opts.zo_alt_ztest);
		}
		VERIFY(!exec_child(ztest_opts.zo_alt_ztest,
		    ztest_opts.zo_alt_libpath, B_FALSE, NULL));
	} else {
		VERIFY(!exec_child(NULL, NULL, B_FALSE, NULL));
	}
	zs->zs_do_init = B_FALSE;

	zs->zs_proc_start = gethrtime();
	zs->zs_proc_stop = zs->zs_proc_start + ztest_opts.zo_time * NANOSEC;

	for (f = 0; f < ZTEST_FUNCS; f++) {
		zi = &ztest_info[f];
		zc = ZTEST_GET_SHARED_CALLSTATE(f);
		if (zs->zs_proc_start + zi->zi_interval[0] > zs->zs_proc_stop)
			zc->zc_next = UINT64_MAX;
		else
			zc->zc_next = zs->zs_proc_start +
			    ztest_random(2 * zi->zi_interval[0] + 1);
	}

	/*
	 * Run the tests in a loop.  These tests include fault injection
	 * to verify that self-healing data works, and forced crashes
	 * to verify that we never lose on-disk consistency.
	 */
	while (gethrtime() < zs->zs_proc_stop ||
	    (ztest_opts.zo_pe_test != ZTEST_PE_NONE &&
	    ztest_shared_opts->zo_pe_test != ZTEST_PE_CHECKED)) {
		int status;
		boolean_t killed;

		/*
		 * Initialize the workload counters for each function.
		 */
		for (f = 0; f < ZTEST_FUNCS; f++) {
			zc = ZTEST_GET_SHARED_CALLSTATE(f);
			zc->zc_count = 0;
			zc->zc_time = 0;
		}

		/* Set the allocation switch size */
		zs->zs_metaslab_df_alloc_threshold =
		    ztest_random(zs->zs_metaslab_sz / 4) + 1;

		if (!hasalt || ztest_random(2) == 0) {
			if (hasalt && ztest_opts.zo_verbose >= 1) {
				(void) printf("Executing newer ztest: %s\n",
				    cmd);
			}
			newer++;
			killed = exec_child(cmd, NULL, B_TRUE, &status);
		} else {
			if (hasalt && ztest_opts.zo_verbose >= 1) {
				(void) printf("Executing older ztest: %s\n",
				    ztest_opts.zo_alt_ztest);
			}
			older++;
			killed = exec_child(ztest_opts.zo_alt_ztest,
			    ztest_opts.zo_alt_libpath, B_TRUE, &status);
		}

		if (killed)
			kills++;
		iters++;

		if (ztest_opts.zo_verbose >= 1) {
			hrtime_t now = gethrtime();

			now = MIN(now, zs->zs_proc_stop);
			print_time(zs->zs_proc_stop - now, timebuf);
			nicenum(zs->zs_space, numbuf, sizeof (numbuf));

			(void) printf("Pass %3d, %8s, %3"PRIu64" ENOSPC, "
			    "%4.1f%% of %5s used, %3.0f%% done, %8s to go\n",
			    iters,
			    WIFEXITED(status) ? "Complete" : "SIGKILL",
			    zs->zs_enospc_count,
			    100.0 * zs->zs_alloc / zs->zs_space,
			    numbuf,
			    100.0 * (now - zs->zs_proc_start) /
			    (ztest_opts.zo_time * NANOSEC), timebuf);
		}

		if (ztest_opts.zo_verbose >= 2) {
			(void) printf("\nWorkload summary:\n\n");
			(void) printf("%7s %9s   %s\n",
			    "Calls", "Time", "Function");
			(void) printf("%7s %9s   %s\n",
			    "-----", "----", "--------");
			for (f = 0; f < ZTEST_FUNCS; f++) {
				zi = &ztest_info[f];
				zc = ZTEST_GET_SHARED_CALLSTATE(f);
				print_time(zc->zc_time, timebuf);
				(void) printf("%7"PRIu64" %9s   %s\n",
				    zc->zc_count, timebuf,
				    zi->zi_funcname);
			}
			(void) printf("\n");
		}

		if (!ztest_opts.zo_mmp_test)
			ztest_run_zdb(zs->zs_guid);
		if (ztest_shared_opts->zo_raidz_expand_test ==
		    RAIDZ_EXPAND_CHECKED)
			break; /* raidz expand test complete */
		if (ztest_shared_opts->zo_raidz_epochs_test ==
		    RAIDZ_EPOCHS_DONE)
			break; /* raidz parity-epoch test complete */
		if (ztest_shared_opts->zo_pe_test == ZTEST_PE_CHECKED)
			break; /* raidz parity-epoch test complete */
	}

	if (ztest_opts.zo_verbose >= 1) {
		if (hasalt) {
			(void) printf("%d runs of older ztest: %s\n", older,
			    ztest_opts.zo_alt_ztest);
			(void) printf("%d runs of newer ztest: %s\n", newer,
			    cmd);
		}
		(void) printf("%d killed, %d completed, %.0f%% kill rate\n",
		    kills, iters - kills, (100.0 * kills) / MAX(1, iters));
	}

	kmem_free(cmd, MAXNAMELEN);

	return (0);
}
