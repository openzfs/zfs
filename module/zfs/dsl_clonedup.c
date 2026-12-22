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
 * Copyright (c) 2026, Patrick Domack. All rights reserved.
 */

/*
 * Offline deduplication through block cloning ("zpool clonedup").
 *
 * A run has three phases, after an optional counting pass that tells
 * the index which keys appear only once.  The first two are dsl_scan
 * walks in syncing context: phase one indexes the L0 data blocks born
 * since the last completed run, phase two walks the rest of the pool
 * and looks each older block up in that index.  Neither phase reads
 * data.  Phase three runs in an open-context zthr and, for every
 * group of blocks with equal checksum and properties, byte-verifies
 * and redirects the duplicates onto one surviving block with
 * dmu_brt_clone().  The progress struct survives a run, and so does
 * the clonedup table of known duplicates, see dsl_clonedup_table.c.
 *
 * The index is an AVL tree of dsl_clonedup_entry_t, about a hundred
 * bytes per new block.  It is capped by zfs_clonedup_scan_mem_max, or
 * by the same limit a scrub gives its own queues.  The cap also
 * covers the counting filter and the sources the apply adds later.
 * When an insert or a match would take the index past it, the run
 * splits the checksum space in two, drops the entries outside the
 * half it is working, and handles the other halves in later passes.
 */

#include <sys/dsl_clonedup.h>
#include <sys/dsl_clonedup_hint.h>
#include <sys/dsl_clonedup_table.h>
#include <sys/dsl_pool.h>
#include <sys/dsl_scan.h>
#include <sys/dsl_dataset.h>
#include <sys/dmu_tx.h>
#include <sys/dnode.h>
#include <sys/zap.h>
#include <sys/zvol.h>
#include <sys/spa.h>
#include <sys/spa_impl.h>
#include <sys/vdev_impl.h>
#include <sys/zio_checksum.h>
#include <sys/blkptr.h>
#include <sys/brt.h>
#include <sys/brt_impl.h>
#include <sys/arc.h>
#include <sys/zio.h>
#include <sys/txg.h>
#include <sys/vdev.h>
#include <sys/metaslab.h>
#include <sys/dsl_prop.h>
#include <sys/dsl_dir.h>
#include <sys/dmu_objset.h>
#include <sys/dmu_traverse.h>
#include <cityhash.h>

/*
 * Bytes the index may use.  0 derives the cap the way a scrub
 * sizes its queues, with a 64 MiB floor; an explicit value is used
 * as given.
 */
static uint64_t zfs_clonedup_scan_mem_max = 0;

/*
 * Counting pre-pass on a run with no match walk: 0 off, 1 on, 2
 * decide from the previous run, see dsl_clonedup_filter_wanted().
 */
static uint_t zfs_clonedup_index_filter = 2;

/* Filter slots as a power of two; 0 derives from the block count. */
static uint_t zfs_clonedup_index_filter_shift = 0;

/* Slots per block the derived filter size aims for. */
#define	DCL_FILTER_SLOTS_PER_BLOCK	16
#define	DCL_FILTER_MIN_SHIFT		16
#define	DCL_FILTER_MAX_SHIFT		40

#define	DCL_MIN_MEM		(64ULL << 20)

static kmem_cache_t *dsl_clonedup_entry_cache;

/* The pause of dsl_clonedup_yield_idle(), which names its pool. */
typedef struct dsl_clonedup_idle {
	list_node_t	dci_node;
	char		dci_pool[ZFS_MAX_DATASET_NAME_LEN];
} dsl_clonedup_idle_t;

static kmutex_t dsl_clonedup_idle_lock;
static list_t dsl_clonedup_idle_list;

void
dsl_clonedup_global_init(void)
{
	dsl_clonedup_entry_cache = kmem_cache_create(
	    "dsl_clonedup_entry", sizeof (dsl_clonedup_entry_t), 0,
	    NULL, NULL, NULL, NULL, NULL, 0);
	mutex_init(&dsl_clonedup_idle_lock, NULL, MUTEX_DEFAULT,
	    NULL);
	list_create(&dsl_clonedup_idle_list,
	    sizeof (dsl_clonedup_idle_t),
	    offsetof(dsl_clonedup_idle_t, dci_node));
}

void
dsl_clonedup_global_fini(void)
{
	kmem_cache_destroy(dsl_clonedup_entry_cache);
	list_destroy(&dsl_clonedup_idle_list);
	mutex_destroy(&dsl_clonedup_idle_lock);
}

static int
dsl_clonedup_entry_compare(const void *a, const void *b)
{
	const dsl_clonedup_entry_t *x = a;
	const dsl_clonedup_entry_t *y = b;
	int c;

	if ((c = TREE_CMP(x->dce_key, y->dce_key)) != 0)
		return (c);
	if ((c = TREE_CMP(x->dce_prop, y->dce_prop)) != 0)
		return (c);
	c = TREE_CMP(DVA_GET_VDEV(&x->dce_dva),
	    DVA_GET_VDEV(&y->dce_dva));
	if (c != 0)
		return (c);
	c = TREE_CMP(DVA_GET_OFFSET(&x->dce_dva),
	    DVA_GET_OFFSET(&y->dce_dva));
	if (c != 0)
		return (c);
	if ((c = TREE_CMP(x->dce_birth, y->dce_birth)) != 0)
		return (c);
	if ((c = TREE_CMP(x->dce_objset, y->dce_objset)) != 0)
		return (c);
	if ((c = TREE_CMP(x->dce_object, y->dce_object)) != 0)
		return (c);
	return (TREE_CMP(x->dce_blkid, y->dce_blkid));
}

/*
 * Sort order of the apply tree.  The destination dataset leads so a
 * batch stays open across consecutive candidates, because
 * dsl_clonedup_batch_flush() costs a transaction and a previous-txg
 * wait on every dataset change.  The wrapper below orders each
 * dataset's entries by source.  A walk can index one locator twice,
 * and the second visit can find a new block there, so the block's
 * DVA and birth end the order and no two entries compare equal.
 */
static int
dsl_clonedup_apply_cmp(const void *a, const void *b, boolean_t bysrc)
{
	const dsl_clonedup_entry_t *x = a;
	const dsl_clonedup_entry_t *y = b;
	int c;

	if ((c = TREE_CMP(x->dce_objset, y->dce_objset)) != 0)
		return (c);
	if (bysrc) {
		/* a batch holds one source dataset as well */
		c = TREE_CMP(x->dce_src->dcs_objset,
		    y->dce_src->dcs_objset);
		if (c != 0)
			return (c);
		c = TREE_CMP(x->dce_src->dcs_object,
		    y->dce_src->dcs_object);
		if (c != 0)
			return (c);
		c = TREE_CMP(x->dce_src->dcs_blkid,
		    y->dce_src->dcs_blkid);
		if (c != 0)
			return (c);
	}
	if ((c = TREE_CMP(x->dce_object, y->dce_object)) != 0)
		return (c);
	if ((c = TREE_CMP(x->dce_blkid, y->dce_blkid)) != 0)
		return (c);
	c = TREE_CMP(DVA_GET_VDEV(&x->dce_dva),
	    DVA_GET_VDEV(&y->dce_dva));
	if (c != 0)
		return (c);
	c = TREE_CMP(DVA_GET_OFFSET(&x->dce_dva),
	    DVA_GET_OFFSET(&y->dce_dva));
	if (c != 0)
		return (c);
	return (TREE_CMP(x->dce_birth, y->dce_birth));
}

static int
dsl_clonedup_apply_compare_src(const void *a, const void *b)
{
	return (dsl_clonedup_apply_cmp(a, b, B_TRUE));
}

/*
 * An all-zero source to punch once the apply is done, see
 * dsl_clonedup_batch_punch_src().
 */
typedef struct dsl_clonedup_punch {
	avl_node_t	dcu_node;
	dsl_clonedup_loc_t dcu_loc;
	blkptr_t	dcu_bp;
} dsl_clonedup_punch_t;

static int
dsl_clonedup_punch_compare(const void *a, const void *b)
{
	const dsl_clonedup_loc_t *x =
	    &((const dsl_clonedup_punch_t *)a)->dcu_loc;
	const dsl_clonedup_loc_t *y =
	    &((const dsl_clonedup_punch_t *)b)->dcu_loc;
	int c;

	if ((c = TREE_CMP(x->l_objset, y->l_objset)) != 0)
		return (c);
	if ((c = TREE_CMP(x->l_object, y->l_object)) != 0)
		return (c);
	return (TREE_CMP(x->l_blkid, y->l_blkid));
}

/*
 * What the apply has learned about one group.  A group's destinations
 * lie far apart in the apply tree, so the apply keeps this record per
 * group, by key and prop.  dcg_counted says dclp_groups holds the
 * group.  dcg_lost is set once the apply has found the group's source
 * stale, and names the live copy that took its place.  A record and
 * its dcg_lost together take less than the apply entry whose apply
 * creates them, so they never hold more than the entries they
 * outlive held.  dcg_next is the group's best copy after its decided
 * source, which the order pass keeps when the group's copies in the
 * apply tree differ in class, ganging or a removed vdev, see
 * dsl_clonedup_group_keep_next().  The index cap leaves room for the
 * record and dcg_next, see dsl_clonedup_mem_need().
 */
typedef struct dsl_clonedup_lost {
	dva_t		dcx_dva;	/* the stale source */
	uint64_t	dcx_birth;
	dsl_clonedup_src_t dcx_src;	/* what replaced it */
} dsl_clonedup_lost_t;

typedef struct dsl_clonedup_gsrc {
	avl_node_t	dcg_node;
	uint64_t	dcg_key;
	uint64_t	dcg_prop;
	dsl_clonedup_lost_t *dcg_lost;	/* or NULL */
	dsl_clonedup_src_t *dcg_next;	/* or NULL */
	boolean_t	dcg_counted;
} dsl_clonedup_gsrc_t;

static int
dsl_clonedup_gsrc_compare(const void *a, const void *b)
{
	const dsl_clonedup_gsrc_t *x = a;
	const dsl_clonedup_gsrc_t *y = b;
	int c;

	if ((c = TREE_CMP(x->dcg_key, y->dcg_key)) != 0)
		return (c);
	return (TREE_CMP(x->dcg_prop, y->dcg_prop));
}

/*
 * Load the saved progress struct.  A missing entry is a pool that
 * never ran clonedup.  Any other problem is logged and treated the
 * same way, so a damaged entry can never keep a pool from importing.
 */
static void
dsl_clonedup_load_phys(dsl_pool_t *dp, dsl_clonedup_phys_t *phys)
{
	objset_t *mos = dp->dp_meta_objset;
	uint64_t intsize;
	uint64_t num;
	int err;

	memset(phys, 0, sizeof (*phys));
	err = zap_length(mos, DMU_POOL_DIRECTORY_OBJECT,
	    DMU_POOL_CLONEDUP_SCAN, &intsize, &num);
	if (err == ENOENT)
		return;
	if (err == 0 && (intsize != sizeof (uint64_t) ||
	    num != DSL_CLONEDUP_PHYS_NUMINTS))
		err = SET_ERROR(EINVAL);
	if (err == 0) {
		err = zap_lookup(mos, DMU_POOL_DIRECTORY_OBJECT,
		    DMU_POOL_CLONEDUP_SCAN, sizeof (uint64_t),
		    DSL_CLONEDUP_PHYS_NUMINTS, phys);
	}
	if (err != 0)
		goto bad;

	if (phys->dclp_version != DSL_CLONEDUP_PHYS_VERSION) {
		zfs_dbgmsg("clonedup: %s has phys version %llu, "
		    "ignoring saved state", spa_name(dp->dp_spa),
		    (u_longlong_t)phys->dclp_version);
		memset(phys, 0, sizeof (*phys));
		return;
	}
	if (phys->dclp_partition_shift > DCL_MAX_PARTITION_SHIFT ||
	    phys->dclp_partition >=
	    1ULL << phys->dclp_partition_shift ||
	    phys->dclp_phase > POOL_CLONEDUP_COUNT) {
		err = SET_ERROR(EINVAL);
		goto bad;
	}
	return;

bad:
	zfs_dbgmsg("clonedup: %s: cannot read saved state, error %d",
	    spa_name(dp->dp_spa), err);
	memset(phys, 0, sizeof (*phys));
}

static const char *const dsl_clonedup_kstat_names[DCK_NUM] = {
	"verify_reads", "verify_bytes", "verify_passes",
	"verify_recheck_stale", "verify_recheck_dirty",
	"verify_recheck_other", "verify_lock_waits", "sibling_waits",
	"clones",
	"punched",
	"yields", "yield_waits", "index_walks", "match_walks",
	"dst_mounted", "dst_zvol", "dst_owned", "batches",
	"key_collisions", "cksum_collisions",
	"mem_peak", "canceled_runs", "walk_resumes",
	"count_walks", "filter_dropped", "filter_bytes", "recv_runs",
	"table_walks", "table_loaded", "table_added", "table_dropped",
	"table_rehome_set", "table_rehome_moved", "table_spilled",
	"table_no_entry", "table_bytes", "table_sync_max_us",
	"table_damaged", "table_abandoned", "table_freed",
	"table_stuck", "table_lookups", "table_copies",
	"table_send_bytes", "table_recv_bytes", "table_appends",
	"table_append_lost", "table_append_run_lost", "table_merges",
	"table_folds", "table_rewrites", "table_bg_merges",
	"table_behind", "full_walks", "table_matches",
	"table_match_stale", "table_prunes_deferred", "spill_bytes",
	"spill_passes", "spill_stale", "table_takeovers",
	"table_takeovers_dropped", "table_churn",
	"send_hints", "send_hint_skips", "send_no_table",
	"recv_waits", "recv_hint_bad", "recv_hint_lost",
	"recv_entry_lost",
	"recv_hint_clones",
	"recv_table_clones", "recv_miss_none", "recv_miss_headonly",
	"recv_miss_dead", "recv_miss_rejected", "recv_miss_wait",
	"recv_miss_unresolved",
};

static int
dsl_clonedup_kstat_update(kstat_t *ksp, int rw)
{
	dsl_clonedup_t *dcl = ksp->ks_private;

	if (rw == KSTAT_WRITE)
		return (SET_ERROR(EACCES));
	for (int i = 0; i < DCK_NUM; i++) {
		dcl->dcl_kstat[i].value.ui64 =
		    wmsum_value(&dcl->dcl_wsums[i]);
	}
	return (0);
}

static void
dsl_clonedup_kstat_create(dsl_clonedup_t *dcl)
{
	char *name;
	kstat_t *ksp;

	for (int i = 0; i < DCK_NUM; i++) {
		wmsum_init(&dcl->dcl_wsums[i], 0);
		(void) strlcpy(dcl->dcl_kstat[i].name,
		    dsl_clonedup_kstat_names[i], KSTAT_STRLEN);
		dcl->dcl_kstat[i].data_type = KSTAT_DATA_UINT64;
	}
	name = kmem_asprintf("zfs/%s", spa_name(dcl->dcl_dp->dp_spa));
	ksp = kstat_create(name, 0, "clonedup", "misc",
	    KSTAT_TYPE_NAMED, DCK_NUM, KSTAT_FLAG_VIRTUAL);
	if (ksp != NULL) {
		ksp->ks_data = dcl->dcl_kstat;
		ksp->ks_private = dcl;
		ksp->ks_update = dsl_clonedup_kstat_update;
		kstat_install(ksp);
	}
	dcl->dcl_ksp = ksp;
	kmem_strfree(name);
}

static void
dsl_clonedup_kstat_destroy(dsl_clonedup_t *dcl)
{
	if (dcl->dcl_ksp != NULL)
		kstat_delete(dcl->dcl_ksp);
	dcl->dcl_ksp = NULL;
	for (int i = 0; i < DCK_NUM; i++)
		wmsum_fini(&dcl->dcl_wsums[i]);
}

/*
 * What a dry run has taken, so that it takes each thing once, as a
 * real run does.  A DCD_SRC entry is an all-zero source whose punch
 * the run has counted.  A DCD_DIR entry holds the growth that
 * snapshot-held redirects have brought a dsl_dir.  A real run's
 * growth reaches the disk, where its next quota check reads it.  A
 * dry run's stays here until the next run starts.
 */
#define	DCD_SRC		1	/* objset, object, blkid */
#define	DCD_DIR		2	/* dd_object */

/*
 * A record of S: a block the BRT shares, born in the run's window,
 * with its dsize, the BRT's count r and the clone pointers the walk
 * that sums n saw.  32 bytes.
 */
typedef struct dsl_clonedup_nsum {
	uint64_t	dns_vdev;
	uint64_t	dns_offset;
	uint64_t	dns_dsize;
	uint32_t	dns_refs;
	uint32_t	dns_seen;
} dsl_clonedup_nsum_t;

static int
dsl_clonedup_nsum_compare(const void *a, const void *b)
{
	const dsl_clonedup_nsum_t *x = a;
	const dsl_clonedup_nsum_t *y = b;
	int c = TREE_CMP(x->dns_vdev, y->dns_vdev);

	if (c != 0)
		return (c);
	return (TREE_CMP(x->dns_offset, y->dns_offset));
}

typedef struct dsl_clonedup_dry {
	avl_node_t	dcd_node;
	uint64_t	dcd_key[4];	/* kind, then ids */
	uint64_t	dcd_grow;	/* DCD_DIR: bytes booked */
} dsl_clonedup_dry_t;

static int
dsl_clonedup_dry_compare(const void *a, const void *b)
{
	const dsl_clonedup_dry_t *x = a;
	const dsl_clonedup_dry_t *y = b;
	int c = 0;

	for (int i = 0; i < 4 && c == 0; i++)
		c = TREE_CMP(x->dcd_key[i], y->dcd_key[i]);
	return (c);
}

static void
dsl_clonedup_dry_key(dsl_clonedup_dry_t *d, uint64_t kind, uint64_t a,
    uint64_t b, uint64_t c)
{
	d->dcd_key[0] = kind;
	d->dcd_key[1] = a;
	d->dcd_key[2] = b;
	d->dcd_key[3] = c;
}

static void
dsl_clonedup_dry_clear(dsl_clonedup_t *dcl)
{
	dsl_clonedup_dry_t *d;

	while ((d = avl_first(&dcl->dcl_dry)) != NULL) {
		avl_remove(&dcl->dcl_dry, d);
		kmem_free(d, sizeof (*d));
	}
}

/*
 * Growth that dsl_clonedup_quota_take() booked against one dsl_dir,
 * by txg.  A booking counts until its txg has synced, when the
 * dsl_dir's usage on disk holds it.
 */
typedef struct dsl_clonedup_qdir {
	avl_node_t	dqd_node;
	uint64_t	dqd_dir;	/* dd_object */
	uint64_t	dqd_txg[TXG_SIZE];
	uint64_t	dqd_grow[TXG_SIZE];
} dsl_clonedup_qdir_t;

static int
dsl_clonedup_qdir_compare(const void *a, const void *b)
{
	const dsl_clonedup_qdir_t *x = a;
	const dsl_clonedup_qdir_t *y = b;

	return (TREE_CMP(x->dqd_dir, y->dqd_dir));
}

/* Free the dsl_dirs that hold no booking from after synced. */
static void
dsl_clonedup_qdir_vacate(dsl_clonedup_t *dcl, uint64_t synced)
{
	dsl_clonedup_qdir_t *q;
	dsl_clonedup_qdir_t *next;

	for (q = avl_first(&dcl->dcl_qdirs); q != NULL; q = next) {
		boolean_t live = B_FALSE;

		next = AVL_NEXT(&dcl->dcl_qdirs, q);
		for (int i = 0; i < TXG_SIZE; i++) {
			if (q->dqd_txg[i] > synced &&
			    q->dqd_grow[i] != 0)
				live = B_TRUE;
		}
		if (!live) {
			avl_remove(&dcl->dcl_qdirs, q);
			kmem_free(q, sizeof (*q));
		}
	}
}

/*
 * The walk's answers from dsl_clonedup_unchanged(), one per dsl_dir,
 * for the txg in dcl_unch_txg.
 */
typedef struct dsl_clonedup_unch {
	avl_node_t	dcn_node;
	uint64_t	dcn_dir;	/* dsl_dir object */
	boolean_t	dcn_unchanged;
} dsl_clonedup_unch_t;

static int
dsl_clonedup_unch_compare(const void *a, const void *b)
{
	const dsl_clonedup_unch_t *x = a;
	const dsl_clonedup_unch_t *y = b;

	return (TREE_CMP(x->dcn_dir, y->dcn_dir));
}

static void
dsl_clonedup_unch_vacate(dsl_clonedup_t *dcl)
{
	dsl_clonedup_unch_t *u;
	void *cookie = NULL;

	while ((u = avl_destroy_nodes(&dcl->dcl_unch,
	    &cookie)) != NULL)
		kmem_free(u, sizeof (*u));
}

int
dsl_clonedup_init(dsl_pool_t *dp)
{
	dsl_clonedup_t *dcl;

	ASSERT0P(dp->dp_clonedup);
	dcl = kmem_zalloc(sizeof (*dcl), KM_SLEEP);
	dcl->dcl_dp = dp;
	mutex_init(&dcl->dcl_lock, NULL, MUTEX_DEFAULT, NULL);
	mutex_init(&dcl->dcl_yield_lock, NULL, MUTEX_DEFAULT, NULL);
	cv_init(&dcl->dcl_yield_cv, NULL, CV_DEFAULT, NULL);
	list_create(&dcl->dcl_wants, sizeof (dsl_clonedup_want_t),
	    offsetof(dsl_clonedup_want_t, dcy_node));
	cv_init(&dcl->dcl_apply_cv, NULL, CV_DEFAULT, NULL);
	mutex_init(&dcl->dcl_verify_lock, NULL, MUTEX_DEFAULT, NULL);
	cv_init(&dcl->dcl_verify_cv, NULL, CV_DEFAULT, NULL);
	avl_create(&dcl->dcl_dry, dsl_clonedup_dry_compare,
	    sizeof (dsl_clonedup_dry_t),
	    offsetof(dsl_clonedup_dry_t, dcd_node));
	avl_create(&dcl->dcl_qdirs, dsl_clonedup_qdir_compare,
	    sizeof (dsl_clonedup_qdir_t),
	    offsetof(dsl_clonedup_qdir_t, dqd_node));
	avl_create(&dcl->dcl_unch, dsl_clonedup_unch_compare,
	    sizeof (dsl_clonedup_unch_t),
	    offsetof(dsl_clonedup_unch_t, dcn_node));
	zfs_btree_create(&dcl->dcl_nsum, dsl_clonedup_nsum_compare,
	    NULL, sizeof (dsl_clonedup_nsum_t));
	dsl_clonedup_load_phys(dp, &dcl->dcl_phys);
	dcl->dcl_phys_written = dcl->dcl_phys;
	dsl_clonedup_kstat_create(dcl);
	dsl_clonedup_table_init(dcl);
	dp->dp_clonedup = dcl;
	return (0);
}

static void dsl_clonedup_index_destroy(dsl_clonedup_t *dcl);
static void dsl_clonedup_filter_destroy(dsl_clonedup_t *dcl);

void
dsl_clonedup_fini(dsl_pool_t *dp)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	dsl_clonedup_want_t *wt;

	if (dcl == NULL)
		return;
	dp->dp_clonedup = NULL;
	dsl_clonedup_table_fini(dcl);
	dsl_clonedup_index_destroy(dcl);
	mutex_enter(&dcl->dcl_lock);
	dsl_clonedup_filter_destroy(dcl);
	mutex_exit(&dcl->dcl_lock);
	dsl_clonedup_dry_clear(dcl);
	avl_destroy(&dcl->dcl_dry);
	dsl_clonedup_qdir_vacate(dcl, UINT64_MAX);
	avl_destroy(&dcl->dcl_qdirs);
	dsl_clonedup_unch_vacate(dcl);
	avl_destroy(&dcl->dcl_unch);
	zfs_btree_clear(&dcl->dcl_nsum);
	zfs_btree_destroy(&dcl->dcl_nsum);
	dsl_clonedup_kstat_destroy(dcl);
	cv_destroy(&dcl->dcl_verify_cv);
	mutex_destroy(&dcl->dcl_verify_lock);
	cv_destroy(&dcl->dcl_apply_cv);
	while ((wt = list_remove_head(&dcl->dcl_wants)) != NULL)
		kmem_free(wt, sizeof (*wt));
	list_destroy(&dcl->dcl_wants);
	cv_destroy(&dcl->dcl_yield_cv);
	mutex_destroy(&dcl->dcl_yield_lock);
	mutex_destroy(&dcl->dcl_lock);
	kmem_free(dcl, sizeof (*dcl));
}

uint64_t
dsl_clonedup_last_txg(dsl_pool_t *dp)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;

	if (dcl == NULL)
		return (0);
	return (dcl->dcl_phys.dclp_last_txg);
}

/* A scan sync goes on with a walk where an earlier one stopped. */
void
dsl_clonedup_walk_resumed(dsl_pool_t *dp)
{
	DCL_BUMP(dp->dp_clonedup, DCK_WALK_RESUMES, 1);
}

/*
 * Whether a clonedup walk waits: a cut is pending, or its spill has
 * no room until the zthr writes a half.  dsl_scan.c suspends the
 * walk and visits nothing while this holds.
 */
boolean_t
dsl_clonedup_walk_hold(dsl_clonedup_t *dcl)
{
	return (dcl->dcl_cut || dsl_clonedup_table_spill_hold(dcl));
}

/*
 * Whether the walk ends where it stopped, for the run to count, see
 * dsl_clonedup_cuts().  The scan callback takes no block meanwhile.
 */
boolean_t
dsl_clonedup_walk_cut(dsl_clonedup_t *dcl)
{
	return (dcl != NULL && dcl->dcl_cut);
}

/*
 * A run's walk starts at min_txg.  full_walks counts each one that
 * starts at txg 0, whatever it serves.
 */
void
dsl_clonedup_walk_begins(dsl_clonedup_t *dcl, uint64_t min_txg)
{
	if (min_txg == 0)
		DCL_BUMP(dcl, DCK_FULL_WALKS, 1);
}

/*
 * What zpool status tells of the run's walk: the spill walk serves
 * every partition, and a prune in a fill fills scope all.  dcl_lock
 * is held.
 */
uint64_t
dsl_clonedup_walk_stat(dsl_clonedup_t *dcl)
{
	uint64_t f = 0;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_spill_walk)
		f |= POOL_CLONEDUP_WALK_EVERY;
	if (dsl_clonedup_table_filling(dcl))
		f |= POOL_CLONEDUP_WALK_FILL;
	return (f);
}

/*
 * A restart after an export or a crash begins the current partition
 * again and keeps nothing finer than these fields, so nothing finer
 * is worth a write.  The counters reach the disk with the state
 * change that ends the run.
 */
static boolean_t
dsl_clonedup_phys_moved(const dsl_clonedup_phys_t *a,
    const dsl_clonedup_phys_t *b)
{
	return (a->dclp_state != b->dclp_state ||
	    a->dclp_flags != b->dclp_flags ||
	    a->dclp_phase != b->dclp_phase ||
	    a->dclp_partition_shift != b->dclp_partition_shift ||
	    a->dclp_partition != b->dclp_partition ||
	    a->dclp_min_txg != b->dclp_min_txg ||
	    a->dclp_max_txg != b->dclp_max_txg ||
	    a->dclp_last_txg != b->dclp_last_txg ||
	    a->dclp_alloc != b->dclp_alloc ||
	    a->dclp_tflags != b->dclp_tflags);
}

void
dsl_clonedup_sync_state(dsl_clonedup_t *dcl, dmu_tx_t *tx)
{
	dsl_pool_t *dp = dcl->dcl_dp;
	dsl_clonedup_phys_t *phys;
	boolean_t moved;

	if (dcl->dcl_recv_os != NULL)
		return;
	ASSERT(dmu_tx_is_syncing(tx));
	/* most txgs of a run move nothing worth a write */
	mutex_enter(&dcl->dcl_lock);
	moved = !(dcl->dcl_phys.dclp_flags & DSF_CLONEDUP_DRYRUN) &&
	    dsl_clonedup_phys_moved(&dcl->dcl_phys,
	    &dcl->dcl_phys_written);
	mutex_exit(&dcl->dcl_lock);
	if (!moved)
		return;
	phys = kmem_alloc(sizeof (*phys), KM_SLEEP);
	mutex_enter(&dcl->dcl_lock);
	dcl->dcl_phys.dclp_version = DSL_CLONEDUP_PHYS_VERSION;
	*phys = dcl->dcl_phys;
	mutex_exit(&dcl->dcl_lock);
	dcl->dcl_phys_written = *phys;
	/*
	 * A restart begins its partition at INDEX whatever the record
	 * says, so the disk says INDEX from LOAD on, and
	 * dsl_clonedup_load_phys() takes any later phase for a
	 * damaged record.
	 */
	if (phys->dclp_phase >= POOL_CLONEDUP_LOAD)
		phys->dclp_phase = POOL_CLONEDUP_INDEX;
	VERIFY0(zap_update(dp->dp_meta_objset,
	    DMU_POOL_DIRECTORY_OBJECT, DMU_POOL_CLONEDUP_SCAN,
	    sizeof (uint64_t), DSL_CLONEDUP_PHYS_NUMINTS,
	    phys, tx));
	kmem_free(phys, sizeof (*phys));
}

/*
 * Index memory management.
 */
uint64_t
dsl_clonedup_mem_max(dsl_clonedup_t *dcl)
{
	uint64_t max = zfs_clonedup_scan_mem_max;

	if (max == 0) {
		max = dsl_scan_mem_lim(dcl->dcl_dp->dp_spa);
		max = MAX(max, DCL_MIN_MEM);
	}
	return (max);
}

/*
 * The counting filter.  Two bits a slot, four slots a byte.
 */
static uint64_t
dsl_clonedup_filter_slot(dsl_clonedup_filter_t *f, uint64_t key)
{
	return (key & (f->dcf_slots - 1));
}

static uint_t
dsl_clonedup_filter_get(dsl_clonedup_filter_t *f, uint64_t key)
{
	uint64_t slot = dsl_clonedup_filter_slot(f, key);
	uint_t shift = (slot & 3) * 2;

	return ((f->dcf_bits[slot >> 2] >> shift) & 3);
}

/*
 * Count one sighting of a key, saturating at two.  dcf_once and
 * dcf_extra together give the number of entries phase one will store.
 */
static void
dsl_clonedup_filter_bump(dsl_clonedup_filter_t *f, uint64_t key)
{
	uint64_t slot = dsl_clonedup_filter_slot(f, key);
	uint_t shift = (slot & 3) * 2;
	uint8_t *b = &f->dcf_bits[slot >> 2];
	uint_t v = (*b >> shift) & 3;

	f->dcf_seen++;
	if (v >= 2) {
		f->dcf_extra++;
		return;
	}
	if (v == 1)
		f->dcf_once++;
	*b = (*b & ~(3 << shift)) | ((v + 1) << shift);
}

static boolean_t
dsl_clonedup_filter_repeats(dsl_clonedup_filter_t *f, uint64_t key)
{
	return (dsl_clonedup_filter_get(f, key) >= 2);
}

static uint64_t
dsl_clonedup_filter_entries(dsl_clonedup_filter_t *f)
{
	return (2 * f->dcf_once + f->dcf_extra);
}

/*
 * Assumed block size for the filter's block estimate when no previous
 * run measured the count.  It is small so the estimate errs high: an
 * undersized filter shares its slots among more keys and declines
 * less.
 */
#define	DCL_FILTER_EST_BLKSZ	(32ULL << 10)

/*
 * Blocks a run over the whole pool may count.  A run with a window
 * gets 0, since the space allocated says nothing about how much of
 * it the window holds.
 */
uint64_t
dsl_clonedup_blocks_estimate(dsl_clonedup_t *dcl, uint64_t min_txg)
{
	spa_t *spa = dcl->dcl_dp->dp_spa;
	uint64_t alloc;

	if (min_txg != 0)
		return (0);
	alloc = metaslab_class_get_alloc(spa_normal_class(spa));
	alloc += metaslab_class_get_alloc(spa_special_class(spa));
	alloc += metaslab_class_get_alloc(spa_dedup_class(spa));
	return (alloc / DCL_FILTER_EST_BLKSZ);
}

/*
 * Bytes of a filter for nblocks keys.  The filter may take half of
 * what the run may use, so this halves it until it fits there, and
 * the index gets the rest.  0 when even the smallest filter does not
 * fit.
 */
static uint64_t
dsl_clonedup_filter_bytes(dsl_clonedup_t *dcl, uint64_t nblocks)
{
	uint_t shift = zfs_clonedup_index_filter_shift;
	uint64_t room = dsl_clonedup_mem_max(dcl) / 2;
	uint64_t want;
	uint64_t bytes;

	if (shift == 0) {
		want = nblocks * DCL_FILTER_SLOTS_PER_BLOCK;
		for (shift = DCL_FILTER_MIN_SHIFT;
		    shift < DCL_FILTER_MAX_SHIFT; shift++) {
			if ((1ULL << shift) >= want)
				break;
		}
	}
	shift = MIN(MAX(shift, DCL_FILTER_MIN_SHIFT),
	    DCL_FILTER_MAX_SHIFT);
	bytes = (1ULL << shift) / 4;
	while (shift > DCL_FILTER_MIN_SHIFT && bytes > room) {
		shift--;
		bytes = (1ULL << shift) / 4;
	}
	return (bytes > room ? 0 : bytes);
}

/* A filter of bytes, or NULL when the memory is not there. */
static dsl_clonedup_filter_t *
dsl_clonedup_filter_alloc(dsl_clonedup_t *dcl, uint64_t bytes)
{
	dsl_clonedup_filter_t *f;

	/*
	 * KM_NOSLEEP: this is one allocation of up to half the run's
	 * budget, and the filter is optional.  A run without one is
	 * correct and only indexes more.
	 */
	f = kmem_zalloc(sizeof (*f), KM_SLEEP);
	f->dcf_bits = vmem_zalloc(bytes, KM_NOSLEEP);
	if (f->dcf_bits == NULL) {
		kmem_free(f, sizeof (*f));
		zfs_dbgmsg("clonedup: %s: no %llu bytes for the "
		    "counting filter, running without one",
		    spa_name(dcl->dcl_dp->dp_spa),
		    (u_longlong_t)bytes);
		return (NULL);
	}
	f->dcf_slots = bytes * 4;
	f->dcf_bytes = bytes;
	return (f);
}

/*
 * Size the filter for nblocks keys, or for an estimate when there is
 * no count.  Only when the smallest filter does not fit does the run
 * go without one.
 */
static dsl_clonedup_filter_t *
dsl_clonedup_filter_create(dsl_clonedup_t *dcl, uint64_t nblocks,
    uint64_t min_txg)
{
	uint64_t bytes;

	if (nblocks == 0)
		nblocks = dsl_clonedup_blocks_estimate(dcl, min_txg);
	bytes = dsl_clonedup_filter_bytes(dcl, nblocks);
	if (bytes == 0)
		return (NULL);
	return (dsl_clonedup_filter_alloc(dcl, bytes));
}

/*
 * The counting filter of a default run that keeps the table, made by
 * the zthr's LOAD work in open context: the most slots, 2^16 at
 * least, whose bytes fit a quarter of the cap.  The dups key filter
 * may take another quarter, and the spill walk's buffers need an
 * eighth beside both.  NULL when the allocation fails.
 */
dsl_clonedup_filter_t *
dsl_clonedup_count_filter(dsl_clonedup_t *dcl)
{
	uint64_t room = dsl_clonedup_mem_max(dcl) / 4;
	uint_t shift = DCL_FILTER_MIN_SHIFT;

	while (shift < DCL_FILTER_MAX_SHIFT &&
	    (1ULL << (shift + 1)) / 4 <= room)
		shift++;
	return (dsl_clonedup_filter_alloc(dcl, (1ULL << shift) / 4));
}

static void
dsl_clonedup_filter_destroy(dsl_clonedup_t *dcl)
{
	dsl_clonedup_filter_t *f = dcl->dcl_filter;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (f == NULL)
		return;
	vmem_free(f->dcf_bits, f->dcf_bytes);
	kmem_free(f, sizeof (*f));
	dcl->dcl_filter = NULL;
}

/*
 * What the index may use, the cap less the counting filter when
 * filter is set, what the table holds for the whole run and a
 * spill's unsynced writes, what sends and receives hold up to their
 * share, and in a table run what the table's readers and writers
 * take.  It never goes below an eighth of the cap.
 */
static uint64_t
dsl_clonedup_index_room(dsl_clonedup_t *dcl, boolean_t filter)
{
	uint64_t cap = dsl_clonedup_mem_max(dcl);
	uint64_t max = cap;

	if (filter && dcl->dcl_filter != NULL)
		max -= MIN(max, dcl->dcl_filter->dcf_bytes);
	if (dcl->dcl_tbl != NULL) {
		max -= MIN(max, dcl->dcl_tbl->dtb_tw.tw_mem_run);
		max -= MIN(max, dcl->dcl_tbl->dtb_tw.tw_mem_sfly);
		max -= MIN(max, dsl_clonedup_table_ext(dcl));
		max -= MIN(max, dsl_clonedup_table_reserve(dcl));
	}
	return (MAX(max, cap / 8));
}

static uint64_t
dsl_clonedup_index_max(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_index_room(dcl, B_TRUE));
}

static void
dsl_clonedup_index_create(dsl_clonedup_t *dcl)
{
	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	ASSERT(!dcl->dcl_index_active);
	avl_create(&dcl->dcl_index, dsl_clonedup_entry_compare,
	    sizeof (dsl_clonedup_entry_t),
	    offsetof(dsl_clonedup_entry_t, dce_node));
	avl_create(&dcl->dcl_apply, dsl_clonedup_apply_compare_src,
	    sizeof (dsl_clonedup_entry_t),
	    offsetof(dsl_clonedup_entry_t, dce_node));
	avl_create(&dcl->dcl_punch, dsl_clonedup_punch_compare,
	    sizeof (dsl_clonedup_punch_t),
	    offsetof(dsl_clonedup_punch_t, dcu_node));
	avl_create(&dcl->dcl_gsrc, dsl_clonedup_gsrc_compare,
	    sizeof (dsl_clonedup_gsrc_t),
	    offsetof(dsl_clonedup_gsrc_t, dcg_node));
	dcl->dcl_apply_ready = B_FALSE;
	dcl->dcl_take_birth = 0;
	dcl->dcl_kept_birth = 0;
	dcl->dcl_apply_shared = 0;
	/* status shows the last run's total during a receive */
	if (dcl->dcl_recv_os == NULL)
		dcl->dcl_apply_total = 0;
	dcl->dcl_nentries = 0;
	dcl->dcl_nsrc = 0;
	dcl->dcl_nrepeat = 0;
	dcl->dcl_nnext = 0;
	dcl->dcl_ngroups = 0;
	dcl->dcl_nmulti = 0;
	dcl->dcl_big_bytes = 0;
	/*
	 * What the table holds for the partition stays counted, and
	 * so do writes of the last one that have not synced yet and
	 * the run's open readers.
	 */
	dcl->dcl_mem_used = dcl->dcl_tbl != NULL ?
	    dcl->dcl_tbl->dtb_tw.tw_mem_part +
	    dsl_clonedup_table_fly(dcl) +
	    dsl_clonedup_table_rd(dcl) : 0;
	if (dcl->dcl_tbl != NULL) {
		dcl->dcl_tbl->dtb_ext_base =
		    dsl_clonedup_table_ext(dcl);
		dcl->dcl_tbl->dtb_look_base =
		    dcl->dcl_tbl->dtb_tw.tw_mem_look;
	}
	dcl->dcl_mem_max = dsl_clonedup_index_max(dcl);
	dcl->dcl_index_active = B_TRUE;
}

static void
dsl_clonedup_entry_free(dsl_clonedup_t *dcl, dsl_clonedup_entry_t *e)
{
	if (e->dce_src != NULL) {
		kmem_free(e->dce_src, sizeof (*e->dce_src));
		dcl->dcl_nsrc--;
		dcl->dcl_mem_used -= sizeof (dsl_clonedup_src_t);
	}
	if (e->dce_key == dcl->dcl_big_key)
		dcl->dcl_big_bytes = 0;
	kmem_cache_free(dsl_clonedup_entry_cache, e);
	dcl->dcl_nentries--;
	dcl->dcl_mem_used -= sizeof (*e);
}

static void
dsl_clonedup_index_destroy(dsl_clonedup_t *dcl)
{
	dsl_clonedup_entry_t *e;
	dsl_clonedup_punch_t *u;
	dsl_clonedup_gsrc_t *gs;
	void *cookie = NULL;

	if (!dcl->dcl_index_active)
		return;
	while ((e = avl_destroy_nodes(&dcl->dcl_index,
	    &cookie)) != NULL)
		dsl_clonedup_entry_free(dcl, e);
	avl_destroy(&dcl->dcl_index);
	cookie = NULL;
	while ((e = avl_destroy_nodes(&dcl->dcl_apply,
	    &cookie)) != NULL)
		dsl_clonedup_entry_free(dcl, e);
	avl_destroy(&dcl->dcl_apply);
	cookie = NULL;
	while ((u = avl_destroy_nodes(&dcl->dcl_punch,
	    &cookie)) != NULL) {
		dcl->dcl_mem_used -= sizeof (*u);
		kmem_free(u, sizeof (*u));
	}
	avl_destroy(&dcl->dcl_punch);
	cookie = NULL;
	while ((gs = avl_destroy_nodes(&dcl->dcl_gsrc,
	    &cookie)) != NULL) {
		if (gs->dcg_lost != NULL) {
			dcl->dcl_mem_used -= sizeof (*gs->dcg_lost);
			kmem_free(gs->dcg_lost,
			    sizeof (*gs->dcg_lost));
		}
		if (gs->dcg_next != NULL) {
			dcl->dcl_mem_used -= sizeof (*gs->dcg_next);
			kmem_free(gs->dcg_next,
			    sizeof (*gs->dcg_next));
		}
		dcl->dcl_mem_used -= sizeof (*gs);
		kmem_free(gs, sizeof (*gs));
	}
	avl_destroy(&dcl->dcl_gsrc);
	dcl->dcl_apply_ready = B_FALSE;
	ASSERT0(dcl->dcl_nentries);
	ASSERT0(dcl->dcl_nsrc);
	dcl->dcl_index_active = B_FALSE;
	atomic_inc_64(&dcl->dcl_gen);
}

static boolean_t
dsl_clonedup_same_group(const dsl_clonedup_entry_t *a,
    const dsl_clonedup_entry_t *b)
{
	return (a->dce_key == b->dce_key &&
	    a->dce_prop == b->dce_prop);
}

/*
 * Take an entry a receive's pass cloned from elsewhere out of the
 * index.  It never holds a source, since the pass has no match walk.
 */
void
dsl_clonedup_index_drop(dsl_clonedup_t *dcl, dsl_clonedup_entry_t *e)
{
	dsl_clonedup_entry_t *n;
	boolean_t repeat = B_FALSE;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	n = AVL_PREV(&dcl->dcl_index, e);
	if (n != NULL && dsl_clonedup_same_group(n, e))
		repeat = B_TRUE;
	n = AVL_NEXT(&dcl->dcl_index, e);
	if (n != NULL && dsl_clonedup_same_group(n, e))
		repeat = B_TRUE;
	if (repeat && dcl->dcl_nrepeat > 0)
		dcl->dcl_nrepeat--;
	avl_remove(&dcl->dcl_index, e);
	dsl_clonedup_entry_free(dcl, e);
}

/* Does an entry inserted at where join a group in the index? */
static boolean_t
dsl_clonedup_index_repeat(dsl_clonedup_t *dcl,
    const dsl_clonedup_entry_t *probe, avl_index_t where)
{
	dsl_clonedup_entry_t *n;

	n = avl_nearest(&dcl->dcl_index, where, AVL_BEFORE);
	if (n != NULL && dsl_clonedup_same_group(n, probe))
		return (B_TRUE);
	n = avl_nearest(&dcl->dcl_index, where, AVL_AFTER);
	return (n != NULL && dsl_clonedup_same_group(n, probe));
}

/* Does an entry inserted at where make a group of one into two? */
static boolean_t
dsl_clonedup_index_pairs(dsl_clonedup_t *dcl,
    const dsl_clonedup_entry_t *probe, avl_index_t where)
{
	dsl_clonedup_entry_t *b;
	dsl_clonedup_entry_t *a;
	dsl_clonedup_entry_t *n;
	boolean_t sb;
	boolean_t sa;

	b = avl_nearest(&dcl->dcl_index, where, AVL_BEFORE);
	a = avl_nearest(&dcl->dcl_index, where, AVL_AFTER);
	sb = b != NULL && dsl_clonedup_same_group(b, probe);
	sa = a != NULL && dsl_clonedup_same_group(a, probe);
	if (sb == sa)
		return (B_FALSE);
	n = sb ? AVL_PREV(&dcl->dcl_index, b) :
	    AVL_NEXT(&dcl->dcl_index, a);
	return (n == NULL || !dsl_clonedup_same_group(n, probe));
}

/* a group record and its dcg_next, see dsl_clonedup_gsrc_t */
#define	DCL_NEXT_BYTES \
	(sizeof (dsl_clonedup_gsrc_t) + sizeof (dsl_clonedup_src_t))
#define	DCL_NEXT_EXTRA \
	(DCL_NEXT_BYTES > sizeof (dsl_clonedup_entry_t) ? \
	DCL_NEXT_BYTES - sizeof (dsl_clonedup_entry_t) : 0)

/*
 * Bytes n index entries need by the end of the order pass, r of them
 * after the first of their group.  The pass gives each copy it moves
 * into the apply tree a source of its own, and frees a group's phase
 * two source and every copy it does not move.  So a group of k
 * entries grows by k - 1 sources at most.
 *
 * The pass also gives a record and dcg_next to a group whose copies
 * in the apply tree differ in kind, see
 * dsl_clonedup_group_keep_next().  Such a group moves two copies or
 * more.  Without a phase two source, its source is one of its own
 * entries, so it has three entries at least, and the pass frees the
 * source's entry.  That entry and DCL_NEXT_EXTRA for each repeat
 * cover the record, so the pass adds the record only once that entry
 * has left the index.  dsl_clonedup_mem_over() counts a whole record
 * for each group of two entries or more with a phase two source.
 */
static uint64_t
dsl_clonedup_mem_need(uint64_t n, uint64_t r)
{
	return (n * sizeof (dsl_clonedup_entry_t) +
	    r * (sizeof (dsl_clonedup_src_t) + DCL_NEXT_EXTRA));
}

static boolean_t dsl_clonedup_has_match_walk(uint64_t flags,
    uint64_t min_txg);

/*
 * Whether the run is a default run that keeps the table.  -f, -q and
 * the first fill match nothing older than their window.
 */
static boolean_t
dsl_clonedup_table_default(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_has_match_walk(dcl->dcl_phys.dclp_flags,
	    dcl->dcl_phys.dclp_min_txg) &&
	    dsl_clonedup_table_active(dcl));
}

/*
 * Whether the index reserves room for what each group may take
 * later: in a default run that keeps the table and does not seed,
 * under dups or under all while a fill is pending.
 */
static boolean_t
dsl_clonedup_reserves(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_default(dcl) &&
	    !dsl_clonedup_table_seeding(dcl) &&
	    dsl_clonedup_table_dups(dcl));
}

/*
 * Whether a split becomes the cut: in a run that reserves, at one
 * partition, before the run counted.  The walk then ends where it
 * is, and the run counts its keys and plans its partitions, see
 * dsl_clonedup_walk_done().  A LOOKUP ends the same way.  A dry run
 * never counts, and a run that counted splits in place.
 */
static boolean_t
dsl_clonedup_cuts(dsl_clonedup_t *dcl)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;

	return (dsl_clonedup_reserves(dcl) &&
	    p->dclp_partition_shift == 0 &&
	    !(p->dclp_flags & DSF_CLONEDUP_DRYRUN) &&
	    !(p->dclp_tflags & DCLP_TF_COUNTED));
}

/*
 * What the index may still take: the sources and group records the
 * order pass adds later, and the group the table records for each.
 * A run that reserves counts for each group the source LOOKUP or the
 * matching walk may attach, less the ones attached, and TABLE's
 * candidate, and for each group of two entries or more a whole
 * record.  The counts are of the groups measured: ngroups groups,
 * nrepeat entries after the first of their group, nmulti groups of
 * two entries or more, nsrc sources, and nnext groups of two entries
 * or more with a source.  dcl_lock is held.
 */
static uint64_t
dsl_clonedup_later_n(dsl_clonedup_t *dcl, uint64_t ngroups,
    uint64_t nrepeat, uint64_t nmulti, uint64_t nsrc, uint64_t nnext)
{
	uint64_t later = dsl_clonedup_mem_need(0, nrepeat);

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dsl_clonedup_reserves(dcl)) {
		later += (ngroups > nsrc ? ngroups - nsrc : 0) *
		    sizeof (dsl_clonedup_src_t) + ngroups *
		    sizeof (dsl_clonedup_tcand_t) + nmulti *
		    DCL_NEXT_BYTES;
	} else {
		later += nnext * DCL_NEXT_BYTES;
		if (dsl_clonedup_table_active(dcl))
			later += nrepeat *
			    sizeof (dsl_clonedup_tcand_t);
	}
	return (later);
}

/* What the index may still take for its groups.  dcl_lock is held. */
static uint64_t
dsl_clonedup_index_later(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_later_n(dcl, dcl->dcl_ngroups,
	    dcl->dcl_nrepeat, dcl->dcl_nmulti, dcl->dcl_nsrc,
	    dcl->dcl_nnext));
}

/*
 * The index's own bytes, which a split may free: its entries and
 * sources, what dsl_clonedup_index_later() counts for them, and the
 * partition's places.  dcl_lock is held.
 */
static uint64_t
dsl_clonedup_index_own(dsl_clonedup_t *dcl)
{
	uint64_t own = dsl_clonedup_index_later(dcl);

	own += dcl->dcl_nentries * sizeof (dsl_clonedup_entry_t) +
	    dcl->dcl_nsrc * sizeof (dsl_clonedup_src_t);
	if (dcl->dcl_tbl != NULL)
		own += dcl->dcl_tbl->dtb_tw.tw_mem_part;
	return (own);
}

/*
 * The bytes of the largest group of the partition the index has
 * measured: every entry of one key, with its sources and what
 * dsl_clonedup_index_later() counts for them.  No split parts a key's
 * entries.  Unless key's group is the largest already, a walk of the
 * index measures it, and it becomes the largest when it is larger.
 * dsl_clonedup_big_grow() adds to the largest as it grows, and the
 * largest is dropped once an entry of its key leaves the index.
 * dcl_lock is held.
 */
static uint64_t
dsl_clonedup_big_group(dsl_clonedup_t *dcl, uint64_t key)
{
	dsl_clonedup_entry_t probe;
	dsl_clonedup_entry_t *last = NULL;
	dsl_clonedup_entry_t *e;
	dsl_clonedup_entry_t *n;
	avl_index_t where;
	uint64_t nent = 0;
	uint64_t ngroups = 0;
	uint64_t nmulti = 0;
	uint64_t nsrc = 0;
	uint64_t nnext = 0;
	uint64_t glen = 0;
	uint64_t bytes;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_big_bytes != 0 && dcl->dcl_big_key == key)
		return (dcl->dcl_big_bytes);
	memset(&probe, 0, sizeof (probe));
	probe.dce_key = key;
	e = avl_find(&dcl->dcl_index, &probe, &where);
	if (e == NULL)
		e = avl_nearest(&dcl->dcl_index, where, AVL_AFTER);
	for (; e != NULL && e->dce_key == key; e = n) {
		boolean_t same = last != NULL &&
		    dsl_clonedup_same_group(last, e);

		n = AVL_NEXT(&dcl->dcl_index, e);
		nent++;
		if (!same) {
			ngroups++;
			glen = 1;
		} else if (++glen == 2) {
			nmulti++;
		}
		if (e->dce_src != NULL && n != NULL &&
		    dsl_clonedup_same_group(e, n))
			nnext++;
		if (e->dce_src != NULL)
			nsrc++;
		last = e;
	}
	bytes = nent * sizeof (dsl_clonedup_entry_t) +
	    nsrc * sizeof (dsl_clonedup_src_t) +
	    dsl_clonedup_later_n(dcl, ngroups, nent - ngroups, nmulti,
	    nsrc, nnext);
	if (bytes > dcl->dcl_big_bytes) {
		dcl->dcl_big_key = key;
		dcl->dcl_big_bytes = bytes;
	}
	return (dcl->dcl_big_bytes);
}

/*
 * The largest group grew by an entry or a source.  Add what the
 * index's own bytes grew by from own, what they were before.
 * dcl_lock is held.
 */
static void
dsl_clonedup_big_grow(dsl_clonedup_t *dcl, uint64_t own)
{
	uint64_t now = dsl_clonedup_index_own(dcl);

	if (now > own)
		dcl->dcl_big_bytes += now - own;
}

/* Whether key's group is the largest one measured. */
static boolean_t
dsl_clonedup_is_big(const dsl_clonedup_t *dcl, uint64_t key)
{
	return (dcl->dcl_big_bytes != 0 && dcl->dcl_big_key == key);
}

/*
 * The index's measured use: dcl_mem_used, S, what the index may
 * still take, see dsl_clonedup_index_later(), and what sends and
 * receives, and the table's tw_mem_look, took since the cap was set.
 * The run's open readers, LOOKUP's readers of the spill among them,
 * and its unsynced writes count only past DCT_IO_RESERVE, which
 * dsl_clonedup_index_room() takes off the cap for them.  A spill's
 * unsynced writes come out of the spill's share and do not count
 * here, see dct_mem_sfly().  dcl_lock is held.
 */
static uint64_t
dsl_clonedup_mem_use(dsl_clonedup_t *dcl)
{
	uint64_t used = dcl->dcl_mem_used;
	uint64_t io;
	uint64_t ext;
	uint64_t look;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	io = dsl_clonedup_table_fly(dcl) + dsl_clonedup_table_rd(dcl);
	used -= MIN(used, MIN(io, dsl_clonedup_table_reserve(dcl)));
	ext = dsl_clonedup_table_ext(dcl);
	if (dcl->dcl_tbl != NULL && ext > dcl->dcl_tbl->dtb_ext_base)
		used += ext - dcl->dcl_tbl->dtb_ext_base;
	look = dcl->dcl_tbl != NULL ?
	    dcl->dcl_tbl->dtb_tw.tw_mem_look : 0;
	if (dcl->dcl_tbl != NULL &&
	    look > dcl->dcl_tbl->dtb_look_base)
		used += look - dcl->dcl_tbl->dtb_look_base;
	return (used + dcl->dcl_nsum_bytes +
	    dsl_clonedup_index_later(dcl));
}

/* Whether add more bytes would take the index past its cap. */
boolean_t
dsl_clonedup_mem_over(dsl_clonedup_t *dcl, uint64_t add)
{
	return (dsl_clonedup_mem_use(dcl) + add > dcl->dcl_mem_max);
}

/*
 * Raise DCK_MEM_PEAK to what the index, the filter and the table
 * hold now.
 */
void
dsl_clonedup_mem_note(dsl_clonedup_t *dcl)
{
	uint64_t now = dcl->dcl_mem_used + dcl->dcl_nsum_bytes;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_filter != NULL)
		now += dcl->dcl_filter->dcf_bytes;
	if (dcl->dcl_tbl != NULL)
		now += dcl->dcl_tbl->dtb_tw.tw_mem_run +
		    dcl->dcl_tbl->dtb_tw.tw_mem_sfly +
		    dcl->dcl_tbl->dtb_mem_ext;
	if (now > dcl->dcl_mem_peak) {
		DCL_BUMP(dcl, DCK_MEM_PEAK, now - dcl->dcl_mem_peak);
		dcl->dcl_mem_peak = now;
	}
}

/*
 * Double the partition count and drop every entry that falls outside
 * the half of the current partition being kept.  The other half is
 * revisited by a later pass of this run.
 */
void
dsl_clonedup_split(dsl_clonedup_t *dcl)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	dsl_clonedup_entry_t *e;
	dsl_clonedup_entry_t *next;
	dsl_clonedup_entry_t *last = NULL;
	uint64_t before = dcl->dcl_nentries;
	uint64_t glen = 0;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (p->dclp_partition_shift >= DCL_MAX_PARTITION_SHIFT)
		return;
	p->dclp_partition_shift++;
	p->dclp_partition <<= 1;
	dcl->dcl_nrepeat = 0;
	dcl->dcl_nnext = 0;
	dcl->dcl_ngroups = 0;
	dcl->dcl_nmulti = 0;
	for (e = avl_first(&dcl->dcl_index); e != NULL; e = next) {
		next = AVL_NEXT(&dcl->dcl_index, e);
		if (dsl_clonedup_partition_of(e->dce_key,
		    p->dclp_partition_shift) != p->dclp_partition) {
			avl_remove(&dcl->dcl_index, e);
			dsl_clonedup_entry_free(dcl, e);
			p->dclp_blocks_indexed--;
			continue;
		}
		if (last != NULL &&
		    dsl_clonedup_same_group(last, e)) {
			dcl->dcl_nrepeat++;
			if (++glen == 2)
				dcl->dcl_nmulti++;
		} else {
			dcl->dcl_ngroups++;
			glen = 1;
		}
		if (e->dce_src != NULL && next != NULL &&
		    dsl_clonedup_same_group(e, next))
			dcl->dcl_nnext++;
		last = e;
	}
	dsl_clonedup_table_trim(dcl);
	dcl->dcl_splits++;
	zfs_dbgmsg("clonedup: %s: index over %llu bytes, split into "
	    "%llu partitions, kept %llu of %llu entries",
	    spa_name(dcl->dcl_dp->dp_spa),
	    (u_longlong_t)dcl->dcl_mem_max,
	    (u_longlong_t)(1ULL << p->dclp_partition_shift),
	    (u_longlong_t)dcl->dcl_nentries, (u_longlong_t)before);
}

/*
 * Whether a split leaves the partition that gets key less to hold:
 * whether an entry of the index, or a place or candidate of the
 * table, falls in the other half from key.  No split parts a group
 * from its probe, so without one a split only doubles the partition
 * count.  The index keeps its keys in order, and they share the
 * partition's bits, so its first and last entries tell.  dcl_lock
 * is held.
 */
static boolean_t
dsl_clonedup_split_frees(dsl_clonedup_t *dcl, uint64_t key)
{
	uint64_t shift = dcl->dcl_phys.dclp_partition_shift + 1;
	uint64_t half = dsl_clonedup_partition_of(key, shift);
	dsl_clonedup_entry_t *e;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (shift > DCL_MAX_PARTITION_SHIFT)
		return (B_FALSE);
	e = avl_first(&dcl->dcl_index);
	if (e != NULL &&
	    dsl_clonedup_partition_of(e->dce_key, shift) != half)
		return (B_TRUE);
	e = avl_last(&dcl->dcl_index);
	if (e != NULL &&
	    dsl_clonedup_partition_of(e->dce_key, shift) != half)
		return (B_TRUE);
	return (dsl_clonedup_table_parts(dcl, key, shift));
}

/*
 * Whether the index splits before add more bytes for key go in.  A
 * split frees only the index's own bytes, see
 * dsl_clonedup_index_own().  The rest of what dsl_clonedup_mem_use()
 * counts stays, so the index splits to fit what the rest leaves of
 * its cap, and the rest never leaves it less than half.  When add
 * would not fit that in an empty index, no split makes room, and add
 * goes in at the partition count the run has.  Once the index is
 * over that room, the largest group it measured counts as fixed
 * too, see dsl_clonedup_big_group().  The other keys split to fit
 * beside it, and the index passes its cap by the group's size.  add
 * also goes in at the partition count the run has when no split
 * leaves the partition that gets key less to hold, see
 * dsl_clonedup_split_frees().  dcl_lock is held.
 */
boolean_t
dsl_clonedup_split_wanted(dsl_clonedup_t *dcl, uint64_t key,
    uint64_t add)
{
	uint64_t max = dcl->dcl_mem_max;
	uint64_t use = dsl_clonedup_mem_use(dcl);
	uint64_t own = dsl_clonedup_index_own(dcl);
	uint64_t fixed;
	uint64_t room;

	fixed = use > own ? use - own : 0;
	room = max - MIN(fixed, max / 2);
	if (add > room || use - fixed + add <= room)
		return (B_FALSE);
	fixed += MIN(dsl_clonedup_big_group(dcl, key), use - fixed);
	return (use - fixed + add > room &&
	    dsl_clonedup_split_frees(dcl, key));
}

/*
 * Block keys.
 */
uint64_t
dsl_clonedup_bp_key(const blkptr_t *bp)
{
	const zio_cksum_t *c = &bp->blk_cksum;

	return (cityhash4(c->zc_word[0], c->zc_word[1], c->zc_word[2],
	    c->zc_word[3]));
}

uint64_t
dsl_clonedup_bp_prop(const blkptr_t *bp)
{
	uint64_t p = bp->blk_prop & DCE_PROP_BP_MASK;

	/*
	 * A clone installs the source pointer whole, so copies with
	 * unequal DVA counts never pair.  Grouping them apart lets
	 * the copies with each count pair among themselves.
	 */
	DCE_PROP_SET_NDVAS(p, BP_GET_NDVAS(bp));
	return (p);
}

/* BP_GET_BIRTH() less the physical birth, see DCE_LBOFF_NONE. */
int32_t
dsl_clonedup_bp_lboff(const blkptr_t *bp)
{
	int64_t d = (int64_t)BP_GET_BIRTH(bp) -
	    (int64_t)BP_GET_PHYSICAL_BIRTH(bp);

	if (d <= INT32_MIN || d > INT32_MAX)
		return (DCE_LBOFF_NONE);
	return ((int32_t)d);
}

/*
 * Whether a block pointer can take part in a run at all.  The dataset
 * level rules (snapshots, the clonedup property) are the caller's.
 * A block whose DVA[0] is on a special-class vdev also gets
 * DCE_F_SPECIAL in *flagsp, and one whose DVA[0] is on a removing or
 * indirect vdev gets DCE_F_REMOVED.  Such a block can be redirected
 * but never survives.  spa_remap_blkptr() never remaps a cloned
 * block pointer, so a survivor there would keep its indirect mapping
 * for good.  The caller holds a config lock, which vdev_lookup_top()
 * needs.
 *
 * A gang block takes part like any other.  Its checksum and sizes
 * are those of its whole data, the asize of each DVA counts the gang
 * tree, and reads, clones and frees go through the tree.  Its DVA[0]
 * names the gang header, so the vdev tests below look at the header.
 */
boolean_t
dsl_clonedup_bp_eligible(spa_t *spa, const blkptr_t *bp,
    const dnode_phys_t *dnp, const zbookmark_phys_t *zb,
    uint8_t *flagsp)
{
	enum zio_checksum ck;
	vdev_t *vd;

	if (zb->zb_level != 0 || dnp == NULL)
		return (B_FALSE);
	if (zb->zb_blkid == DMU_SPILL_BLKID ||
	    zb->zb_blkid == DMU_BONUS_BLKID)
		return (B_FALSE);
	if (dnp->dn_type != DMU_OT_PLAIN_FILE_CONTENTS &&
	    dnp->dn_type != DMU_OT_ZVOL)
		return (B_FALSE);
	if (BP_IS_HOLE(bp) || BP_IS_EMBEDDED(bp) ||
	    BP_IS_REDACTED(bp) || BP_GET_DEDUP(bp) ||
	    BP_IS_PROTECTED(bp) || BP_IS_METADATA(bp) ||
	    BP_GET_NDVAS(bp) == 0)
		return (B_FALSE);

	ck = BP_GET_CHECKSUM(bp);
	if (ck >= ZIO_CHECKSUM_FUNCTIONS || ck == ZIO_CHECKSUM_OFF ||
	    ck == ZIO_CHECKSUM_NOPARITY)
		return (B_FALSE);

	ASSERT(spa_config_held(spa, SCL_ALL, RW_READER) != 0);
	vd = vdev_lookup_top(spa, DVA_GET_VDEV(&bp->blk_dva[0]));
	if (vd == NULL)
		return (B_FALSE);
	if (vd->vdev_ops == &vdev_indirect_ops || vd->vdev_removing)
		*flagsp |= DCE_F_REMOVED;
	if (vd->vdev_alloc_bias == VDEV_BIAS_SPECIAL)
		*flagsp |= DCE_F_SPECIAL;
	return (B_TRUE);
}

/*
 * Whether bp's DVA[0] is on a removing or indirect vdev, the test
 * that gives an entry DCE_F_REMOVED in dsl_clonedup_bp_eligible().
 */
boolean_t
dsl_clonedup_bp_removing(spa_t *spa, const blkptr_t *bp)
{
	vdev_t *vd;
	boolean_t removing;

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	vd = vdev_lookup_top(spa, DVA_GET_VDEV(&bp->blk_dva[0]));
	removing = vd == NULL || vd->vdev_ops == &vdev_indirect_ops ||
	    vd->vdev_removing;
	spa_config_exit(spa, SCL_VDEV, FTAG);
	return (removing);
}

static void
dsl_clonedup_entry_fill(dsl_clonedup_entry_t *e, const blkptr_t *bp,
    const zbookmark_phys_t *zb, const dnode_phys_t *dnp,
    uint8_t flags)
{
	memset(e, 0, sizeof (*e));
	e->dce_key = dsl_clonedup_bp_key(bp);
	e->dce_prop = dsl_clonedup_bp_prop(bp);
	e->dce_dva = bp->blk_dva[0];
	e->dce_birth = BP_GET_PHYSICAL_BIRTH(bp);
	e->dce_objset = zb->zb_objset;
	e->dce_object = zb->zb_object;
	e->dce_blkid = zb->zb_blkid;
	e->dce_blkszsec = dnp->dn_datablkszsec;
	e->dce_dntype = dnp->dn_type;
	e->dce_flags = flags;
	e->dce_lboff = dsl_clonedup_bp_lboff(bp);
	if (dnp->dn_type == DMU_OT_ZVOL)
		e->dce_flags |= DCE_F_ZVOL;
}

static void
dsl_clonedup_src_fill(dsl_clonedup_src_t *s, const blkptr_t *bp,
    const zbookmark_phys_t *zb, const dnode_phys_t *dnp,
    uint8_t flags)
{
	memset(s, 0, sizeof (*s));
	s->dcs_dva = bp->blk_dva[0];
	s->dcs_birth = BP_GET_PHYSICAL_BIRTH(bp);
	s->dcs_objset = zb->zb_objset;
	s->dcs_object = zb->zb_object;
	s->dcs_blkid = zb->zb_blkid;
	s->dcs_blkszsec = dnp->dn_datablkszsec;
	s->dcs_dntype = dnp->dn_type;
	s->dcs_flags = flags;
	s->dcs_lboff = dsl_clonedup_bp_lboff(bp);
	if (dnp->dn_type == DMU_OT_ZVOL)
		s->dcs_flags |= DCE_F_ZVOL;
}

/*
 * Whether the counting filter drops a key it saw once.  In a default
 * run that keeps the table it drops none, since a key seen once among
 * the new blocks may match old data.
 */
static boolean_t
dsl_clonedup_filter_drops(dsl_clonedup_t *dcl, uint64_t key)
{
	return (dcl->dcl_filter != NULL &&
	    !dsl_clonedup_table_default(dcl) &&
	    !dsl_clonedup_filter_repeats(dcl->dcl_filter, key));
}

/*
 * The birth a counting walk's block must be above.  In a default run
 * that keeps the table that is the dataset's cut, as for the index.
 */
static uint64_t
dsl_clonedup_count_cut(dsl_clonedup_t *dcl)
{
	if (dsl_clonedup_table_default(dcl))
		return (dsl_clonedup_table_cut(dcl));
	return (dcl->dcl_phys.dclp_min_txg);
}

/*
 * Whether the walk in progress sums n, see the table: the first
 * index walk, or the COUNT walk, of a default run that keeps the
 * table, until the n-final bit is set.  It enters clonedup=off
 * datasets.  A dry run sums none.
 */
boolean_t
dsl_clonedup_sums_n(dsl_clonedup_t *dcl)
{
	dsl_clonedup_phys_t *p;

	if (dcl == NULL)
		return (B_FALSE);
	p = &dcl->dcl_phys;
	return ((p->dclp_phase == POOL_CLONEDUP_INDEX ||
	    p->dclp_phase == POOL_CLONEDUP_COUNT) &&
	    !(p->dclp_flags & DSF_CLONEDUP_DRYRUN) &&
	    !(p->dclp_tflags & DCLP_TF_NFINAL) &&
	    dsl_clonedup_table_default(dcl));
}

/*
 * The nodes an add at where, from a find that missed, gives bt: none
 * when its leaf has room, else the new leaf, a core for each full
 * core above it, and a new root when the split reaches the root.
 */
uint64_t
dsl_clonedup_bt_nodes(const zfs_btree_t *bt,
    const zfs_btree_index_t *where)
{
	const zfs_btree_hdr_t *h = where->bti_node;
	uint64_t n = 1;

	if (h == NULL)
		return (1);
	if (h->bth_count < bt->bt_leaf_cap)
		return (0);
	while (h->bth_parent != NULL &&
	    h->bth_parent->btc_hdr.bth_count == BTREE_CORE_ELEMS) {
		h = &h->bth_parent->btc_hdr;
		n++;
	}
	return (h->bth_parent == NULL ? n + 1 : n);
}

/* Drop S and the sum of the walk that sums n.  dcl_lock is held. */
static void
dsl_clonedup_nsum_clear(dsl_clonedup_t *dcl)
{
	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	zfs_btree_clear(&dcl->dcl_nsum);
	dcl->dcl_nsum_bytes = 0;
	dcl->dcl_nsum_n = 0;
	dcl->dcl_nsum_lookups = 0;
}

/*
 * The walk that sums n passes a dataset's pointer that is not a hole,
 * an embedded pointer or the intent log's, see the table's "n".  An
 * original pointer counts its dsize.  A clone pointer counts it when
 * no other pointer holds the block, and otherwise goes in S, which
 * dsl_clonedup_n_final() sums.  S takes a block while its nodes and
 * the ones the add makes fit a sixteenth of the cap, or one leaf
 * when that is less.  Of a dedup block only the original counts, as
 * the DDT counts the rest.  The BRT lookup runs before dcl_lock is
 * taken.
 */
void
dsl_clonedup_n_visit(dsl_clonedup_t *dcl, const blkptr_t *bp)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	spa_t *spa = dcl->dcl_dp->dp_spa;
	uint64_t birth = BP_GET_PHYSICAL_BIRTH(bp);
	dsl_clonedup_nsum_t d;
	dsl_clonedup_nsum_t *s;
	zfs_btree_index_t where;
	uint64_t nodes;
	uint64_t r = 0;

	if (birth <= p->dclp_min_txg || birth > p->dclp_max_txg)
		return;
	d.dns_dsize = bp_get_dsize_sync(spa, bp);
	if (BP_GET_BIRTH(bp) == birth) {
		dcl->dcl_nsum_n += d.dns_dsize;
		return;
	}
	if (BP_GET_DEDUP(bp))
		return;
	d.dns_vdev = DVA_GET_VDEV(&bp->blk_dva[0]);
	d.dns_offset = DVA_GET_OFFSET(&bp->blk_dva[0]);
	s = zfs_btree_find(&dcl->dcl_nsum, &d, &where);
	if (s != NULL) {
		if (s->dns_seen < UINT32_MAX)
			s->dns_seen++;
		return;
	}
	/* a lookup that fails counts the pointer whole */
	if (brt_maybe_exists(spa, bp)) {
		dcl->dcl_nsum_lookups++;
		if (brt_entry_refcount(spa, bp, &r) != 0)
			r = 0;
	}
	if (r == 0) {
		dcl->dcl_nsum_n += d.dns_dsize;
		return;
	}
	mutex_enter(&dcl->dcl_lock);
	if ((dcl->dcl_nsum.bt_num_nodes +
	    dsl_clonedup_bt_nodes(&dcl->dcl_nsum, &where)) *
	    BTREE_LEAF_SIZE > MAX(dsl_clonedup_mem_max(dcl) / 16,
	    BTREE_LEAF_SIZE)) {
		/* past S's budget, the pointer's share */
		mutex_exit(&dcl->dcl_lock);
		dcl->dcl_nsum_n += d.dns_dsize / (r + 1);
		return;
	}
	d.dns_refs = MIN(r, UINT32_MAX);
	d.dns_seen = 1;
	nodes = dcl->dcl_nsum.bt_num_nodes;
	zfs_btree_add_idx(&dcl->dcl_nsum, &d, &where);
	dcl->dcl_nsum_bytes += (dcl->dcl_nsum.bt_num_nodes - nodes) *
	    BTREE_LEAF_SIZE;
	dsl_clonedup_mem_note(dcl);
	mutex_exit(&dcl->dcl_lock);
}

/*
 * The walk that sums n has ended.  A block in S with more clone
 * pointers than the BRT counts lost its original, so its dsize
 * counts.  With no more, the original is there and counted itself.
 * n is final then.  dcl_lock is held.
 */
static void
dsl_clonedup_n_final(dsl_clonedup_t *dcl)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	zfs_btree_index_t where;
	dsl_clonedup_nsum_t *s;
	uint64_t n = dcl->dcl_nsum_n;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	for (s = zfs_btree_first(&dcl->dcl_nsum, &where); s != NULL;
	    s = zfs_btree_next(&dcl->dcl_nsum, &where, &where)) {
		if (s->dns_seen >= (uint64_t)s->dns_refs + 1)
			n += s->dns_dsize;
	}
	p->dclp_new_bytes = n;
	p->dclp_tflags |= DCLP_TF_NFINAL;
	zfs_dbgmsg("clonedup: %s: n is %llu bytes, with %llu blocks "
	    "in S and %llu BRT lookups",
	    spa_name(dcl->dcl_dp->dp_spa), (u_longlong_t)n,
	    (u_longlong_t)zfs_btree_numnodes(&dcl->dcl_nsum),
	    (u_longlong_t)dcl->dcl_nsum_lookups);
	dsl_clonedup_nsum_clear(dcl);
}

/*
 * Put probe in the index at where, with the counts mem_over() reads.
 * repeat says it joins a group.  dcl_lock is held.
 */
static void
dsl_clonedup_index_add(dsl_clonedup_t *dcl,
    const dsl_clonedup_entry_t *probe, avl_index_t where,
    boolean_t repeat)
{
	dsl_clonedup_entry_t *e;
	boolean_t big = dsl_clonedup_is_big(dcl, probe->dce_key);
	uint64_t own = big ? dsl_clonedup_index_own(dcl) : 0;

	if (!repeat)
		dcl->dcl_ngroups++;
	else if (dsl_clonedup_index_pairs(dcl, probe, where))
		dcl->dcl_nmulti++;
	e = kmem_cache_alloc(dsl_clonedup_entry_cache, KM_SLEEP);
	*e = *probe;
	avl_insert(&dcl->dcl_index, e, where);
	dcl->dcl_nentries++;
	if (repeat)
		dcl->dcl_nrepeat++;
	dcl->dcl_mem_used += sizeof (*e);
	dsl_clonedup_mem_note(dcl);
	dcl->dcl_phys.dclp_blocks_indexed++;
	if (big)
		dsl_clonedup_big_grow(dcl, own);
}

/*
 * Phase one: remember a block born inside the run's window.  A block
 * seen twice is found by its full locator and ignored.  The walk can
 * see a block twice when a snapshot it is inside is destroyed.  It
 * finishes the snapshot's range in the next dataset, then walks that
 * dataset again.  A block cloned in between is new at a locator the
 * first pass indexed, and gets an entry of its own.
 */
static void
dsl_clonedup_insert(dsl_clonedup_t *dcl, const blkptr_t *bp,
    const zbookmark_phys_t *zb, const dnode_phys_t *dnp,
    uint8_t flags)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	dsl_clonedup_entry_t probe;
	avl_index_t where;
	boolean_t repeat;

	dsl_clonedup_entry_fill(&probe, bp, zb, dnp, flags);
	if (dsl_clonedup_partition_of(probe.dce_key,
	    p->dclp_partition_shift) != p->dclp_partition)
		return;
	/* A key the counting pass saw only once has no partner. */
	if (dsl_clonedup_filter_drops(dcl, probe.dce_key)) {
		DCL_BUMP(dcl, DCK_FILTER_DROPPED, 1);
		return;
	}
	if (avl_find(&dcl->dcl_index, &probe, &where) != NULL)
		return;
	/*
	 * Split before the entry goes in, see
	 * dsl_clonedup_split_wanted().  A split drops whole groups,
	 * so it cannot change whether the probe joins one.
	 */
	repeat = dsl_clonedup_index_repeat(dcl, &probe, where);
	while (dsl_clonedup_split_wanted(dcl, probe.dce_key,
	    dsl_clonedup_mem_need(1, repeat)) &&
	    p->dclp_partition_shift < DCL_MAX_PARTITION_SHIFT) {
		if (dsl_clonedup_cuts(dcl)) {
			dcl->dcl_cut = B_TRUE;
			return;
		}
		dsl_clonedup_split(dcl);
		if (dsl_clonedup_partition_of(probe.dce_key,
		    p->dclp_partition_shift) != p->dclp_partition)
			return;
		(void) avl_find(&dcl->dcl_index, &probe, &where);
	}
	dsl_clonedup_index_add(dcl, &probe, where, repeat);
}

/*
 * The first entry of the group of (key, prop), or NULL.  dcl_lock is
 * held.
 */
static dsl_clonedup_entry_t *
dsl_clonedup_group_find(dsl_clonedup_t *dcl, uint64_t key,
    uint64_t prop)
{
	dsl_clonedup_entry_t probe;
	dsl_clonedup_entry_t *e;
	avl_index_t where;

	memset(&probe, 0, sizeof (probe));
	probe.dce_key = key;
	probe.dce_prop = prop;
	e = avl_find(&dcl->dcl_index, &probe, &where);
	if (e == NULL)
		e = avl_nearest(&dcl->dcl_index, where, AVL_AFTER);
	if (e == NULL || e->dce_key != key || e->dce_prop != prop)
		return (NULL);
	return (e);
}

/*
 * Make cand the source of the group whose first entry is e, or keep
 * the better of cand and the group's source.  Returns false when a
 * split dropped the group, or the run cut instead of a split.
 * dcl_lock is held.
 */
static boolean_t
dsl_clonedup_src_attach(dsl_clonedup_t *dcl, dsl_clonedup_entry_t *e,
    const dsl_clonedup_src_t *cand)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	dsl_clonedup_entry_t *n;
	uint64_t key = e->dce_key;
	boolean_t two;
	boolean_t big;
	uint64_t add;
	uint64_t own;

	if (e->dce_src != NULL) {
		if (dsl_clonedup_src_better(cand, e->dce_src))
			*e->dce_src = *cand;
		return (B_TRUE);
	}
	/*
	 * Split first, as dsl_clonedup_insert() does.  The group
	 * shares e's key, so it survives any split that keeps the
	 * key.  A group of two entries or more with a source may get
	 * a record, see dsl_clonedup_mem_need().
	 */
	n = AVL_NEXT(&dcl->dcl_index, e);
	two = n != NULL && dsl_clonedup_same_group(e, n);
	/* a run that reserves has room for both already */
	add = dsl_clonedup_reserves(dcl) ? 0 : sizeof (*cand) +
	    (two ? DCL_NEXT_BYTES : 0);
	while (dsl_clonedup_split_wanted(dcl, key, add) &&
	    p->dclp_partition_shift < DCL_MAX_PARTITION_SHIFT) {
		if (dsl_clonedup_cuts(dcl)) {
			dcl->dcl_cut = B_TRUE;
			return (B_FALSE);
		}
		dsl_clonedup_split(dcl);
		if (dsl_clonedup_partition_of(key,
		    p->dclp_partition_shift) != p->dclp_partition)
			return (B_FALSE);
	}
	big = dsl_clonedup_is_big(dcl, key);
	own = big ? dsl_clonedup_index_own(dcl) : 0;
	e->dce_src = kmem_zalloc(sizeof (*e->dce_src), KM_SLEEP);
	*e->dce_src = *cand;
	dcl->dcl_nsrc++;
	if (two)
		dcl->dcl_nnext++;
	dcl->dcl_mem_used += sizeof (dsl_clonedup_src_t);
	dsl_clonedup_mem_note(dcl);
	if (big)
		dsl_clonedup_big_grow(dcl, own);
	return (B_TRUE);
}

/*
 * Phase two: an older block with the same key and properties as a
 * group is recorded as that group's source.  Candidates are ranked
 * the way the apply ranks them, so which one wins does not depend on
 * the order the walk reaches them in.  A block on a removing or
 * indirect vdev is never recorded, since it serves no group.
 */
static void
dsl_clonedup_match(dsl_clonedup_t *dcl, const blkptr_t *bp,
    const zbookmark_phys_t *zb, const dnode_phys_t *dnp,
    uint8_t flags)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	dsl_clonedup_entry_t *e;
	dsl_clonedup_src_t cand;
	uint64_t key;

	if (flags & DCE_F_REMOVED)
		return;
	key = dsl_clonedup_bp_key(bp);
	if (dsl_clonedup_partition_of(key,
	    p->dclp_partition_shift) != p->dclp_partition)
		return;
	e = dsl_clonedup_group_find(dcl, key,
	    dsl_clonedup_bp_prop(bp));
	if (e == NULL)
		return;
	dsl_clonedup_src_fill(&cand, bp, zb, dnp, flags);
	(void) dsl_clonedup_src_attach(dcl, e, &cand);
}

/*
 * LOOKUP's source for the group of (key, prop), as the matching walk
 * attaches one.  Returns false when the group is not in the index,
 * a split dropped it, or the run cut, see dsl_clonedup_cuts().
 * dcl_lock is held.
 */
boolean_t
dsl_clonedup_attach(dsl_clonedup_t *dcl, uint64_t key, uint64_t prop,
    const dsl_clonedup_src_t *cand)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	dsl_clonedup_entry_t *e;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (!dcl->dcl_index_active || dsl_clonedup_partition_of(key,
	    p->dclp_partition_shift) != p->dclp_partition)
		return (B_FALSE);
	if ((e = dsl_clonedup_group_find(dcl, key, prop)) == NULL)
		return (B_FALSE);
	return (dsl_clonedup_src_attach(dcl, e, cand));
}

/*
 * Drop the group of (key, prop) from the index, with the counts
 * dsl_clonedup_index_add() keeps.  dcl_lock is held.
 */
static void
dsl_clonedup_group_drop(dsl_clonedup_t *dcl, uint64_t key,
    uint64_t prop)
{
	dsl_clonedup_entry_t *e = dsl_clonedup_group_find(dcl, key,
	    prop);
	dsl_clonedup_entry_t *next;
	uint64_t n = 0;

	while (e != NULL && e->dce_key == key &&
	    e->dce_prop == prop) {
		next = AVL_NEXT(&dcl->dcl_index, e);
		avl_remove(&dcl->dcl_index, e);
		dsl_clonedup_entry_free(dcl, e);
		n++;
		e = next;
	}
	if (n == 0)
		return;
	if (dcl->dcl_ngroups > 0)
		dcl->dcl_ngroups--;
	if (n > 1 && dcl->dcl_nmulti > 0)
		dcl->dcl_nmulti--;
	dcl->dcl_nrepeat -= MIN(dcl->dcl_nrepeat, n - 1);
}

/*
 * A place of a takeover key on the prune walk, of any birth and in
 * any partition.  The index holds the takeover keys' places within
 * the budget the prune gave it, and nothing splits.  A key whose
 * next place would pass it leaves the index and the takeover set.
 * Its records wait for the next prune.  The prune drops the key only
 * when its own places pass the budget, measured as the bytes the
 * index counted for them and for the next place, as if the key were
 * alone.  So what other keys, sends, receives or readers take makes
 * keys wait and drops none.  dcl_lock is held.
 */
static void
dsl_clonedup_tko_insert(dsl_clonedup_t *dcl, const blkptr_t *bp,
    const zbookmark_phys_t *zb, const dnode_phys_t *dnp,
    uint8_t flags)
{
	dsl_clonedup_entry_t probe;
	avl_index_t where;
	boolean_t repeat;
	boolean_t wait;
	uint64_t own;

	dsl_clonedup_entry_fill(&probe, bp, zb, dnp, flags);
	if (avl_find(&dcl->dcl_index, &probe, &where) != NULL)
		return;
	repeat = dsl_clonedup_index_repeat(dcl, &probe, where);
	if (dsl_clonedup_mem_over(dcl,
	    dsl_clonedup_mem_need(1, repeat))) {
		own = dsl_clonedup_index_own(dcl);
		dsl_clonedup_group_drop(dcl, probe.dce_key,
		    probe.dce_prop);
		own -= MIN(own, dsl_clonedup_index_own(dcl));
		wait = own + dsl_clonedup_mem_need(1, repeat) <=
		    dsl_clonedup_table_tko_room(dcl);
		dsl_clonedup_table_tko_drop(dcl, probe.dce_key,
		    probe.dce_prop, wait);
		return;
	}
	dsl_clonedup_index_add(dcl, &probe, where, repeat);
}

/*
 * Whether a counting walk or the spill walk wants the block's key.
 * A restart that counts again counts and spills only the keys of the
 * partition it kept and of the ones after it, see
 * dsl_clonedup_run_setup().
 */
static boolean_t
dsl_clonedup_part_left(dsl_clonedup_t *dcl, const blkptr_t *bp)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;

	return (!dcl->dcl_recount || p->dclp_partition == 0 ||
	    dsl_clonedup_partition_of(dsl_clonedup_bp_key(bp),
	    p->dclp_partition_shift) >= p->dclp_partition);
}

/*
 * Whether the scan's walk can use a block, judged from its birth and
 * key alone.  The scan callback asks before it looks the block up in
 * the BRT and takes dcl_lock.  Only the walk's own thread changes the
 * fields read here, so no lock is needed.  The prune walk wants the
 * places of the takeover keys, of any birth, and the spill walk the
 * old blocks whose keys the counting filter holds, in every
 * partition the run has left.
 */
boolean_t
dsl_clonedup_wanted(dsl_clonedup_t *dcl, const blkptr_t *bp)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	uint64_t birth = BP_GET_PHYSICAL_BIRTH(bp);
	uint64_t cut = dsl_clonedup_table_cut(dcl);
	uint64_t key;

	switch (p->dclp_phase) {
	case POOL_CLONEDUP_COUNT:
		return (dcl->dcl_filter != NULL &&
		    birth > dsl_clonedup_count_cut(dcl) &&
		    dsl_clonedup_part_left(dcl, bp));
	case POOL_CLONEDUP_INDEX:
		if (birth <= cut)
			return (B_FALSE);
		break;
	case POOL_CLONEDUP_MATCH:
		if (birth > cut)
			return (B_FALSE);
		if (dcl->dcl_spill_walk) {
			return (dcl->dcl_filter != NULL &&
			    dsl_clonedup_part_left(dcl, bp) &&
			    dsl_clonedup_filter_get(dcl->dcl_filter,
			    dsl_clonedup_bp_key(bp)) != 0);
		}
		break;
	case POOL_CLONEDUP_PRUNE:
		return (dcl->dcl_index_active &&
		    dsl_clonedup_table_tko_has(dcl,
		    dsl_clonedup_bp_key(bp),
		    dsl_clonedup_bp_prop(bp)));
	default:
		return (B_FALSE);
	}
	if (!dcl->dcl_index_active)
		return (B_FALSE);
	key = dsl_clonedup_bp_key(bp);
	if (dsl_clonedup_partition_of(key,
	    p->dclp_partition_shift) != p->dclp_partition)
		return (B_FALSE);
	/* A key the counting pass saw only once has no partner. */
	if (p->dclp_phase == POOL_CLONEDUP_INDEX &&
	    dsl_clonedup_filter_drops(dcl, key)) {
		DCL_BUMP(dcl, DCK_FILTER_DROPPED, 1);
		return (B_FALSE);
	}
	return (B_TRUE);
}

/* Whether the walk only counts keys, and has no use for flags. */
boolean_t
dsl_clonedup_counting(dsl_clonedup_t *dcl)
{
	return (dcl->dcl_phys.dclp_phase == POOL_CLONEDUP_COUNT);
}

void
dsl_clonedup_visit(dsl_clonedup_t *dcl, const blkptr_t *bp,
    const zbookmark_phys_t *zb, const dnode_phys_t *dnp,
    uint8_t flags)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	uint64_t birth = BP_GET_PHYSICAL_BIRTH(bp);
	uint64_t cut = dsl_clonedup_table_cut(dcl);
	dsl_clonedup_tsrc_t rec;

	mutex_enter(&dcl->dcl_lock);
	p->dclp_blocks_examined++;
	if (dcl->dcl_spill_walk) {
		mutex_exit(&dcl->dcl_lock);
		/* an old block's source, for every partition */
		if (p->dclp_phase != POOL_CLONEDUP_MATCH ||
		    birth > cut || (flags & DCE_F_REMOVED))
			return;
		memset(&rec, 0, sizeof (rec));
		rec.dsr_key = dsl_clonedup_bp_key(bp);
		rec.dsr_prop = dsl_clonedup_bp_prop(bp);
		dsl_clonedup_src_fill(&rec.dsr_src[0], bp, zb, dnp,
		    flags);
		dsl_clonedup_table_spill_add(dcl, DCT_SP_SOURCE,
		    &rec);
		return;
	}
	if (dcl->dcl_index_active ||
	    (p->dclp_phase == POOL_CLONEDUP_COUNT &&
	    dcl->dcl_filter != NULL)) {
		switch (p->dclp_phase) {
		case POOL_CLONEDUP_COUNT:
			if (birth > dsl_clonedup_count_cut(dcl)) {
				dsl_clonedup_filter_bump(
				    dcl->dcl_filter,
				    dsl_clonedup_bp_key(bp));
			}
			break;
		case POOL_CLONEDUP_INDEX:
			if (birth > cut)
				dsl_clonedup_insert(dcl, bp, zb, dnp,
				    flags);
			break;
		case POOL_CLONEDUP_MATCH:
			if (birth <= cut)
				dsl_clonedup_match(dcl, bp, zb, dnp,
				    flags);
			break;
		case POOL_CLONEDUP_PRUNE:
			dsl_clonedup_tko_insert(dcl, bp, zb, dnp,
			    flags);
			break;
		default:
			break;
		}
	}
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Planning.  The partition count and whether to take a counting pass
 * are computed from the block and candidate counts the last completed
 * run saved.  With no last run there are no counts, so in auto mode
 * the first run goes without a filter.
 *
 * DCL_FILTER_FP_PCT is the percent of unique keys the filter passes
 * as repeated: at sixteen slots per block, about six in a hundred.
 */
#define	DCL_FILTER_FP_PCT	6

static uint64_t
dsl_clonedup_parts_for(uint64_t need, uint64_t max)
{
	uint64_t parts = 1;

	while (parts < (1ULL << DCL_MAX_PARTITION_SHIFT) &&
	    need / parts > max)
		parts <<= 1;
	return (parts);
}

/*
 * Whether this run makes a match walk after the index walk.  A full
 * or quick run never does, and neither does one whose window opens
 * at txg 0, because nothing is older than it.  A run that matches
 * never counts: the counting pass sees only the window, and would
 * decline a new block whose one partner is older.
 */
static boolean_t
dsl_clonedup_has_match_walk(uint64_t flags, uint64_t min_txg)
{
	return (!(flags & (DSF_CLONEDUP_FULL | DSF_CLONEDUP_QUICK)) &&
	    min_txg != 0);
}

/*
 * Decide whether a counting pass pays, counting metadata walks.
 * Without it the run walks once per partition; with it, once to
 * count and then once per partition of a smaller index.  A filter
 * over half the cap is shrunk, never split, so the count is one
 * walk.  The filtered index gets the part of the cap the filter
 * leaves.
 *
 * keep_pct, the fraction the last run's filter kept, is preferred to
 * estimating that fraction from dup_pct.  dup_pct comes from the
 * candidate count, which leaves out duplicates an earlier run already
 * shared, while the filter still keeps them.
 */
static boolean_t
dsl_clonedup_filter_wanted(dsl_clonedup_t *dcl, uint64_t n,
    uint64_t dup_pct, uint64_t keep_pct)
{
	uint64_t max = dsl_clonedup_mem_max(dcl);
	uint64_t fbytes;
	uint64_t keep;
	uint64_t rep;
	uint64_t plain;
	uint64_t filtered;

	if (zfs_clonedup_index_filter == 0)
		return (B_FALSE);
	if (zfs_clonedup_index_filter == 1)
		return (B_TRUE);
	if (n == 0)
		return (B_FALSE);

	if (keep_pct != 0) {
		keep = n * keep_pct / 100;
	} else {
		keep = n * (dup_pct * 100 +
		    (100 - dup_pct) * DCL_FILTER_FP_PCT) / 10000;
	}

	/*
	 * Both indexes hold the same repeated keys, at least half of
	 * them after the first of their group.
	 */
	rep = keep / 2;
	fbytes = dsl_clonedup_filter_bytes(dcl, n);
	plain = dsl_clonedup_parts_for(dsl_clonedup_mem_need(n, rep),
	    max);
	filtered = 1 + dsl_clonedup_parts_for(
	    dsl_clonedup_mem_need(keep, rep), max - MIN(max, fbytes));
	return (fbytes != 0 && filtered < plain);
}

/*
 * Whether a run started now makes a counting pass, judged from the
 * record of the last one, and the block count to size its filter
 * for.  min_txg opens the new run's window.  *pctp is the paired
 * percent the setup logs.
 */
static boolean_t
dsl_clonedup_filter_plan(dsl_clonedup_t *dcl,
    const dsl_clonedup_phys_t *saved, uint64_t min_txg, uint64_t *np,
    uint64_t *pctp)
{
	uint64_t n = saved->dclp_blocks_indexed;
	uint64_t pct = 0;
	uint64_t keep_pct = 0;

	/*
	 * After a run without a filter, blocks_indexed is the
	 * unfiltered index size.  After one with a filter it is the
	 * filtered size, and filter_seen is the unfiltered size.
	 * keep_pct persists either way.
	 */
	if (saved->dclp_filter_seen != 0)
		n = saved->dclp_filter_seen;
	/*
	 * Counts from a run cut short, or from a run over another
	 * window, would size this run's filter wrongly.
	 */
	if (saved->dclp_state != DSS_FINISHED ||
	    saved->dclp_min_txg != min_txg)
		n = 0;
	keep_pct = saved->dclp_keep_pct;
	if (keep_pct == 0 && n != 0)
		pct = MIN(100, saved->dclp_candidates * 100 / n);
	*np = n;
	*pctp = pct;
	return (dsl_clonedup_filter_wanted(dcl, n, pct, keep_pct));
}

/*
 * The counting filter for a run that dsl_scan() is about to start.
 * It can take half the run's memory budget, so it is allocated and
 * zeroed here, in open context and outside dcl_lock, rather than in
 * the setup sync task.  dsl_clonedup_run_setup() takes it when the
 * run still wants a counting pass, and the caller frees it otherwise.
 */
dsl_clonedup_filter_t *
dsl_clonedup_filter_prepare(dsl_pool_t *dp, uint64_t flags)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	dsl_clonedup_phys_t *saved;
	dsl_clonedup_filter_t *f = NULL;
	uint64_t min_txg = 0;
	uint64_t n;
	uint64_t pct;

	if (dcl == NULL)
		return (NULL);
	if (!(flags & DSF_CLONEDUP_FULL))
		min_txg = dsl_clonedup_table_min_txg(dp, flags,
		    dsl_clonedup_last_txg(dp));
	if (dsl_clonedup_has_match_walk(flags, min_txg))
		return (NULL);
	saved = kmem_alloc(sizeof (*saved), KM_SLEEP);
	mutex_enter(&dcl->dcl_lock);
	*saved = dcl->dcl_phys;
	mutex_exit(&dcl->dcl_lock);
	/*
	 * dsl_scan() calls here only when no scan and no receive
	 * pass runs.  One that started since holds memory under the
	 * same cap, and a filter allocated here would sit on top of
	 * it, so this run goes without one.
	 */
	if (saved->dclp_state != DSS_SCANNING &&
	    dsl_clonedup_filter_plan(dcl, saved, min_txg, &n, &pct))
		f = dsl_clonedup_filter_create(dcl, n, min_txg);
	kmem_free(saved, sizeof (*saved));
	return (f);
}

void
dsl_clonedup_filter_free(dsl_clonedup_filter_t *f)
{
	if (f == NULL)
		return;
	vmem_free(f->dcf_bits, f->dcf_bytes);
	kmem_free(f, sizeof (*f));
}

/*
 * Run and phase control, driven from dsl_scan_sync().
 */
/*
 * A, what the pool holds allocated: the deflated allocations of the
 * normal, special and dedup classes less their deferred frees, less
 * the MOS, which holds the table and its spill.  Signed, and 0 at
 * least.
 */
static uint64_t
dsl_clonedup_alloc_now(dsl_pool_t *dp)
{
	spa_t *spa = dp->dp_spa;
	metaslab_class_t *mc[] = {
		spa_normal_class(spa), spa_special_class(spa),
		spa_dedup_class(spa)
	};
	int64_t a = 0;

	for (size_t i = 0; i < ARRAY_SIZE(mc); i++) {
		a += (int64_t)metaslab_class_get_dalloc(mc[i]) -
		    (int64_t)metaslab_class_get_deferred(mc[i]);
	}
	a -= (int64_t)dsl_dir_phys(dp->dp_mos_dir)->dd_used_bytes;
	return (a > 0 ? (uint64_t)a : 0);
}

/*
 * Start a run.  A restart after import keeps the partition being
 * worked and the start time.  Every run keeps dclp_last_txg,
 * dclp_scrub_end and dclp_keep_pct; everything else starts over.
 * A counting pass takes its filter from *filterp, see
 * dsl_clonedup_filter_prepare().  A new run reads A.  A restart
 * keeps A, f and the table's flags, and n once it is final.  A
 * restart of a run that counted counts again with the partitions it
 * kept: the table's LOAD allocates the filter, and COUNT, the spill
 * walk and then the kept partition follow, see
 * dsl_clonedup_count_end().
 */
void
dsl_clonedup_run_setup(dsl_clonedup_t *dcl, uint64_t flags,
    uint64_t min_txg, uint64_t max_txg, boolean_t restart,
    dsl_clonedup_filter_t **filterp, dmu_tx_t *tx)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	dsl_clonedup_phys_t *saved;
	boolean_t recount;

	saved = kmem_alloc(sizeof (*saved), KM_SLEEP);
	mutex_enter(&dcl->dcl_lock);
	*saved = *p;
	dsl_clonedup_index_destroy(dcl);
	dsl_clonedup_filter_destroy(dcl);
	dcl->dcl_cut = B_FALSE;
	dcl->dcl_spill_walk = B_FALSE;
	dcl->dcl_spill_prep = B_FALSE;
	dsl_clonedup_dry_clear(dcl);
	dsl_clonedup_qdir_vacate(dcl,
	    spa_last_synced_txg(dcl->dcl_dp->dp_spa));
	dcl->dcl_dbg_left = 16;
	dcl->dcl_apply_total = 0;
	atomic_store_64(&dcl->dcl_pass_rate, 0);
	memset(p, 0, sizeof (*p));
	p->dclp_version = DSL_CLONEDUP_PHYS_VERSION;
	p->dclp_last_txg = saved->dclp_last_txg;
	p->dclp_scrub_end = saved->dclp_scrub_end;
	/*
	 * Carry the measured keep fraction.  A run that declines the
	 * counting pass measures none, and the next run needs it to
	 * decline again.
	 */
	p->dclp_keep_pct = saved->dclp_keep_pct;
	if (restart) {
		p->dclp_partition_shift = saved->dclp_partition_shift;
		p->dclp_partition = saved->dclp_partition;
		p->dclp_start_time = saved->dclp_start_time;
		p->dclp_alloc = saved->dclp_alloc;
		p->dclp_freed_dsize = saved->dclp_freed_dsize;
		p->dclp_tflags = saved->dclp_tflags;
		if (saved->dclp_tflags & DCLP_TF_NFINAL)
			p->dclp_new_bytes = saved->dclp_new_bytes;
	} else {
		p->dclp_alloc = dsl_clonedup_alloc_now(dcl->dcl_dp);
	}
	recount = restart && (p->dclp_tflags & DCLP_TF_COUNTED) != 0;
	dcl->dcl_recount = recount;
	dsl_clonedup_nsum_clear(dcl);
	dcl->dcl_flookups = 0;
	p->dclp_state = DSS_SCANNING;
	p->dclp_flags = flags;
	p->dclp_min_txg = min_txg;
	/*
	 * The finished partitions were walked up to the old bound,
	 * so it stays the bound the next run opens at.  The walks
	 * after a restart use the scan's own, later one.
	 */
	p->dclp_max_txg = restart ? saved->dclp_max_txg : max_txg;
	p->dclp_phase = POOL_CLONEDUP_INDEX;
	if (!restart &&
	    !dsl_clonedup_has_match_walk(flags, min_txg)) {
		uint64_t n;
		uint64_t pct;

		if (dsl_clonedup_filter_plan(dcl, saved, min_txg, &n,
		    &pct)) {
			dcl->dcl_filter = *filterp;
			*filterp = NULL;
		}
		if (dcl->dcl_filter != NULL) {
			dsl_clonedup_mem_note(dcl);
			p->dclp_phase = POOL_CLONEDUP_COUNT;
			p->dclp_filter_slots =
			    dcl->dcl_filter->dcf_slots;
			DCL_BUMP(dcl, DCK_COUNT_WALKS, 1);
			DCL_BUMP(dcl, DCK_FILTER_BYTES,
			    dcl->dcl_filter->dcf_bytes);
			zfs_dbgmsg("clonedup: %s: counting pass over "
			    "%llu slots, %llu blocks last run, "
			    "%llu%% of them paired",
			    spa_name(dcl->dcl_dp->dp_spa),
			    (u_longlong_t)dcl->dcl_filter->dcf_slots,
			    (u_longlong_t)n, (u_longlong_t)pct);
		}
	}
	if (p->dclp_phase == POOL_CLONEDUP_INDEX && !recount)
		DCL_BUMP(dcl, DCK_INDEX_WALKS, 1);
	if (!restart)
		p->dclp_start_time = gethrestime_sec();
	/*
	 * The counting pass has no index.  dsl_clonedup_walk_done()
	 * creates it when that pass ends.  A restart that counts
	 * again makes its index when its first index walk starts.
	 */
	if (p->dclp_phase != POOL_CLONEDUP_COUNT && !recount)
		dsl_clonedup_index_create(dcl);
	mutex_exit(&dcl->dcl_lock);
	kmem_free(saved, sizeof (*saved));
	/* the table is read before the first walk, see LOAD */
	if (dsl_clonedup_table_run_start(dcl, flags,
	    p->dclp_phase == POOL_CLONEDUP_COUNT || recount, tx)) {
		mutex_enter(&dcl->dcl_lock);
		p->dclp_phase = POOL_CLONEDUP_LOAD;
		mutex_exit(&dcl->dcl_lock);
	} else if (recount) {
		/* without the table it indexes its partition */
		mutex_enter(&dcl->dcl_lock);
		dcl->dcl_recount = B_FALSE;
		DCL_BUMP(dcl, DCK_INDEX_WALKS, 1);
		dsl_clonedup_index_create(dcl);
		mutex_exit(&dcl->dcl_lock);
	}
	dsl_clonedup_sync_state(dcl, tx);
}

/* Whether a run reads the table before it walks. */
boolean_t
dsl_clonedup_loading(dsl_clonedup_t *dcl)
{
	return (dcl->dcl_phys.dclp_phase == POOL_CLONEDUP_LOAD);
}

/*
 * End a run.  restart is set for the restart after an import, which
 * ends the run only to start it again at once.
 */
void
dsl_clonedup_run_done(dsl_clonedup_t *dcl, boolean_t complete,
    boolean_t restart, dmu_tx_t *tx)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	spa_t *spa = dcl->dcl_dp->dp_spa;

	dsl_clonedup_table_run_end(dcl, complete, tx);
	mutex_enter(&dcl->dcl_lock);
	dsl_clonedup_filter_destroy(dcl);
	dcl->dcl_cut = B_FALSE;
	dcl->dcl_spill_walk = B_FALSE;
	dcl->dcl_spill_prep = B_FALSE;
	dcl->dcl_recount = B_FALSE;
	dsl_clonedup_nsum_clear(dcl);
	p->dclp_state = complete ? DSS_FINISHED : DSS_CANCELED;
	if (!complete && !restart)
		DCL_BUMP(dcl, DCK_CANCELED_RUNS, 1);
	p->dclp_end_time = gethrestime_sec();
	p->dclp_phase = POOL_CLONEDUP_NONE;
	/*
	 * A quick run never looked at older data, so the window stays
	 * open for the next default run to match these blocks.
	 */
	if (complete && !(p->dclp_flags &
	    (DSF_CLONEDUP_DRYRUN | DSF_CLONEDUP_QUICK))) {
		p->dclp_last_txg = p->dclp_max_txg;
		spa->spa_clonedup_last_txg = p->dclp_last_txg;
	}
	dsl_clonedup_index_destroy(dcl);
	mutex_exit(&dcl->dcl_lock);
	dsl_clonedup_sync_state(dcl, tx);
}

/*
 * zpool status recommends a scrub after a sequential rebuild only
 * when the scan record holds a scrub that finished before the
 * rebuild ended, or holds nothing.  A clonedup run takes over the
 * record.  So a run that takes over another scan's record notes what
 * zpool status would have read from it.  That is the end time of a
 * finished scrub, 0 for an empty record, and UINT64_MAX for any other
 * record, which never calls for a scrub.  Every later run keeps the
 * value.
 */
void
dsl_clonedup_note_scrub(dsl_clonedup_t *dcl,
    const dsl_scan_phys_t *sp)
{
	uint64_t end = UINT64_MAX;

	if (sp->scn_state == DSS_NONE)
		end = 0;
	else if (sp->scn_state == DSS_FINISHED &&
	    sp->scn_func == POOL_SCAN_SCRUB)
		end = sp->scn_end_time;
	mutex_enter(&dcl->dcl_lock);
	dcl->dcl_phys.dclp_scrub_end = end;
	mutex_exit(&dcl->dcl_lock);
}

static dsl_clonedup_next_t
dsl_clonedup_partition_done_locked(dsl_clonedup_t *dcl,
    uint64_t *min_txgp)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	dsl_clonedup_index_destroy(dcl);
	if (p->dclp_partition + 1 <
	    (1ULL << p->dclp_partition_shift)) {
		p->dclp_partition++;
		p->dclp_phase = POOL_CLONEDUP_INDEX;
		DCL_BUMP(dcl, DCK_INDEX_WALKS, 1);
		dsl_clonedup_index_create(dcl);
		*min_txgp = p->dclp_min_txg;
		return (DCLN_WALK);
	}
	return (DCLN_FINISH);
}

/*
 * Whether a default run that keeps the table looks the partition's
 * keys up in it.  A run that seeds cannot.
 */
static boolean_t
dsl_clonedup_lookups(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_default(dcl) &&
	    !dsl_clonedup_table_seeding(dcl));
}

/*
 * Whether the partition's index walk, or its LOOKUP, is followed by a
 * match walk.  A run that seeds the table indexes each partition
 * from txg 0, as -f does.  With the table, scope all matches by the
 * table alone.  Under dups a run that counted matched in its spill
 * walk, and a partition walks only when the run has no spill or its
 * span of the spill did not read, see dsl_clonedup_table_matched().
 * In a run that has not counted one partition walks when LOOKUP left
 * a group without a source or a due prune rides the walk, see
 * dsl_clonedup_ride().  A dups run of more partitions without the
 * counted bit, such as a dry run, walks in each.
 */
static boolean_t
dsl_clonedup_part_matches(dsl_clonedup_t *dcl)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;

	if (!dsl_clonedup_has_match_walk(p->dclp_flags,
	    p->dclp_min_txg) || dsl_clonedup_table_seeding(dcl))
		return (B_FALSE);
	if (!dsl_clonedup_table_active(dcl))
		return (B_TRUE);
	if (!dsl_clonedup_table_dups(dcl))
		return (B_FALSE);
	if (p->dclp_tflags & DCLP_TF_COUNTED)
		return (!dsl_clonedup_table_matched(dcl));
	return (p->dclp_partition_shift > 0 ||
	    (p->dclp_tflags & DCLP_TF_RIDING) ||
	    dsl_clonedup_table_unserved(dcl));
}

/*
 * The txg a partition's index walk starts at.  With the table that
 * is its floor, and in -f, the first fill and a run that seeds the
 * walk runs the seeding hook.
 */
static uint64_t
dsl_clonedup_index_from(dsl_clonedup_t *dcl)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;

	if (!dsl_clonedup_table_active(dcl))
		return (p->dclp_min_txg);
	if (!dsl_clonedup_has_match_walk(p->dclp_flags,
	    p->dclp_min_txg) || dsl_clonedup_table_seeding(dcl))
		dsl_clonedup_table_walk_start(dcl);
	return (dsl_clonedup_table_floor(dcl));
}

/*
 * The run counts: it drops the index, S and what the table kept for
 * the partition, and goes to LOAD, where the zthr allocates the
 * counting filter.  The counted bit keeps it from counting again.
 * dcl_lock is held.
 */
static void
dsl_clonedup_count_first(dsl_clonedup_t *dcl)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	p->dclp_partition = 0;
	p->dclp_tflags |= DCLP_TF_COUNTED;
	dsl_clonedup_nsum_clear(dcl);
	dsl_clonedup_index_destroy(dcl);
	p->dclp_phase = POOL_CLONEDUP_LOAD;
	dsl_clonedup_table_count_start(dcl);
}

/*
 * The cut of an index walk, a LOOKUP or a MATCH walk: the run counts
 * first.  An index walk that needed a split needs two partitions at
 * least, which the run keeps should it go on without a filter.  The
 * places of a prune that rode the cut MATCH go with its spill, and
 * the prune rides the spill walk.  dcl_lock is held.
 */
static void
dsl_clonedup_cut_end(dsl_clonedup_t *dcl)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	zfs_dbgmsg("clonedup: %s: %s cut at %llu index entries, the "
	    "run counts first", spa_name(dcl->dcl_dp->dp_spa),
	    p->dclp_phase == POOL_CLONEDUP_INDEX ? "index walk" :
	    p->dclp_phase == POOL_CLONEDUP_LOOKUP ? "LOOKUP" :
	    "match walk", (u_longlong_t)dcl->dcl_nentries);
	dcl->dcl_cut = B_FALSE;
	if (p->dclp_phase == POOL_CLONEDUP_INDEX)
		p->dclp_partition_shift = 1;
	if (p->dclp_phase == POOL_CLONEDUP_MATCH)
		dsl_clonedup_table_spill_drop(dcl);
	dsl_clonedup_count_first(dcl);
}

/*
 * n is final, and the run has decided whether the prune is due:
 * whether a due prune rides the run's matching walk.  In a run that
 * counted, at COUNT's end, it rides the spill walk, which
 * dsl_clonedup_count_end() takes when the spill has room for both.
 * At one partition of a run that may still count it rides MATCH,
 * which then runs even when LOOKUP serves every group, see
 * dsl_clonedup_part_matches().  That needs room for the index with
 * what it may still take, the dups key filter of kf bytes and an
 * eighth of the cap.  Without it the run counts, and the prune rides
 * the spill walk: the return is B_TRUE then.  A run that matches per
 * partition, or has no matching walk, does not ride, and its prune
 * takes its own walk.  dcl_lock is held.
 */
static boolean_t
dsl_clonedup_ride(dsl_clonedup_t *dcl, uint64_t kf)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	uint64_t need;
	uint64_t room;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (!dsl_clonedup_reserves(dcl) ||
	    !dsl_clonedup_table_prunes(dcl))
		return (B_FALSE);
	if (p->dclp_tflags & DCLP_TF_COUNTED) {
		if (p->dclp_phase == POOL_CLONEDUP_COUNT)
			p->dclp_tflags |= DCLP_TF_RIDING;
		return (B_FALSE);
	}
	if (p->dclp_phase != POOL_CLONEDUP_INDEX ||
	    !dsl_clonedup_cuts(dcl) || dcl->dcl_nentries == 0)
		return (B_FALSE);
	p->dclp_tflags |= DCLP_TF_RIDING;
	need = dsl_clonedup_mem_use(dcl) + kf +
	    dsl_clonedup_mem_max(dcl) / 8;
	room = dsl_clonedup_index_room(dcl, B_TRUE);
	zfs_dbgmsg("clonedup: %s: the prune rides, %llu bytes with "
	    "the index of %llu, %s", spa_name(dcl->dcl_dp->dp_spa),
	    (u_longlong_t)need, (u_longlong_t)room, need <= room ?
	    "the match walk" : "the run counts first");
	return (need > room);
}

/*
 * COUNT's plan in a run with a match walk.  Every block it counted
 * becomes an index entry, since a key seen once may match old data.
 * Each group, a filled slot, reserves a source and a candidate, and
 * each group of two entries or more a record, as
 * dsl_clonedup_mem_over() counts them, so keys that share a slot
 * plan as one group.  The budget leaves out the counting filter,
 * which the run frees before it indexes, and the kf bytes of a
 * riding prune's dups key filter that the zthr has still to build.
 * dcl_lock is held.
 */
static void
dsl_clonedup_count_plan(dsl_clonedup_t *dcl, uint64_t kf)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	dsl_clonedup_filter_t *f = dcl->dcl_filter;
	uint64_t rep = f->dcf_once + f->dcf_extra;
	uint64_t groups = f->dcf_seen - rep;
	uint64_t room = dsl_clonedup_index_room(dcl, B_FALSE);
	uint64_t need;
	uint64_t parts;

	need = dsl_clonedup_mem_need(f->dcf_seen, rep) + groups *
	    (sizeof (dsl_clonedup_src_t) +
	    sizeof (dsl_clonedup_tcand_t)) +
	    f->dcf_once * DCL_NEXT_BYTES;
	room -= MIN(kf, room - dsl_clonedup_mem_max(dcl) / 8);
	parts = dsl_clonedup_parts_for(need, room);
	p->dclp_partition_shift = 0;
	while ((1ULL << p->dclp_partition_shift) < parts)
		p->dclp_partition_shift++;
	p->dclp_partition = 0;
	zfs_dbgmsg("clonedup: %s: counted %llu blocks in %llu "
	    "groups, %llu bytes to index, planning %llu partition(s)",
	    spa_name(dcl->dcl_dp->dp_spa), (u_longlong_t)f->dcf_seen,
	    (u_longlong_t)groups, (u_longlong_t)need,
	    (u_longlong_t)parts);
}

/*
 * Whether the matching spill has room.  The filter has one hash, so
 * the share of old blocks it passes is its measured fill, the filled
 * slots over all of them, and each block it passes puts a 128-byte
 * source record in the spill.  The block estimate errs high.  A
 * prune that rides adds its place records.  dcl_lock is held.
 */
static boolean_t
dsl_clonedup_spill_room(dsl_clonedup_t *dcl)
{
	dsl_clonedup_filter_t *f = dcl->dcl_filter;
	uint64_t filled = f->dcf_seen - f->dcf_once - f->dcf_extra;
	uint64_t blocks = dsl_clonedup_blocks_estimate(dcl, 0);
	uint64_t recs;

	recs = blocks / f->dcf_slots * filled;
	if (filled != 0)
		recs += blocks % f->dcf_slots /
		    (f->dcf_slots / filled);
	return (dsl_clonedup_table_spill_room(dcl,
	    recs * sizeof (dsl_clonedup_tsrc_t) +
	    dsl_clonedup_table_ride_bytes(dcl)));
}

/*
 * COUNT's end in a run with a match walk.  A run that counted a
 * block, or whose due prune rides, takes the spill walk from txg 0
 * when the spill has room, and every partition reads its sources
 * from that spill.  Under dups the zthr first builds a riding
 * prune's key filter, and the walk starts when that is done.
 * Without room each partition runs its own MATCH, and a due prune
 * takes its own walk.  A run that counted nothing indexes once more
 * and has nothing to match.  COUNT's plan comes first, with kf, see
 * dsl_clonedup_count_plan().  A restart that counts again plans
 * nothing: it keeps its partitions and goes on at the one it kept.
 * dcl_lock is held.
 */
static dsl_clonedup_next_t
dsl_clonedup_count_end(dsl_clonedup_t *dcl, uint64_t kf,
    uint64_t *min_txgp)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	boolean_t rides = (p->dclp_tflags & DCLP_TF_RIDING) != 0;
	boolean_t any = dcl->dcl_filter->dcf_seen != 0 || rides;
	boolean_t room = any && dsl_clonedup_spill_room(dcl);

	if (any && !room) {
		zfs_dbgmsg("clonedup: %s: no room for the matching "
		    "spill, each partition matches",
		    spa_name(dcl->dcl_dp->dp_spa));
		p->dclp_tflags &= ~DCLP_TF_RIDING;
		rides = B_FALSE;
	}
	if (dcl->dcl_recount) {
		zfs_dbgmsg("clonedup: %s: counted %llu blocks again, "
		    "partition %llu of %llu next",
		    spa_name(dcl->dcl_dp->dp_spa),
		    (u_longlong_t)dcl->dcl_filter->dcf_seen,
		    (u_longlong_t)p->dclp_partition,
		    (u_longlong_t)(1ULL << p->dclp_partition_shift));
	} else {
		dsl_clonedup_count_plan(dcl, rides ? kf : 0);
	}
	if (room) {
		dcl->dcl_spill_walk = B_TRUE;
		p->dclp_phase = POOL_CLONEDUP_MATCH;
		DCL_BUMP(dcl, DCK_MATCH_WALKS, 1);
		*min_txgp = 0;
		if (rides && dsl_clonedup_table_ride_prep(dcl)) {
			dcl->dcl_spill_prep = B_TRUE;
			return (DCLN_APPLY);
		}
		return (DCLN_WALK);
	}
	if (!any)
		dsl_clonedup_table_match_set(dcl, B_FALSE);
	dsl_clonedup_filter_destroy(dcl);
	p->dclp_phase = POOL_CLONEDUP_INDEX;
	DCL_BUMP(dcl, DCK_INDEX_WALKS, 1);
	dsl_clonedup_index_create(dcl);
	*min_txgp = dsl_clonedup_index_from(dcl);
	return (DCLN_WALK);
}

/*
 * The spill walk starts, in syncing context, with dcl_lock dropped.
 * Its spill goes to disk, since index walks come before its readers.
 * A due prune that rides it adds its places.
 */
static void
dsl_clonedup_spill_walk_start(dsl_clonedup_t *dcl, boolean_t ride)
{
	if (ride) {
		dsl_clonedup_table_ride_start(dcl,
		    1ULL << DCT_SP_SOURCE, B_FALSE, 0);
	} else {
		dsl_clonedup_table_spill_start(dcl,
		    1ULL << DCT_SP_SOURCE, B_FALSE, 0);
	}
}

/*
 * The zthr's part of a phase is done.  With a table a run starts
 * with LOAD, and each partition runs its walks, LOOKUP, APPLY and
 * TABLE.  A run that counts goes through LOAD again for its filter,
 * then COUNT and the spill walk, whose runs the zthr finishes in
 * MATCH.  A due prune then has the zthr prepare its walk, walks, and
 * under scope all runs the takeover APPLY, and MERGE ends the run.
 * A prune that rode a matching walk goes to MERGE from the last
 * TABLE.  LOAD, the steps before the spill walk and the prune walk,
 * the spill walk's end, each LOOKUP, each TABLE and MERGE go through
 * here like an APPLY does.  A restart of a run that counted gets its
 * filter in its first LOAD.
 */
dsl_clonedup_next_t
dsl_clonedup_partition_done(dsl_clonedup_t *dcl, uint64_t *min_txgp,
    dmu_tx_t *tx)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	dsl_clonedup_next_t next;
	boolean_t table;
	boolean_t lookup;
	boolean_t prune = B_FALSE;
	boolean_t spill = B_FALSE;
	boolean_t ride = B_FALSE;
	boolean_t count;
	boolean_t tko;
	uint64_t part;
	uint64_t shift;
	uint64_t room;
	uint64_t leave = 0;

	mutex_enter(&dcl->dcl_lock);
	table = p->dclp_phase == POOL_CLONEDUP_TABLE;
	lookup = p->dclp_phase == POOL_CLONEDUP_LOOKUP;
	part = p->dclp_partition;
	shift = p->dclp_partition_shift;
	tko = dsl_clonedup_table_prune_walked(dcl);
	if (p->dclp_phase == POOL_CLONEDUP_APPLY && tko) {
		zfs_dbgmsg("clonedup: %s: f is %llu bytes after the "
		    "takeover apply, with %llu BRT lookups",
		    spa_name(dcl->dcl_dp->dp_spa),
		    (u_longlong_t)p->dclp_freed_dsize,
		    (u_longlong_t)dcl->dcl_flookups);
	} else if (p->dclp_phase == POOL_CLONEDUP_APPLY &&
	    dsl_clonedup_table_active(dcl)) {
		zfs_dbgmsg("clonedup: %s: f is %llu bytes after the "
		    "apply of partition %llu, with %llu BRT lookups",
		    spa_name(dcl->dcl_dp->dp_spa),
		    (u_longlong_t)p->dclp_freed_dsize,
		    (u_longlong_t)part,
		    (u_longlong_t)dcl->dcl_flookups);
	}
	switch (p->dclp_phase) {
	case POOL_CLONEDUP_LOAD:
		count = dsl_clonedup_table_count_next(dcl);
		if (count && dcl->dcl_filter != NULL) {
			p->dclp_phase = POOL_CLONEDUP_COUNT;
			*min_txgp = p->dclp_min_txg;
			if (dsl_clonedup_has_match_walk(p->dclp_flags,
			    p->dclp_min_txg)) {
				*min_txgp =
				    dsl_clonedup_table_floor(dcl);
				DCL_BUMP(dcl, DCK_COUNT_WALKS, 1);
				DCL_BUMP(dcl, DCK_FILTER_BYTES,
				    dcl->dcl_filter->dcf_bytes);
			}
		} else {
			/*
			 * A count without its filter indexes again,
			 * and each partition matches on its own, see
			 * dsl_clonedup_part_matches().  A due prune
			 * takes its own walk.
			 */
			if (count) {
				zfs_dbgmsg("clonedup: %s: no "
				    "counting filter, each partition "
				    "matches",
				    spa_name(dcl->dcl_dp->dp_spa));
				p->dclp_tflags &= ~DCLP_TF_RIDING;
			}
			if (!dcl->dcl_index_active) {
				DCL_BUMP(dcl, DCK_INDEX_WALKS, 1);
				dsl_clonedup_index_create(dcl);
			}
			p->dclp_phase = POOL_CLONEDUP_INDEX;
			*min_txgp = dsl_clonedup_index_from(dcl);
		}
		/* LOAD read what the table holds all run */
		if (dcl->dcl_index_active) {
			dcl->dcl_mem_max =
			    dsl_clonedup_index_max(dcl);
		}
		next = DCLN_WALK;
		break;
	case POOL_CLONEDUP_LOOKUP:
		if (dcl->dcl_cut) {
			/* a split at one partition: the run counts */
			dsl_clonedup_cut_end(dcl);
			next = DCLN_APPLY;
		} else if (dsl_clonedup_part_matches(dcl)) {
			p->dclp_phase = POOL_CLONEDUP_MATCH;
			DCL_BUMP(dcl, DCK_MATCH_WALKS, 1);
			*min_txgp = 0;
			next = DCLN_WALK;
			/*
			 * A due prune rides the one-partition MATCH.
			 * Its spill leaves the index what it may
			 * still take.
			 */
			if ((p->dclp_tflags & (DCLP_TF_RIDING |
			    DCLP_TF_COUNTED)) == DCLP_TF_RIDING) {
				ride = B_TRUE;
				leave = dsl_clonedup_index_later(dcl);
			}
		} else {
			p->dclp_phase = POOL_CLONEDUP_APPLY;
			next = DCLN_APPLY;
		}
		break;
	case POOL_CLONEDUP_MATCH:
		ASSERT(dcl->dcl_spill_walk);
		if (dcl->dcl_spill_prep) {
			/* the riding prune's key filter is built */
			dcl->dcl_spill_prep = B_FALSE;
			spill = B_TRUE;
			*min_txgp = 0;
			next = DCLN_WALK;
			break;
		}
		/* the spill walk's runs are on disk: INDEX */
		dcl->dcl_spill_walk = B_FALSE;
		dsl_clonedup_table_match_set(dcl, B_TRUE);
		p->dclp_phase = POOL_CLONEDUP_INDEX;
		DCL_BUMP(dcl, DCK_INDEX_WALKS, 1);
		dsl_clonedup_index_create(dcl);
		*min_txgp = dsl_clonedup_index_from(dcl);
		next = DCLN_WALK;
		break;
	case POOL_CLONEDUP_APPLY:
		if (tko) {
			/* the takeover APPLY, after the prune walk */
			dsl_clonedup_index_destroy(dcl);
			p->dclp_phase = POOL_CLONEDUP_MERGE;
			dsl_clonedup_table_part_reset(dcl);
			next = DCLN_APPLY;
			break;
		}
		if (dsl_clonedup_table_active(dcl)) {
			p->dclp_phase = POOL_CLONEDUP_TABLE;
			dsl_clonedup_table_part_reset(dcl);
			next = DCLN_APPLY;
			break;
		}
		zfs_fallthrough;
	default:
		next = dsl_clonedup_partition_done_locked(dcl,
		    min_txgp);
		if (next == DCLN_WALK) {
			*min_txgp = dsl_clonedup_index_from(dcl);
		} else if (dsl_clonedup_table_prunes(dcl)) {
			/* the zthr prepares the prune walk */
			p->dclp_phase = POOL_CLONEDUP_PRUNE;
			dsl_clonedup_table_part_reset(dcl);
			next = DCLN_APPLY;
		} else if (dsl_clonedup_table_rode(dcl)) {
			/* the prune rode a matching walk */
			p->dclp_phase = POOL_CLONEDUP_MERGE;
			dsl_clonedup_table_part_reset(dcl);
			next = DCLN_APPLY;
		}
		break;
	case POOL_CLONEDUP_PRUNE:
		/*
		 * The walk from txg 0, every partition at once.
		 * Under scope all the index holds the takeover keys'
		 * places within the budget the takeover set left it.
		 * A table the run lost meanwhile ends the run.
		 */
		if (!dsl_clonedup_table_active(dcl)) {
			next = DCLN_FINISH;
			break;
		}
		room = dsl_clonedup_table_tko_room(dcl);
		if (room != 0) {
			dsl_clonedup_index_create(dcl);
			dcl->dcl_mem_max = dsl_clonedup_mem_use(dcl) +
			    room;
		}
		prune = B_TRUE;
		*min_txgp = 0;
		next = DCLN_WALK;
		break;
	case POOL_CLONEDUP_MERGE:
		/*
		 * Run end writes the prune's record by this bit.  A
		 * restart before run end redoes the last partition,
		 * which must not ride a prune that has merged.
		 */
		if (dsl_clonedup_table_merged(dcl)) {
			p->dclp_tflags |= DCLP_TF_MERGED;
			p->dclp_tflags &= ~DCLP_TF_RIDING;
		}
		next = DCLN_FINISH;
		break;
	}
	mutex_exit(&dcl->dcl_lock);
	if (prune)
		dsl_clonedup_table_prune_start(dcl);
	if (spill)
		dsl_clonedup_spill_walk_start(dcl, B_TRUE);
	if (ride)
		dsl_clonedup_table_ride_start(dcl, 0, B_TRUE, leave);
	if (lookup)
		dsl_clonedup_table_lookup_done(dcl, tx);
	if (table)
		dsl_clonedup_table_part_end(dcl, part, shift, tx);
	dsl_clonedup_sync_state(dcl, tx);
	return (next);
}

dsl_clonedup_next_t
dsl_clonedup_walk_done(dsl_clonedup_t *dcl, uint64_t *min_txgp,
    dmu_tx_t *tx)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	dsl_clonedup_next_t next;
	boolean_t nfinal;
	boolean_t plan;
	boolean_t spill = B_FALSE;
	boolean_t ride = B_FALSE;
	uint64_t kf = 0;

	dsl_clonedup_unch_vacate(dcl);
	/* a walk that pruned or spilled hands its spill on */
	dsl_clonedup_table_prune_end(dcl, tx);
	if (dcl->dcl_spill_walk)
		dsl_clonedup_table_src_end(dcl, tx);
	mutex_enter(&dcl->dcl_lock);
	if (dcl->dcl_cut) {
		/* the walk ends where the cut stopped it */
		dsl_clonedup_cut_end(dcl);
		mutex_exit(&dcl->dcl_lock);
		dsl_clonedup_sync_state(dcl, tx);
		return (DCLN_APPLY);
	}
	nfinal = dsl_clonedup_sums_n(dcl);
	if (nfinal)
		dsl_clonedup_n_final(dcl);
	plan = p->dclp_phase == POOL_CLONEDUP_COUNT &&
	    dsl_clonedup_has_match_walk(p->dclp_flags,
	    p->dclp_min_txg);
	mutex_exit(&dcl->dcl_lock);
	/* the due decision, before the run picks its next phase */
	if (nfinal)
		dsl_clonedup_table_due(dcl, tx);
	if (nfinal || plan)
		kf = dsl_clonedup_table_kf_bytes(dcl);
	mutex_enter(&dcl->dcl_lock);
	if (nfinal && dsl_clonedup_ride(dcl, kf)) {
		/* no room to ride beside the index: the run counts */
		dsl_clonedup_count_first(dcl);
		mutex_exit(&dcl->dcl_lock);
		dsl_clonedup_sync_state(dcl, tx);
		return (DCLN_APPLY);
	}
	switch (p->dclp_phase) {
	case POOL_CLONEDUP_COUNT: {
		dsl_clonedup_filter_t *fl = dcl->dcl_filter;
		uint64_t entries;
		uint64_t parts;

		/*
		 * COUNT starts only with its filter, from run setup
		 * or from LOAD, a restart's LOAD included.
		 */
		ASSERT3P(fl, !=, NULL);
		if (plan) {
			next = dsl_clonedup_count_end(dcl, kf,
			    min_txgp);
			spill = next == DCLN_WALK &&
			    dcl->dcl_spill_walk;
			ride = (p->dclp_tflags & DCLP_TF_RIDING) != 0;
			break;
		}
		entries = dsl_clonedup_filter_entries(fl);
		parts = dsl_clonedup_parts_for(dsl_clonedup_mem_need(
		    entries, entries - fl->dcf_once),
		    dsl_clonedup_index_max(dcl));

		/*
		 * The index size is known now, so the partition count
		 * is planned here and dsl_clonedup_split() should not
		 * fire for the rest of this run.
		 */
		p->dclp_planned_entries = entries;
		p->dclp_filter_seen = fl->dcf_seen;
		if (fl->dcf_seen != 0) {
			p->dclp_keep_pct = MIN(100,
			    entries * 100 / fl->dcf_seen);
		}
		p->dclp_partition_shift = 0;
		while ((1ULL << p->dclp_partition_shift) < parts)
			p->dclp_partition_shift++;
		p->dclp_partition = 0;
		zfs_dbgmsg("clonedup: %s: counted %llu blocks, %llu "
		    "will index, planning %llu partition(s)",
		    spa_name(dcl->dcl_dp->dp_spa),
		    (u_longlong_t)fl->dcf_seen,
		    (u_longlong_t)entries, (u_longlong_t)parts);
		p->dclp_phase = POOL_CLONEDUP_INDEX;
		DCL_BUMP(dcl, DCK_INDEX_WALKS, 1);
		dsl_clonedup_index_create(dcl);
		*min_txgp = dsl_clonedup_index_from(dcl);
		next = DCLN_WALK;
		break;
	}
	case POOL_CLONEDUP_INDEX:
		dsl_clonedup_table_walk_end(dcl);
		/*
		 * A restart of a one-partition run whose prune rode
		 * MATCH has no MATCH when its index comes out empty,
		 * so the prune takes its own walk.
		 */
		if (dcl->dcl_nentries == 0 &&
		    (p->dclp_tflags & (DCLP_TF_RIDING |
		    DCLP_TF_COUNTED)) == DCLP_TF_RIDING)
			p->dclp_tflags &= ~DCLP_TF_RIDING;
		if (dcl->dcl_nentries == 0 &&
		    !dsl_clonedup_table_active(dcl)) {
			next = dsl_clonedup_partition_done_locked(dcl,
			    min_txgp);
		} else if (dcl->dcl_nentries != 0 &&
		    dsl_clonedup_lookups(dcl)) {
			/* LOOKUP runs in the zthr, as TABLE does */
			p->dclp_phase = POOL_CLONEDUP_LOOKUP;
			dsl_clonedup_table_part_reset(dcl);
			next = DCLN_APPLY;
		} else if (dcl->dcl_nentries == 0 ||
		    !dsl_clonedup_part_matches(dcl)) {
			p->dclp_phase = POOL_CLONEDUP_APPLY;
			next = DCLN_APPLY;
		} else {
			p->dclp_phase = POOL_CLONEDUP_MATCH;
			DCL_BUMP(dcl, DCK_MATCH_WALKS, 1);
			*min_txgp = 0;
			next = DCLN_WALK;
		}
		break;
	case POOL_CLONEDUP_MATCH:
		if (dcl->dcl_spill_walk) {
			/*
			 * The spill walk serves every partition
			 * left.  The zthr writes its last runs, and
			 * the next INDEX waits in MATCH.
			 */
			dsl_clonedup_filter_destroy(dcl);
			next = DCLN_APPLY;
			break;
		}
		dsl_clonedup_table_walk_end(dcl);
		p->dclp_phase = POOL_CLONEDUP_APPLY;
		next = DCLN_APPLY;
		break;
	case POOL_CLONEDUP_PRUNE:
		/* under scope all the takeover APPLY, then MERGE */
		if (dcl->dcl_index_active && dcl->dcl_nentries != 0) {
			p->dclp_phase = POOL_CLONEDUP_APPLY;
		} else {
			dsl_clonedup_index_destroy(dcl);
			p->dclp_phase = POOL_CLONEDUP_MERGE;
			dsl_clonedup_table_part_reset(dcl);
		}
		next = DCLN_APPLY;
		break;
	default:
		/*
		 * An unexpected phase is not worth a panic: end the
		 * run and leave the data alone.
		 */
		zfs_dbgmsg("clonedup: %s: walk finished in phase "
		    "%llu, ending the run",
		    spa_name(dcl->dcl_dp->dp_spa),
		    (u_longlong_t)p->dclp_phase);
		next = DCLN_FINISH;
		break;
	}
	mutex_exit(&dcl->dcl_lock);
	if (spill)
		dsl_clonedup_spill_walk_start(dcl, ride);
	dsl_clonedup_sync_state(dcl, tx);
	return (next);
}

/*
 * The record of the next partition, or of the end of the run, goes
 * out in txg.  A clone in a later txg would reach the disk after the
 * record that covers it.  A batch whose source no writer can reach
 * and a source punch skip the wait for the previous txg, so they can
 * commit ahead of the sync.  Wait until txg reaches the newest one.
 */
boolean_t
dsl_clonedup_apply_done(dsl_clonedup_t *dcl, uint64_t txg)
{
	boolean_t done;

	mutex_enter(&dcl->dcl_lock);
	if (dcl->dcl_apply_txg > txg) {
		mutex_exit(&dcl->dcl_lock);
		return (B_FALSE);
	}
	if (dcl->dcl_phys.dclp_phase == POOL_CLONEDUP_LOAD ||
	    dcl->dcl_phys.dclp_phase == POOL_CLONEDUP_LOOKUP ||
	    dcl->dcl_phys.dclp_phase == POOL_CLONEDUP_TABLE ||
	    dcl->dcl_phys.dclp_phase == POOL_CLONEDUP_PRUNE ||
	    dcl->dcl_phys.dclp_phase == POOL_CLONEDUP_MERGE ||
	    (dcl->dcl_phys.dclp_phase == POOL_CLONEDUP_MATCH &&
	    dcl->dcl_spill_walk)) {
		done = dsl_clonedup_table_done(dcl);
	} else {
		done = dcl->dcl_phys.dclp_phase ==
		    POOL_CLONEDUP_APPLY && (!dcl->dcl_index_active ||
		    (dcl->dcl_nentries == 0 &&
		    avl_is_empty(&dcl->dcl_punch))) &&
		    dcl->dcl_apply_busy == 0;
	}
	mutex_exit(&dcl->dcl_lock);
	return (done);
}

/*
 * Apply phase: verify and clone, in the open-context zthr.
 */

static int zfs_clonedup_apply_enabled = 1;

/* Blocks the apply workers together put in one txg, at most. */
static uint_t zfs_clonedup_apply_blocks_per_txg = 8192;

/*
 * Apply workers.  0 derives one per four cores.  Either way the
 * count is held to DCL_MAX_WORKERS.
 */
static uint_t zfs_clonedup_apply_threads = 0;

/*
 * zfs_clonedup_apply_blocks_per_txg also caps one transaction and one
 * take from the index.  Each clone reserves brt_sync_dirty_est() of
 * sync space, and a small pool cannot reserve that for a whole txg of
 * clones, so dsl_clonedup_batch_max() sizes a transaction from the
 * pool.  DCL_BATCH_MIN keeps the smallest pool making progress, and
 * DCL_GROUP_MAX caps a take.
 */
#define	DCL_BATCH_MIN		64
#define	DCL_GROUP_MAX		1024

/*
 * A destination that is being mounted, unmounted or opened as a
 * volume answers EBUSY for a few ticks.  The open is retried this
 * often, this far apart.
 */
#define	DCL_OPEN_RETRIES	100
#define	DCL_OPEN_RETRY_MS	10

/*
 * Only a try that something outside the apply refuses counts.  The
 * worker waits for a destination that another worker owns or reads
 * as a source, see dsl_clonedup_dst_hold().  A destination that
 * refuses every try stays busy for DCL_BUSY_MS more, and the worker
 * counts its candidates as busy until then without trying again.
 */
#define	DCL_BUSY_MS		1000

/*
 * A verify pass holds the range locks of its pairs from its first
 * lock until it has compared what it read, which includes the time
 * the next pass takes to lock and check its own pairs, and a writer
 * of one of its blocks waits for all of that.  A pass aims to hold
 * its locks for DCL_PASS_MS.  That is the longest the dirty data
 * throttle delays one transaction of zfs_write() by default, see
 * zfs_delay_max_ns, and zfs_write() holds its range lock as a writer
 * meanwhile, so a writer that waits for a pass waits about as long as
 * it could behind another write.  A pass reads at most what the last
 * pass of the run read in DCL_PASS_MS of holding its locks, at the
 * rate it held them at, and at least one pair.  A pass that meets a
 * slower disk than the last one holds its locks longer, and the pass
 * after it is sized down.  A rate counts bytes, and a pass of small
 * blocks spends its time on reads, so DCL_PASS_READS caps the reads
 * of a pass as well.  The check of a pair can read an indirect block
 * for each of its blocks, so once the pass or the one in flight holds
 * a lock, a pair the pass drops at its check counts as the reads it
 * would have made.  Before any pass of the run has unlocked there is
 * no rate, and that cap, half the budget and DCL_PASS_FIRST bound a
 * pass.  The debug wait under a pass's locks does not count toward
 * its time.  A worker that waits for the budget naps
 * DCL_BUDGET_NAP_MS at a time, and one that waits for another
 * thread's range lock DCL_LOCK_NAP_MS at a time.
 */
#define	DCL_PASS_MS		100
#define	DCL_PASS_READS		32
#define	DCL_PASS_FIRST		(32ULL << 20)
#define	DCL_BUDGET_NAP_MS	10
#define	DCL_LOCK_NAP_MS		1

/*
 * Debug: sleep this many ms before queueing a block.  A sleep keeps
 * the value it began with, and ends early once it has lasted as long
 * as a lowered value.
 */
static uint_t zfs_clonedup_apply_txg_delay = 0;

/*
 * Debug: sleep this many ms under a verify pass's locks.  A sleep
 * ends early once it has lasted as long as a lowered value.
 */
static uint_t zfs_clonedup_apply_verify_delay = 0;

/*
 * How long an administrative operation waits for the apply thread to
 * let go of the datasets it holds.  After that the operation goes
 * ahead, and fails with EBUSY if the apply still holds what it
 * needs, as it would if a send or a mount held the dataset.
 */
static uint_t zfs_clonedup_yield_timeout_ms = 10000;

typedef struct dsl_clonedup_group {
	dsl_clonedup_entry_t **g_entries;	/* the caller's */
	uint_t		g_count;
	uint_t		g_max;
	dsl_clonedup_src_t *g_src;	/* from phase two, or NULL */
	const dsl_clonedup_src_t *g_next; /* dcg_next, or NULL */
	uint64_t	g_key;
	uint64_t	g_prop;
	boolean_t	g_counted;	/* the caller counts it */
	boolean_t	g_live;		/* a destination needs work */
	int		g_lost;		/* why it is its own source */
} dsl_clonedup_group_t;

typedef struct dsl_clonedup_stats {
	uint64_t	s_groups;
	uint64_t	s_candidates;
	uint64_t	s_applied;
	uint64_t	s_saved;
	uint64_t	s_saved_snapheld;
	uint64_t	s_stale;
	uint64_t	s_dirty;
	uint64_t	s_differs;
	uint64_t	s_busy;
	uint64_t	s_policy;
	uint64_t	s_other;
	uint64_t	s_freed;	/* f, dsl_clonedup_freed() */
	uint64_t	s_flookups;
} dsl_clonedup_stats_t;

/*
 * What f gains when a real apply in a run that keeps the table takes
 * a pointer to bp's block away: the block's dsize, unless the BRT may
 * share it and its count is not 0, as another pointer holds it then.
 * A lookup that fails gives 0.  Callers look before the apply's tx
 * is assigned and with no range lock held, so the count is the last
 * synced one and never holds the apply's own frees, however soon its
 * txg syncs.  See dsl_clonedup_batch_fsize().
 */
static uint64_t
dsl_clonedup_freed(dsl_clonedup_t *dcl, const blkptr_t *bp,
    dsl_clonedup_stats_t *st)
{
	spa_t *spa = dcl->dcl_dp->dp_spa;
	uint64_t r = 0;

	if (!dsl_clonedup_table_active(dcl))
		return (0);
	if (brt_maybe_exists(spa, bp)) {
		st->s_flookups++;
		if (brt_entry_refcount(spa, bp, &r) != 0 || r != 0)
			return (0);
	}
	return (bp_get_dsize(spa, bp));
}

typedef struct dsl_clonedup_dsinfo {
	uint64_t	di_head;	/* head of the dsl_dir */
	uint64_t	di_mode;	/* clonedup property */
	boolean_t	di_snapshot;
	boolean_t	di_inconsistent;
} dsl_clonedup_dsinfo_t;

/*
 * A dataset's clonedup facts are the same for every candidate in it,
 * and reading them means holding the dataset and walking the dsl_dir
 * chain for the clonedup property, so each worker caches them.  The
 * cache is keyed on the dataset object and emptied when the syncing
 * txg moves, so a property change takes effect within a txg.  In
 * index order every dataset holding a candidate is live at once, so
 * DCL_DSINFO_MAX is a memory bound only; past it the rest is read
 * uncached.
 */
#define	DCL_DSINFO_MAX	4096

typedef struct dsl_clonedup_dscache {
	avl_node_t		dc_node;
	uint64_t		dc_dsobj;
	int			dc_err;
	dsl_clonedup_dsinfo_t	dc_info;
} dsl_clonedup_dscache_t;

static int
dsl_clonedup_dscache_compare(const void *a, const void *b)
{
	const dsl_clonedup_dscache_t *x = a;
	const dsl_clonedup_dscache_t *y = b;

	return (TREE_CMP(x->dc_dsobj, y->dc_dsobj));
}

static void
dsl_clonedup_dscache_vacate(dsl_clonedup_worker_t *w)
{
	dsl_clonedup_dscache_t *c;
	void *cookie = NULL;

	while ((c = avl_destroy_nodes(&w->dcw_dscache,
	    &cookie)) != NULL)
		kmem_free(c, sizeof (*c));
}

static void
dsl_clonedup_dscache_init(dsl_clonedup_worker_t *w)
{
	avl_create(&w->dcw_dscache, dsl_clonedup_dscache_compare,
	    sizeof (dsl_clonedup_dscache_t),
	    offsetof(dsl_clonedup_dscache_t, dc_node));
	w->dcw_dscache_txg = 0;
	w->dcw_dscache_ready = B_TRUE;
	w->dcw_dscache_owner = curthread;
}

static void
dsl_clonedup_dscache_fini(dsl_clonedup_worker_t *w)
{
	if (!w->dcw_dscache_ready)
		return;
	dsl_clonedup_dscache_vacate(w);
	avl_destroy(&w->dcw_dscache);
	w->dcw_dscache_ready = B_FALSE;
	w->dcw_dscache_owner = NULL;
}

/* Does the live bp still name the block the index recorded? */
static boolean_t
dsl_clonedup_bp_matches(const blkptr_t *bp, const dva_t *dva,
    uint64_t birth)
{
	if (BP_IS_HOLE(bp) || BP_IS_EMBEDDED(bp))
		return (B_FALSE);
	return (BP_GET_PHYSICAL_BIRTH(bp) == birth &&
	    DVA_EQUAL(&bp->blk_dva[0], dva));
}

static void
dsl_clonedup_remap_step(uint64_t vdev, uint64_t offset,
    uint64_t size, void *arg)
{
	(void) vdev, (void) offset, (void) size;
	(*(uint_t *)arg)++;
}

/*
 * dbuf_write() remaps every pointer of an indirect block or a dnode
 * block it writes, see dbuf_remap().  So a block on an indirect vdev
 * moves off it when a write next to it syncs, a redirect included,
 * and a paced run finds its later pairs moved.  Whether bp is the
 * block that dva and birth named, moved so.  It is when a copy of
 * bp with dva and birth remaps to bp's DVA[0] and physical birth
 * through one mapping.  A block that the remap takes through two
 * mappings or more had a DVA in between, which a clone may hold and
 * dcp_odva cannot name, see dsl_clonedup_old_cloned().
 * dva can be stale and name a range that the removal never copied.
 * spa_remap_blkptr_stale() reports such a range instead of
 * remapping it.
 */
static boolean_t
dsl_clonedup_bp_remapped(spa_t *spa, const blkptr_t *bp,
    const dva_t *dva, uint64_t birth)
{
	blkptr_t exp = *bp;
	boolean_t moved;
	uint_t steps = 0;
	int err;

	if (BP_IS_HOLE(bp) || BP_IS_EMBEDDED(bp))
		return (B_FALSE);
	exp.blk_dva[0] = *dva;
	BP_SET_PHYSICAL_BIRTH(&exp, birth);
	BP_SET_REWRITE(&exp, 0);
	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	err = spa_remap_blkptr_stale(spa, &exp,
	    dsl_clonedup_remap_step, &steps, &moved);
	spa_config_exit(spa, SCL_VDEV, FTAG);
	return (err == 0 && moved && steps == 1 &&
	    dsl_clonedup_bp_matches(bp, &exp.blk_dva[0],
	    BP_GET_PHYSICAL_BIRTH(&exp)));
}

/*
 * Does bp still name e's block, remapped or not?  *movedp says
 * whether a remap moved it.
 */
static boolean_t
dsl_clonedup_dst_is(dsl_clonedup_t *dcl,
    const dsl_clonedup_entry_t *e, const blkptr_t *bp,
    boolean_t *movedp)
{
	*movedp = B_FALSE;
	if (dsl_clonedup_bp_matches(bp, &e->dce_dva, e->dce_birth))
		return (B_TRUE);
	*movedp = (e->dce_flags & DCE_F_REMOVED) &&
	    dsl_clonedup_bp_remapped(dcl->dcl_dp->dp_spa, bp,
	    &e->dce_dva, e->dce_birth);
	return (*movedp);
}

/*
 * If pd's destination block is on an indirect vdev and has been
 * remapped since pd was queued, make the remapped pointer the one pd
 * expects, and keep the DVA it had in dcp_odva, see
 * dsl_clonedup_old_cloned().  A remap keeps the checksum and
 * BP_GET_BIRTH(), so a pointer without both is another block.  A
 * pair that a remap already moved is left alone.  The caller holds
 * the block's lock.
 */
static void
dsl_clonedup_dst_remap(dsl_clonedup_pend_t *pd)
{
	objset_t *os = zfs_clonedup_dst_objset(pd->dcp_dst);
	spa_t *spa = dmu_objset_spa(os);
	blkptr_t *dexp = &pd->dcp_dbp;
	uint64_t off = pd->dcp_blkid * pd->dcp_blksz;
	blkptr_t bp;
	size_t nb = 1;
	vdev_t *vd;
	boolean_t indirect;

	if (DVA_IS_VALID(&pd->dcp_odva) ||
	    !spa_feature_is_active(spa, SPA_FEATURE_DEVICE_REMOVAL))
		return;
	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	vd = vdev_lookup_top(spa, DVA_GET_VDEV(&dexp->blk_dva[0]));
	indirect = vd != NULL && vd->vdev_ops == &vdev_indirect_ops;
	spa_config_exit(spa, SCL_VDEV, FTAG);
	if (!indirect ||
	    dsl_clonedup_src_in_range(os, pd->dcp_dobject,
	    pd->dcp_blkid, pd->dcp_blksz) != 0 ||
	    dmu_read_l0_bps(os, pd->dcp_dobject, off, pd->dcp_blksz,
	    &bp, &nb) != 0 || nb != 1)
		return;
	if (!zfs_dedupe_bp_same_block(&bp, dexp) &&
	    BP_GET_BIRTH(&bp) == BP_GET_BIRTH(dexp) &&
	    ZIO_CHECKSUM_EQUAL(bp.blk_cksum, dexp->blk_cksum) &&
	    dsl_clonedup_bp_remapped(spa, &bp, &dexp->blk_dva[0],
	    BP_GET_PHYSICAL_BIRTH(dexp))) {
		pd->dcp_odva = dexp->blk_dva[0];
		*dexp = bp;
	}
}

/*
 * How many bytes of verify reads may be outstanding.  This is a
 * scrub's limit, so a clonedup run loads a device no harder than a
 * scrub of the same pool and answers to the same tunables.  The reads
 * count in dcl_verify_inflight, not in spa_scrub_inflight.  A scrub
 * or a resilver that replaces a run can finish before the run's
 * passes in flight land, and a scan that finishes asserts that none
 * of its own reads are out.
 */
static uint64_t
dsl_clonedup_verify_limit(dsl_clonedup_t *dcl)
{
	dsl_scan_t *scn = dcl->dcl_dp->dp_scan;
	uint64_t lim = scn != NULL ? scn->scn_maxinflight_bytes : 0;

	/* dsl_scan_init() sets it at import; this only guards zero */
	return (lim != 0 ? lim : 32ULL << 20);
}

/*
 * A pair whose contents differ either shares only the 64-bit key,
 * cityhash4 of the checksum, which costs a wasted read, or shares the
 * full checksum, which is a collision in the checksum itself.  The
 * second is counted and logged apart, since a match under a checksum
 * strong enough for dedup is cloned without a read.
 */
static void
dsl_clonedup_count_collision(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, const dsl_clonedup_pend_t *pd)
{
	if (!ZIO_CHECKSUM_EQUAL(pd->dcp_sbp.blk_cksum,
	    pd->dcp_dbp.blk_cksum)) {
		DCL_BUMP(dcl, DCK_KEY_COLLISIONS, 1);
		return;
	}
	DCL_BUMP(dcl, DCK_CKSUM_COLLISIONS, 1);
	zfs_dbgmsg("clonedup: checksum collision: objset %llu object "
	    "%llu blkid %llu against objset %llu object %llu blkid "
	    "%llu, checksum %d",
	    (u_longlong_t)w->dcw_batch.dcb_dsobj,
	    (u_longlong_t)pd->dcp_dobject,
	    (u_longlong_t)pd->dcp_blkid,
	    (u_longlong_t)w->dcw_batch.dcb_srcobj,
	    (u_longlong_t)pd->dcp_sobject,
	    (u_longlong_t)pd->dcp_sblkid,
	    (int)BP_GET_CHECKSUM(&pd->dcp_dbp));
}

/* Give the budget back the moment the read lands, as a scrub does. */
static void
dsl_clonedup_verify_done(zio_t *zio)
{
	dsl_clonedup_t *dcl = spa_get_dsl(zio->io_spa)->dp_clonedup;
	int *errp = zio->io_private;

	*errp = zio->io_error;
	mutex_enter(&dcl->dcl_verify_lock);
	ASSERT3U(dcl->dcl_verify_inflight, >=, zio->io_lsize);
	dcl->dcl_verify_inflight -= zio->io_lsize;
	cv_broadcast(&dcl->dcl_verify_cv);
	mutex_exit(&dcl->dcl_verify_lock);
}

/* The reads of one verify pass, issued under one parent zio. */
typedef struct dsl_clonedup_pass {
	zio_t		*dp_pio;
	uint_t		dp_first;
	uint_t		dp_end;
	uint_t		dp_owner;	/* last source read, + 1 */
	uint64_t	dp_bytes;	/* what its reads read */
	hrtime_t	dp_locked;	/* when it first locked */
} dsl_clonedup_pass_t;

/* The most the next pass may read, see DCL_PASS_MS. */
static uint64_t
dsl_clonedup_pass_cap(dsl_clonedup_t *dcl, uint64_t limit)
{
	uint64_t cap = MAX(1, limit / 2);
	uint64_t rate = atomic_load_64(&dcl->dcl_pass_rate);

	if (rate != 0)
		cap = MIN(cap, rate * DCL_PASS_MS);
	else
		cap = MIN(cap, DCL_PASS_FIRST);
	return (MAX(1, cap));
}

/* Keep the rate a pass held its locks at, in bytes per ms. */
static void
dsl_clonedup_pass_timed(dsl_clonedup_t *dcl,
    const dsl_clonedup_pass_t *ps)
{
	hrtime_t took = MAX(1, gethrtime() - ps->dp_locked);

	if (ps->dp_bytes == 0)
		return;
	atomic_store_64(&dcl->dcl_pass_rate,
	    MAX(1, ps->dp_bytes * MSEC2NSEC(1) / took));
}

/*
 * Take bytes of the budget for a pass before the pass locks anything,
 * so no range lock is held while the budget is short.  B_FALSE says
 * that it is short, now or, with wait, after a nap of up to
 * DCL_BUDGET_NAP_MS.
 */
static boolean_t
dsl_clonedup_verify_reserve(dsl_clonedup_t *dcl, uint64_t bytes,
    uint64_t limit, boolean_t wait)
{
	kmutex_t *lock = &dcl->dcl_verify_lock;
	kcondvar_t *cv = &dcl->dcl_verify_cv;
	uint64_t *inflight = &dcl->dcl_verify_inflight;
	boolean_t ok;

	mutex_enter(lock);
	if (*inflight + bytes > limit && wait) {
		(void) cv_timedwait(cv, lock, ddi_get_lbolt() +
		    MAX(1, MSEC_TO_TICK(DCL_BUDGET_NAP_MS)));
	}
	ok = *inflight + bytes <= limit;
	if (ok)
		*inflight += bytes;
	mutex_exit(lock);
	return (ok);
}

/*
 * A pass that reserved bytes reads used of them.  What it does not
 * read goes back.  A first pair larger than the reservation is read
 * whole, as a scrub sends a large block whole, and counts in full.
 */
static void
dsl_clonedup_verify_settle(dsl_clonedup_t *dcl, uint64_t bytes,
    uint64_t used)
{
	kmutex_t *lock = &dcl->dcl_verify_lock;
	kcondvar_t *cv = &dcl->dcl_verify_cv;
	uint64_t *inflight = &dcl->dcl_verify_inflight;

	mutex_enter(lock);
	ASSERT3U(*inflight, >=, bytes);
	*inflight = *inflight - bytes + used;
	if (used < bytes)
		cv_broadcast(cv);
	mutex_exit(lock);
}

/*
 * One read, the shape scan_exec_io() uses: raw abd, no ARC.  It is
 * issued in open context, so it leaves out ZIO_FLAG_SCAN_THREAD.  A
 * mirror or raidz repair write would inherit that flag, and
 * vdev_stat_update() takes a write that carries it for a scan's
 * repair, issued in syncing context.
 *
 * The read is an ordinary one, so the vdev counters, the ereports
 * and the error log see a bad copy it meets, even one that a mirror
 * then repairs.  Nothing can free either block of a pair while its
 * read is out.  The pass holds a file's range lock as a reader, which
 * keeps writers off its block, and the apply owns a dataset that
 * nothing has mounted or open.  zfs set volsize frees a volume's
 * blocks under their range lock, see zvol_update_volsize().  A
 * source in another dataset is long held, which keeps a destroy or a
 * rollback off it, and while the reads of a batch are out
 * dmu_objset_own() refuses to mount or open a head that the batch
 * reads with no range lock, see dsl_clonedup_window_open().  A
 * closed volume that GEOM can taste gets no window, and the pass
 * holds its range lock instead, see zfs_clonedup_src_ref().
 */
static void
dsl_clonedup_verify_read(dsl_clonedup_t *dcl, zio_t *pio,
    const blkptr_t *bp, uint64_t object, uint64_t blkid,
    uint64_t dsobj, abd_t **abdp, int *errp)
{
	int zf = ZIO_FLAG_CANFAIL | ZIO_FLAG_RAW_COMPRESS;
	spa_t *spa = dcl->dcl_dp->dp_spa;
	uint64_t size = BP_GET_PSIZE(bp);
	zbookmark_phys_t zb;

	*abdp = abd_alloc_for_io(size, B_FALSE);
	*errp = 0;
	DCL_BUMP(dcl, DCK_VERIFY_READS, 1);
	DCL_BUMP(dcl, DCK_VERIFY_BYTES, size);
	SET_BOOKMARK(&zb, dsobj, object, 0, blkid);
	zio_nowait(zio_read(pio, spa, bp, *abdp, size,
	    dsl_clonedup_verify_done, errp, ZIO_PRIORITY_SCRUB, zf,
	    &zb));
}

/*
 * Whether a block's checksum is the one it would have if it held only
 * zeros.  The checksum of a compressed block covers the compressed
 * bytes, and an encrypted block's checksum holds part of its MAC, so
 * neither one qualifies.  All-zero data of one size has one checksum
 * under one function and byte order.  Each worker computes it as
 * zio_checksum_compute() would, with the pool's salt, and keeps the
 * last few it needed.  Under any function, a mismatch proves the
 * block holds more than zeros.
 */
static boolean_t
dsl_clonedup_bp_zero_cksum(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, const blkptr_t *bp)
{
	enum zio_checksum ck = BP_GET_CHECKSUM(bp);
	zio_checksum_info_t *ci = &zio_checksum_table[ck];
	uint64_t size = BP_GET_PSIZE(bp);
	int bswap = BP_SHOULD_BYTESWAP(bp);
	dsl_clonedup_zcksum_t *z;
	void *tmpl = NULL;
	abd_t *abd;

	if (BP_GET_COMPRESS(bp) != ZIO_COMPRESS_OFF ||
	    BP_USES_CRYPT(bp))
		return (B_FALSE);
	for (uint_t i = 0; i < DCL_ZCKSUM_SLOTS; i++) {
		z = &w->dcw_zcksum[i];
		if (z->dcz_size == size && z->dcz_func == ck &&
		    z->dcz_bswap == bswap)
			return (ZIO_CHECKSUM_EQUAL(z->dcz_cksum,
			    bp->blk_cksum));
	}

	z = &w->dcw_zcksum[w->dcw_zcksum_next];
	w->dcw_zcksum_next = (w->dcw_zcksum_next + 1) %
	    DCL_ZCKSUM_SLOTS;
	if (ci->ci_tmpl_init != NULL)
		tmpl = ci->ci_tmpl_init(
		    &dcl->dcl_dp->dp_spa->spa_cksum_salt);
	abd = abd_get_zeros(size);
	ci->ci_func[bswap](abd, size, tmpl, &z->dcz_cksum);
	abd_free(abd);
	if (tmpl != NULL)
		ci->ci_tmpl_free(tmpl);
	z->dcz_size = size;
	z->dcz_func = ck;
	z->dcz_bswap = bswap;
	return (ZIO_CHECKSUM_EQUAL(z->dcz_cksum, bp->blk_cksum));
}

/*
 * Whether a block holds only zeros, judged by its checksum.  Only a
 * checksum strong enough for dedup is believed.
 */
static boolean_t
dsl_clonedup_bp_zero(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    const blkptr_t *bp)
{
	enum zio_checksum ck = BP_GET_CHECKSUM(bp);

	if (!(zio_checksum_table[ck].ci_flags &
	    ZCHECKSUM_FLAG_DEDUP))
		return (B_FALSE);
	return (dsl_clonedup_bp_zero_cksum(dcl, w, bp));
}

/*
 * A verify read failed, and ZFS has counted the error and logged it
 * as it does for any read.  Check both block pointers of the pair
 * again, with zfs_clonedup_src_validate(), under the locks the pass
 * still holds.  A pair with a block that moved is stale, one with
 * changes not yet synced is dirty, and any other is other.
 */
static void
dsl_clonedup_verify_failed(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, dsl_clonedup_pend_t *pd,
    dsl_clonedup_stats_t *st)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	zfs_clonedup_dst_t *dst = pd->dcp_dst;
	zfs_clonedup_result_t sres;
	zfs_clonedup_result_t dres;
	blkptr_t bp;

	(void) zfs_clonedup_src_validate(b->dcb_sos, pd->dcp_sobject,
	    pd->dcp_sblkid, &pd->dcp_sbp, &bp, &sres);
	(void) zfs_clonedup_src_validate(zfs_clonedup_dst_objset(dst),
	    zfs_clonedup_dst_object(dst), pd->dcp_blkid, &pd->dcp_dbp,
	    &bp, &dres);
	if (sres == ZCR_SRC_STALE || dres == ZCR_SRC_STALE) {
		st->s_stale++;
		DCL_BUMP(dcl, DCK_VERIFY_RECHECK_STALE, 1);
	} else if (sres == ZCR_SRC_DIRTY || dres == ZCR_SRC_DIRTY) {
		st->s_dirty++;
		DCL_BUMP(dcl, DCK_VERIFY_RECHECK_DIRTY, 1);
	} else {
		st->s_other++;
		DCL_BUMP(dcl, DCK_VERIFY_RECHECK_OTHER, 1);
	}
}

static void
dsl_clonedup_verify_one(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    dsl_clonedup_pend_t *pd, abd_t *sabd, int serr,
    dsl_clonedup_stats_t *st)
{
	uint64_t size = BP_GET_PSIZE(&pd->dcp_dbp);

	/*
	 * dsl_clonedup_verify_issue() gave every pend of the pass a
	 * buffer, and the pass's first pend the source read.
	 */
	ASSERT3P(sabd, !=, NULL);
	ASSERT3P(pd->dcp_dabd, !=, NULL);
	if (serr != 0 || pd->dcp_derr != 0) {
		dsl_clonedup_verify_failed(dcl, w, pd, st);
		pd->dcp_drop = B_TRUE;
	} else if (BP_GET_PSIZE(&pd->dcp_sbp) != size ||
	    BP_GET_LSIZE(&pd->dcp_sbp) !=
	    BP_GET_LSIZE(&pd->dcp_dbp) ||
	    abd_cmp(sabd, pd->dcp_dabd) != 0) {
		st->s_differs++;
		dsl_clonedup_count_collision(dcl, w, pd);
		pd->dcp_drop = B_TRUE;
	} else if (BP_GET_COMPRESS(&pd->dcp_dbp) ==
	    ZIO_COMPRESS_OFF &&
	    abd_cmp_zero(pd->dcp_dabd, size) == 0) {
		/*
		 * An all-zero block is the most common duplicate.  A
		 * hole frees it outright and adds no reference to an
		 * entry a scrub would then read once per reference.
		 */
		pd->dcp_punch = B_TRUE;
	}
	if (!pd->dcp_punch)
		pd->dcp_src_punch = B_FALSE;
}

/*
 * The compare never reads a trusted pair, so the pair's checksum
 * decides whether it holds zeros.  The flush then punches it as it
 * punches a pair the compare found to be zero.
 */
static void
dsl_clonedup_verify_trusted(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, dsl_clonedup_pend_t *pd)
{
	if (dsl_clonedup_bp_zero(dcl, w, &pd->dcp_dbp))
		pd->dcp_punch = B_TRUE;
	if (!pd->dcp_punch)
		pd->dcp_src_punch = B_FALSE;
}

/* Count a pair left out for err, or for res with err 0. */
static void
dsl_clonedup_count_skip(dsl_clonedup_stats_t *st, int err,
    zfs_clonedup_result_t res)
{
	if (err == EPERM || err == EROFS)
		st->s_policy++;
	else if (err != 0)
		st->s_other++;
	else if (res == ZCR_SRC_STALE || res == ZCR_DST_STALE)
		st->s_stale++;
	else if (res == ZCR_SRC_DIRTY || res == ZCR_DST_DIRTY)
		st->s_dirty++;
	else
		st->s_other++;
}

/*
 * Lock one pair for its verify reads, as a reader: the destination's
 * block, and the source's when this pair reads the source for the
 * pass.  Then check that both blocks are still the ones the pair
 * names.  A pair whose blocks moved, or that has run into a policy
 * since it was queued, is counted and dropped here, before anything
 * reads the space it named.  EAGAIN is a lock somebody else holds, or
 * one of a file or volume that a writer waits for, with nothing
 * taken, and *srcp says whether it is the source's.  So a writer
 * waits only for the locks that were held when it began to wait.
 */
static int
dsl_clonedup_verify_lock(dsl_clonedup_worker_t *w,
    dsl_clonedup_pend_t *pd, boolean_t newsrc, boolean_t *srcp,
    dsl_clonedup_stats_t *st)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	zfs_clonedup_result_t res;
	blkptr_t bp;
	int err;

	*srcp = B_FALSE;
	err = zfs_clonedup_dst_lock(pd->dcp_dst, pd->dcp_blkid,
	    pd->dcp_blksz, B_FALSE, &pd->dcp_lock);
	if (err == 0 && zfs_clonedup_dst_write_waiting(pd->dcp_dst)) {
		zfs_clonedup_dst_unlock(pd->dcp_lock);
		pd->dcp_lock = NULL;
		err = SET_ERROR(EAGAIN);
	}
	if (err != 0)
		return (err);
	if (newsrc && (zfs_clonedup_src_lock(pd->dcp_sref) != 0 ||
	    zfs_clonedup_src_write_waiting(pd->dcp_sref))) {
		zfs_clonedup_src_unlock(pd->dcp_sref);
		zfs_clonedup_dst_unlock(pd->dcp_lock);
		pd->dcp_lock = NULL;
		*srcp = B_TRUE;
		return (SET_ERROR(EAGAIN));
	}
	dsl_clonedup_dst_remap(pd);
	err = zfs_clonedup_dst_check(pd->dcp_dst, pd->dcp_blkid,
	    &pd->dcp_dbp, B_TRUE, &res);
	if (err == 0 && res == ZCR_QUEUED && newsrc) {
		err = zfs_clonedup_src_validate(b->dcb_sos,
		    pd->dcp_sobject, pd->dcp_sblkid, &pd->dcp_sbp,
		    &bp, &res);
		if (err == 0 && res == ZCR_APPLIED)
			res = ZCR_QUEUED;
	}
	if (err == 0 && res == ZCR_QUEUED)
		return (0);
	dsl_clonedup_count_skip(st, err, res);
	zfs_clonedup_dst_unlock(pd->dcp_lock);
	pd->dcp_lock = NULL;
	if (newsrc)
		zfs_clonedup_src_unlock(pd->dcp_sref);
	pd->dcp_drop = B_TRUE;
	return (0);
}

/*
 * Lock and issue one pass, with cap bytes of the budget reserved for
 * it, and return where the next one starts.  Every pair of the pass
 * is locked and checked before the first read goes out, and the
 * budget the pass does not use goes back then.  A pair whose lock
 * somebody else holds, or whose file or volume a writer waits for,
 * ends the pass before it, with *stallp set and *srcp saying which
 * lock it was, see dsl_clonedup_verify_lock().  So does a pair whose
 * source other, the pass still in flight, holds, so that a writer of
 * that source waits for one pass.  A pair whose source a writer
 * waited for while an earlier pass held it, the source of pend
 * wsrc - 1, is busy, so that no later pass of this batch takes the
 * block again.  A pair dropped at its check counts toward
 * DCL_PASS_READS once this pass or other holds a lock.  The debug
 * wait counts toward neither pass's time.
 */
static uint_t
dsl_clonedup_verify_issue(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, uint_t i, uint_t n, uint64_t cap,
    uint_t wsrc, dsl_clonedup_pass_t *other,
    dsl_clonedup_pass_t *ps, boolean_t *stallp, boolean_t *srcp,
    dsl_clonedup_stats_t *st)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	spa_t *spa = dcl->dcl_dp->dp_spa;
	dsl_clonedup_pend_t *owner = NULL;
	const dsl_clonedup_pend_t *busy = NULL;
	const dsl_clonedup_pend_t *wanted = NULL;
	uint64_t held = 0;
	uint_t reads = 0;

	if (other != NULL && other->dp_owner != 0)
		busy = &b->dcb_pend[other->dp_owner - 1];
	if (wsrc != 0)
		wanted = &b->dcb_pend[wsrc - 1];
	ps->dp_pio = zio_root(spa, NULL, NULL, ZIO_FLAG_CANFAIL);
	ps->dp_first = i;
	ps->dp_bytes = 0;
	ps->dp_locked = gethrtime();
	for (; i < n; i++) {
		dsl_clonedup_pend_t *pd = &b->dcb_pend[i];
		boolean_t newsrc;
		uint64_t need;

		pd->dcp_sabd = pd->dcp_dabd = NULL;
		pd->dcp_sowner = B_FALSE;
		pd->dcp_locked = B_FALSE;
		pd->dcp_serr = pd->dcp_derr = 0;
		if (pd->dcp_trusted || pd->dcp_drop)
			continue;
		newsrc = owner == NULL ||
		    !zfs_dedupe_bp_same_block(&pd->dcp_sbp,
		    &owner->dcp_sbp);
		if (newsrc && busy != NULL &&
		    pd->dcp_sobject == busy->dcp_sobject &&
		    pd->dcp_sblkid == busy->dcp_sblkid)
			break;
		if (newsrc && wanted != NULL &&
		    pd->dcp_sobject == wanted->dcp_sobject &&
		    pd->dcp_sblkid == wanted->dcp_sblkid) {
			pd->dcp_drop = B_TRUE;
			st->s_busy++;
			continue;
		}
		need = BP_GET_PSIZE(&pd->dcp_dbp);
		if (newsrc)
			need += BP_GET_PSIZE(&pd->dcp_sbp);
		if (held != 0 && held + need > cap)
			break;
		if ((held != 0 || busy != NULL) &&
		    reads + 1 + newsrc > DCL_PASS_READS)
			break;
		if (dsl_clonedup_verify_lock(w, pd, newsrc, srcp,
		    st) != 0) {
			*stallp = B_TRUE;
			break;
		}
		if (!pd->dcp_drop || held != 0 || busy != NULL)
			reads += 1 + newsrc;
		if (pd->dcp_drop)
			continue;
		held += need;
		pd->dcp_locked = B_TRUE;
		pd->dcp_sowner = newsrc;
		if (newsrc)
			owner = pd;
	}
	ps->dp_end = i;
	ps->dp_owner = owner != NULL ?
	    (uint_t)(owner - b->dcb_pend) + 1 : 0;
	dsl_clonedup_verify_settle(dcl, cap, held);
	if (owner == NULL)
		return (i);

	DCL_BUMP(dcl, DCK_VERIFY_PASSES, 1);
	if (zfs_clonedup_apply_verify_delay != 0) {
		hrtime_t t = gethrtime();
		clock_t nap = MAX(1, MSEC_TO_TICK(DCL_BUDGET_NAP_MS));

		while (gethrtime() - t <
		    MSEC2NSEC(zfs_clonedup_apply_verify_delay))
			delay(nap);
		t = gethrtime() - t;
		ps->dp_locked += t;
		if (other != NULL)
			other->dp_locked += t;
	}
	ps->dp_bytes = held;
	for (uint_t j = ps->dp_first; j < ps->dp_end; j++) {
		dsl_clonedup_pend_t *pd = &b->dcb_pend[j];

		if (!pd->dcp_locked)
			continue;
		if (pd->dcp_sowner) {
			dsl_clonedup_verify_read(dcl, ps->dp_pio,
			    &pd->dcp_sbp, pd->dcp_sobject,
			    pd->dcp_sblkid, b->dcb_srcobj,
			    &pd->dcp_sabd, &pd->dcp_serr);
		}
		dsl_clonedup_verify_read(dcl, ps->dp_pio,
		    &pd->dcp_dbp, pd->dcp_dobject,
		    pd->dcp_blkid, b->dcb_dsobj,
		    &pd->dcp_dabd, &pd->dcp_derr);
	}
	return (i);
}

/*
 * Wait for one pass to land, compare everything it read, let go of
 * its locks and keep the rate it held them at.  A source whose lock a
 * writer waited for meanwhile goes in *wsrcp, see
 * dsl_clonedup_verify_issue().
 */
static void
dsl_clonedup_verify_reap(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, dsl_clonedup_pass_t *ps, uint_t *wsrcp,
    dsl_clonedup_stats_t *st)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	abd_t *sabd = NULL;
	int serr = 0;

	(void) zio_wait(ps->dp_pio);
	ps->dp_pio = NULL;

	for (uint_t j = ps->dp_first; j < ps->dp_end; j++) {
		dsl_clonedup_pend_t *pd = &b->dcb_pend[j];

		if (!pd->dcp_locked)
			continue;
		if (pd->dcp_sowner) {
			if (sabd != NULL)
				abd_free(sabd);
			sabd = pd->dcp_sabd;
			serr = pd->dcp_serr;
		}
		dsl_clonedup_verify_one(dcl, w, pd, sabd, serr, st);
		abd_free(pd->dcp_dabd);
		pd->dcp_dabd = NULL;
	}
	if (sabd != NULL)
		abd_free(sabd);
	for (uint_t j = ps->dp_first; j < ps->dp_end; j++) {
		dsl_clonedup_pend_t *pd = &b->dcb_pend[j];

		if (!pd->dcp_locked)
			continue;
		zfs_clonedup_dst_unlock(pd->dcp_lock);
		pd->dcp_lock = NULL;
		if (pd->dcp_sowner &&
		    zfs_clonedup_src_unlock_wanted(pd->dcp_sref))
			*wsrcp = j + 1;
		pd->dcp_locked = B_FALSE;
	}
	dsl_clonedup_pass_timed(dcl, ps);
}

/*
 * Every verify read of the batch is out, or none will be: leave every
 * pair that still needs one as busy.
 */
static void
dsl_clonedup_verify_busy(dsl_clonedup_worker_t *w, uint_t i,
    dsl_clonedup_stats_t *st)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;

	for (; i < b->dcb_count; i++) {
		dsl_clonedup_pend_t *pd = &b->dcb_pend[i];

		if (!pd->dcp_trusted && !pd->dcp_drop) {
			pd->dcp_drop = B_TRUE;
			st->s_busy++;
		}
	}
}

/*
 * A verify read of a source in a dataset nobody else owns needs the
 * dataset to stay unowned until the read lands, since no range lock
 * keeps writers off the block.  The worker publishes the dataset as
 * its window while the reads of a batch are out, and dmu_objset_own()
 * refuses it meanwhile, see dsl_clonedup_src_held().  An owner that
 * was refused marks the dataset wanted, and no window opens on it
 * again until the mark lapses, and dsl_clonedup_window_open() returns
 * B_FALSE meanwhile.  Each dataset has a mark of its own.
 */
static dsl_clonedup_want_t *
dsl_clonedup_want_find(dsl_clonedup_t *dcl, uint64_t dsobj,
    int64_t now)
{
	dsl_clonedup_want_t *wt;
	dsl_clonedup_want_t *next;

	ASSERT(MUTEX_HELD(&dcl->dcl_yield_lock));
	for (wt = list_head(&dcl->dcl_wants); wt != NULL; wt = next) {
		next = list_next(&dcl->dcl_wants, wt);
		if (now >= wt->dcy_lease) {
			list_remove(&dcl->dcl_wants, wt);
			kmem_free(wt, sizeof (*wt));
		} else if (wt->dcy_dsobj == dsobj) {
			return (wt);
		}
	}
	return (NULL);
}

static boolean_t
dsl_clonedup_window_wanted(dsl_clonedup_t *dcl, uint64_t dsobj)
{
	return (dsl_clonedup_want_find(dcl, dsobj,
	    ddi_get_lbolt64()) != NULL);
}

static boolean_t
dsl_clonedup_window_open(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, uint64_t dsobj)
{
	boolean_t ok;

	mutex_enter(&dcl->dcl_yield_lock);
	ok = !dsl_clonedup_window_wanted(dcl, dsobj);
	if (ok)
		w->dcw_window = dsobj;
	mutex_exit(&dcl->dcl_yield_lock);
	return (ok);
}

static void
dsl_clonedup_window_close(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w)
{
	if (w->dcw_window == 0)
		return;
	mutex_enter(&dcl->dcl_yield_lock);
	w->dcw_window = 0;
	mutex_exit(&dcl->dcl_yield_lock);
}

/*
 * Another worker must not own a source that a batch reads with no
 * owner, so the first such pair of a batch publishes the dataset
 * until the batch is done, see dsl_clonedup_dst_hold().  A worker
 * that holds the dataset as a destination, or is taking it, makes
 * this B_FALSE, and the caller waits for that worker instead.  Both
 * sides look and publish under dcl_yield_lock, so one of them always
 * sees the other.
 */
static boolean_t
dsl_clonedup_read_begin(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, uint64_t dsobj)
{
	boolean_t ok = B_TRUE;

	mutex_enter(&dcl->dcl_yield_lock);
	for (uint_t i = 0; i < dcl->dcl_nworkers; i++) {
		dsl_clonedup_worker_t *o = dcl->dcl_workers[i];

		if (o != NULL && o != w && o->dcw_held_dst == dsobj)
			ok = B_FALSE;
	}
	if (ok)
		w->dcw_queued_src = dsobj;
	mutex_exit(&dcl->dcl_yield_lock);
	return (ok);
}

static void
dsl_clonedup_read_end(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w)
{
	if (w->dcw_queued_src == 0)
		return;
	mutex_enter(&dcl->dcl_yield_lock);
	w->dcw_queued_src = 0;
	mutex_exit(&dcl->dcl_yield_lock);
}

/*
 * Open the batch's window, at its start or after a wait with nothing
 * locked or read, and check that nobody has taken the dataset in the
 * meantime.  B_FALSE leaves the window closed.
 */
static boolean_t
dsl_clonedup_window_reopen(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;

	if (!dsl_clonedup_window_open(dcl, w, b->dcb_srcobj))
		return (B_FALSE);
	if (zfs_clonedup_src_unowned(b->dcb_sos))
		return (B_TRUE);
	dsl_clonedup_window_close(dcl, w);
	return (B_FALSE);
}

static boolean_t dsl_clonedup_let_go(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w);
static boolean_t dsl_clonedup_stop(dsl_clonedup_t *dcl,
    zthr_t *zthr);
static boolean_t dsl_clonedup_stale(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w);

/*
 * Whether the verify must stop before its next pass: an owner wants
 * the source that the worker reads unowned, the worker has to let go
 * of what it holds, see dsl_clonedup_let_go(), or its run has ended.
 */
static boolean_t
dsl_clonedup_verify_stop(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	boolean_t wanted = B_FALSE;

	if (b->dcb_window) {
		mutex_enter(&dcl->dcl_yield_lock);
		wanted = dsl_clonedup_window_wanted(dcl,
		    b->dcb_srcobj);
		mutex_exit(&dcl->dcl_yield_lock);
	}
	return (wanted || dsl_clonedup_let_go(dcl, w) ||
	    dsl_clonedup_stale(dcl, w));
}

/*
 * Wait for bytes of the budget with nothing locked, a nap at a time,
 * and give up once the verify must stop or the run ends.
 */
static boolean_t
dsl_clonedup_verify_wait(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, uint64_t bytes, uint64_t limit)
{
	while (!dsl_clonedup_verify_reserve(dcl, bytes, limit,
	    B_TRUE)) {
		if (dsl_clonedup_verify_stop(dcl, w) ||
		    atomic_load_32(&dcl->dcl_apply_stop))
			return (B_FALSE);
	}
	return (B_TRUE);
}

/*
 * The objects of one side of a batch whose writer outlasted the
 * verify's wait.  Past DCL_SLOW_MAX, a further one costs a wait
 * per pair.
 */
#define	DCL_SLOW_MAX	8

static boolean_t
dsl_clonedup_slow_has(const uint64_t *slow, uint_t n, uint64_t obj)
{
	for (uint_t i = 0; i < n; i++) {
		if (slow[i] == obj)
			return (B_TRUE);
	}
	return (B_FALSE);
}

/*
 * One nap of a worker that waits for another thread's range lock with
 * nothing locked.  B_FALSE says that the worker must let go instead,
 * see dsl_clonedup_let_go(), or that the run stops, see
 * dsl_clonedup_stop(), which also covers a cancelled apply thread and
 * a signal to a receive's thread.
 */
static boolean_t
dsl_clonedup_lock_nap(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w)
{
	if (dsl_clonedup_let_go(dcl, w) ||
	    dsl_clonedup_stop(dcl, dcl->dcl_zthr))
		return (B_FALSE);
	zfs_sleep_until(gethrtime() + MSEC2NSEC(DCL_LOCK_NAP_MS));
	return (B_TRUE);
}

/*
 * Wait for whoever holds the lock of a destination block that a
 * commit found taken, a nap at a time, for DCL_PASS_MS at most.  A
 * commit only tries the lock, and a try leaves no mark that makes
 * new readers queue behind it, so readers that overlap can keep the
 * block for as long as they keep coming.  EBUSY says that the wait
 * ran out, and EINTR that the worker must let go, see
 * dsl_clonedup_lock_nap().
 */
int
dsl_clonedup_lock_wait(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    zfs_clonedup_dst_t *dst, uint64_t blkid, uint64_t blksz,
    boolean_t writer)
{
	hrtime_t end = gethrtime() + MSEC2NSEC(DCL_PASS_MS);

	while (!zfs_clonedup_dst_lock_free(dst, blkid, blksz,
	    writer)) {
		if (gethrtime() >= end)
			return (SET_ERROR(EBUSY));
		if (!dsl_clonedup_lock_nap(dcl, w))
			return (SET_ERROR(EINTR));
	}
	return (0);
}

/*
 * Whether a clone in a txg after tx's references bp, the block that
 * a commit in tx is about to free.  The commit asks once it holds
 * the block's range lock.  A clone that read the block under that
 * lock assigned its own transaction and put its reference in the
 * BRT's pending trees before it let go.  While tx's txg is the open
 * one, the clone's txg is that or an earlier one, and
 * brt_pending_apply() counts the reference before our txg frees the
 * block.  Once our txg has closed, the open txg is the next one, as
 * tx keeps ours from finishing its quiesce, and a clone there shows
 * in that txg's pending trees.  The first time this finds our txg
 * closed, it sets *closedp and writes a dbgmsg.
 */
boolean_t
dsl_clonedup_tx_late(dmu_tx_t *tx, const blkptr_t *bp,
    boolean_t *closedp)
{
	dsl_pool_t *dp = dmu_tx_pool(tx);
	uint64_t txg = dmu_tx_get_txg(tx);

	if (atomic_load_64(&dp->dp_tx.tx_open_txg) == txg)
		return (B_FALSE);
	if (!*closedp) {
		zfs_dbgmsg("clonedup: txg %llu is no longer open "
		    "under a destination's lock", (u_longlong_t)txg);
		*closedp = B_TRUE;
	}
	if (!brt_pending_in_txg(dp->dp_spa, bp, txg + 1))
		return (B_FALSE);
	zfs_dbgmsg("clonedup: a clone in txg %llu references a block "
	    "that txg %llu frees", (u_longlong_t)(txg + 1),
	    (u_longlong_t)txg);
	return (B_TRUE);
}

/*
 * Whether a clone references pd's block under dcp_odva, the DVA it
 * had before a remap moved it.  The commit in tx frees the block
 * under the new DVA, and the BRT does not count that clone there.
 * The block had no other DVA since the walk, because a remap
 * through more than one mapping never matches, see
 * dsl_clonedup_bp_remapped().
 *
 * A clone reads its source's pointer first and assigns later, so
 * the remap does not bound the clone's txg.  The lock does.
 * zfs_clone_range() and zvol_clone_range() hold the source's range
 * lock as a reader from the read to their commit, and the commit
 * here holds the block's lock as a writer.  So a clone that read
 * the old DVA has committed, in a txg no later than the open one,
 * and tx keeps the open txg at tx's or the next.  No clone reads
 * an owned destination, and one from before the apply took it
 * finished first.  The commit runs once the txg before tx's has
 * begun to sync, see dsl_clonedup_batch_flush(), and spa_sync()
 * runs brt_pending_apply() before it sets spa_syncing_txg, so
 * brt_maybe_exists() sees a clone in that txg or an earlier one.
 * A clone in tx's txg or the next is in that txg's pending tree.
 * A dry run holds no tx and looks in the BRT alone.
 */
static boolean_t
dsl_clonedup_old_cloned(dmu_tx_t *tx, const dsl_clonedup_pend_t *pd)
{
	objset_t *os = zfs_clonedup_dst_objset(pd->dcp_dst);
	spa_t *spa = dmu_objset_spa(os);
	blkptr_t obp = pd->dcp_dbp;
	uint64_t txg;

	if (!DVA_IS_VALID(&pd->dcp_odva))
		return (B_FALSE);
	obp.blk_dva[0] = pd->dcp_odva;
	if (brt_maybe_exists(spa, &obp))
		return (B_TRUE);
	if (tx == NULL)
		return (B_FALSE);
	txg = dmu_tx_get_txg(tx);
	return (brt_pending_in_txg(spa, &obp, txg) ||
	    brt_pending_in_txg(spa, &obp, txg + 1));
}

/*
 * Wait for whoever holds the lock that the verify of pd found taken,
 * the source's with src set, a nap at a time.  Wait also for the
 * writers that wait for a range of that file or volume, among them a
 * writer that the passes woke as they let go and that has yet to run,
 * but for no more than DCL_PASS_MS, since such a writer may wait for
 * somebody else.  EBUSY says that a writer still waits then, and
 * EINTR that the worker must let go, see dsl_clonedup_lock_nap().
 */
static int
dsl_clonedup_verify_lock_wait(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, dsl_clonedup_pend_t *pd, boolean_t src)
{
	hrtime_t end = gethrtime() + MSEC2NSEC(DCL_PASS_MS);
	zfs_clonedup_dst_t *dst = pd->dcp_dst;
	void *sref = pd->dcp_sref;
	boolean_t ok, wanted;

	for (;;) {
		if (src) {
			ok = zfs_clonedup_src_lock_free(sref);
			wanted = zfs_clonedup_src_write_waiting(sref);
		} else {
			ok = zfs_clonedup_dst_lock_free(dst,
			    pd->dcp_blkid, pd->dcp_blksz, B_FALSE);
			wanted = zfs_clonedup_dst_write_waiting(dst);
		}
		if (ok && !wanted)
			return (0);
		if (ok && gethrtime() >= end)
			return (SET_ERROR(EBUSY));
		if (!dsl_clonedup_lock_nap(dcl, w))
			return (SET_ERROR(EINTR));
	}
}

/*
 * Compare every queued pair.  Reads go out at scrub priority and
 * count against a budget as large as a scrub's, see
 * dsl_clonedup_verify_limit().  A pass reserves its share of
 * the budget before it locks anything, and takes no more than
 * dsl_clonedup_pass_cap() allows, see DCL_PASS_MS.  Two passes are
 * kept in flight, so the disk has work while the compare runs and the
 * compare has work while the reads land.  A group's copies share one
 * source read: the index hands them out together, so the previous
 * pend's buffer serves until the source changes.
 *
 * A pass holds the range locks of its pairs as a reader from its
 * first lock until it has compared them, so a reader of those blocks
 * never waits for it.  No pass takes a lock of a file or volume while
 * a writer waits for a range of it, so a writer waits only for the
 * passes that held a lock there when it began to wait, which
 * DCL_PASS_MS aims to bound.  When a pair's
 * lock is taken, or a writer waits, the pass ends before the pair.
 * Once every pass in flight has landed, and the worker holds no range
 * lock, it waits for the holder and the writer, see
 * dsl_clonedup_verify_lock_wait(), and starts the next pass at that
 * pair.  A pair that finds its lock taken a second time is busy, and
 * so is a pair whose writer still waits when that wait runs out.
 * Such a writer costs the batch that one wait: every later pair whose
 * pass ends at the same file or volume is busy at once.  A
 * source in a dataset nobody owns has no range lock, and the worker's
 * verify window keeps owners off the dataset instead.  The window is
 * closed while the worker waits for a holder or for the budget.  An
 * owner that wants the dataset gets it once the passes in flight
 * land, and so does a yield, see dsl_clonedup_let_go(), which also
 * ends a wait for the budget or for a lock.  The pairs left over are
 * busy.
 */
static void
dsl_clonedup_batch_verify(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, dsl_clonedup_stats_t *st)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	uint64_t limit = dsl_clonedup_verify_limit(dcl);
	uint64_t cap;
	uint_t n = b->dcb_count;
	uint_t i = 0;
	uint_t keep = 0;
	uint_t wsrc = 0;
	dsl_clonedup_pass_t ps[2];
	boolean_t stall = B_FALSE;
	boolean_t src = B_FALSE;
	uint64_t slow[2][DCL_SLOW_MAX];
	uint_t nslow[2] = { 0, 0 };
	uint64_t obj;
	uint_t cur;
	uint_t k;
	int err;

	if (b->dcb_window && !dsl_clonedup_window_reopen(dcl, w))
		n = 0;
	while (i < n && !dsl_clonedup_verify_stop(dcl, w)) {
		dsl_clonedup_pend_t *pd;

		cap = dsl_clonedup_pass_cap(dcl, limit);
		if (!dsl_clonedup_verify_reserve(dcl, cap, limit,
		    B_FALSE)) {
			dsl_clonedup_window_close(dcl, w);
			if (!dsl_clonedup_verify_wait(dcl, w, cap,
			    limit))
				break;
			if (b->dcb_window &&
			    !dsl_clonedup_window_reopen(dcl, w)) {
				dsl_clonedup_verify_settle(dcl, cap,
				    0);
				break;
			}
		}
		memset(ps, 0, sizeof (ps));
		cur = 0;
		i = dsl_clonedup_verify_issue(dcl, w, i, n, cap, wsrc,
		    NULL, &ps[0], &stall, &src, st);
		while (ps[cur].dp_pio != NULL) {
			uint_t nxt = cur ^ 1;

			cap = dsl_clonedup_pass_cap(dcl, limit);
			if (i < n && !stall &&
			    !dsl_clonedup_verify_stop(dcl, w) &&
			    dsl_clonedup_verify_reserve(dcl, cap,
			    limit, B_FALSE)) {
				i = dsl_clonedup_verify_issue(dcl, w,
				    i, n, cap, wsrc, &ps[cur],
				    &ps[nxt], &stall, &src, st);
			}
			dsl_clonedup_verify_reap(dcl, w, &ps[cur],
			    &wsrc, st);
			cur = nxt;
		}
		if (!stall)
			continue;
		stall = B_FALSE;
		if (dsl_clonedup_verify_stop(dcl, w))
			break;
		pd = &b->dcb_pend[i];
		k = src ? 1 : 0;
		obj = src ? pd->dcp_sobject : pd->dcp_dobject;
		if (pd->dcp_waits++ != 0 ||
		    dsl_clonedup_slow_has(slow[k], nslow[k], obj)) {
			pd->dcp_drop = B_TRUE;
			st->s_busy++;
			i++;
			continue;
		}
		dsl_clonedup_window_close(dcl, w);
		DCL_BUMP(dcl, DCK_VERIFY_LOCK_WAITS, 1);
		err = dsl_clonedup_verify_lock_wait(dcl, w, pd, src);
		if (err == EBUSY) {
			if (nslow[k] < DCL_SLOW_MAX)
				slow[k][nslow[k]++] = obj;
			pd->dcp_drop = B_TRUE;
			st->s_busy++;
			i++;
		} else if (err != 0) {
			break;
		}
		if (b->dcb_window &&
		    !dsl_clonedup_window_reopen(dcl, w))
			break;
	}
	dsl_clonedup_verify_busy(w, i, st);
	dsl_clonedup_window_close(dcl, w);

	n = b->dcb_count;
	for (i = 0; i < n; i++) {
		dsl_clonedup_pend_t *pd = &b->dcb_pend[i];

		if (pd->dcp_trusted)
			dsl_clonedup_verify_trusted(dcl, w, pd);
		/* no hole after all, so the clone's refusal stands */
		if (pd->dcp_cerr != 0 && !pd->dcp_drop &&
		    !pd->dcp_punch) {
			st->s_policy++;
			pd->dcp_drop = B_TRUE;
		}
		if (pd->dcp_drop) {
			zfs_clonedup_src_rele(pd->dcp_sref);
			continue;
		}
		st->s_candidates++;
		if (keep != i)
			b->dcb_pend[keep] = *pd;
		keep++;
	}
	b->dcb_count = keep;
}

/*
 * Before the second round of a commit, wait for the holder of each
 * lock that a pair of the first round found taken.  A pair whose
 * holder outlasts the wait is busy, see dsl_clonedup_lock_wait().
 * B_FALSE says that the worker must let go, and *nretryp is then the
 * count of the pairs that the second round would have tried, and
 * otherwise of those it tries.
 */
static boolean_t
dsl_clonedup_retry_wait(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    uint_t n, uint_t *nretryp, dsl_clonedup_stats_t *st)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	boolean_t ok = B_TRUE;
	int err;

	*nretryp = 0;
	for (uint_t i = 0; i < n; i++) {
		dsl_clonedup_pend_t *pd = &b->dcb_pend[i];

		if (pd->dcp_drop || !pd->dcp_retry)
			continue;
		if (ok) {
			err = dsl_clonedup_lock_wait(dcl, w,
			    pd->dcp_dst, pd->dcp_blkid,
			    pd->dcp_blksz, !b->dcb_dryrun);
			if (err == EBUSY) {
				pd->dcp_drop = B_TRUE;
				pd->dcp_src_punch = B_FALSE;
				st->s_busy++;
				continue;
			}
			ok = err == 0;
		}
		(*nretryp)++;
	}
	return (ok);
}

static int
dsl_clonedup_ds_info_read(dsl_pool_t *dp, uint64_t dsobj,
    dsl_clonedup_dsinfo_t *di)
{
	dsl_dataset_t *ds;
	int err;

	memset(di, 0, sizeof (*di));
	dsl_pool_config_enter(dp, FTAG);
	err = dsl_dataset_hold_obj(dp, dsobj, FTAG, &ds);
	if (err == 0) {
		di->di_head =
		    dsl_dir_phys(ds->ds_dir)->dd_head_dataset_obj;
		di->di_snapshot = ds->ds_is_snapshot;
		di->di_inconsistent =
		    (dsl_dataset_phys(ds)->ds_flags &
		    DS_FLAG_INCONSISTENT) != 0;
		di->di_mode = ZFS_CLONEDUP_OFF;
		(void) dsl_prop_get_int_ds(ds,
		    zfs_prop_to_name(ZFS_PROP_CLONEDUP),
		    &di->di_mode);
		dsl_dataset_rele(ds, FTAG);
	}
	dsl_pool_config_exit(dp, FTAG);
	return (err);
}

static int
dsl_clonedup_ds_info(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    uint64_t dsobj, dsl_clonedup_dsinfo_t *di)
{
	dsl_pool_t *dp = dcl->dcl_dp;
	uint64_t txg = spa_syncing_txg(dp->dp_spa);
	dsl_clonedup_dscache_t *c;
	dsl_clonedup_dscache_t probe;
	avl_index_t where;
	int err;

	if (!w->dcw_dscache_ready)
		return (dsl_clonedup_ds_info_read(dp, dsobj, di));
	ASSERT3P(w->dcw_dscache_owner, ==, curthread);

	if (w->dcw_dscache_txg != txg) {
		dsl_clonedup_dscache_vacate(w);
		w->dcw_dscache_txg = txg;
	}
	probe.dc_dsobj = dsobj;
	c = avl_find(&w->dcw_dscache, &probe, &where);
	if (c != NULL) {
		*di = c->dc_info;
		return (c->dc_err);
	}
	err = dsl_clonedup_ds_info_read(dp, dsobj, di);
	if (avl_numnodes(&w->dcw_dscache) < DCL_DSINFO_MAX) {
		c = kmem_alloc(sizeof (*c), KM_SLEEP);
		c->dc_dsobj = dsobj;
		c->dc_err = err;
		c->dc_info = *di;
		avl_insert(&w->dcw_dscache, c, where);
	}
	return (err);
}

/*
 * Pools whose apply thread can hold a dataset, from the start of
 * dsl_clonedup_apply_groups() until it has let go of everything,
 * and operations that began while there were none.  Such an
 * operation pauses no pool, and an apply of its pool that starts
 * before it ends waits for it, see dsl_clonedup_yield_idle().  A
 * receive's pass is not counted, see dsl_clonedup_yield_pending().
 */
static uint64_t dsl_clonedup_appliers;
static uint64_t dsl_clonedup_unpaused;

/* Whether an operation on dcl's pool holds an idle pause. */
static boolean_t
dsl_clonedup_idle_held(dsl_clonedup_t *dcl)
{
	const char *pool = spa_name(dcl->dcl_dp->dp_spa);
	dsl_clonedup_idle_t *di;

	if (atomic_load_64(&dsl_clonedup_unpaused) == 0)
		return (B_FALSE);
	mutex_enter(&dsl_clonedup_idle_lock);
	for (di = list_head(&dsl_clonedup_idle_list); di != NULL;
	    di = list_next(&dsl_clonedup_idle_list, di)) {
		if (strcmp(di->dci_pool, pool) == 0)
			break;
	}
	mutex_exit(&dsl_clonedup_idle_lock);
	return (di != NULL);
}

/*
 * The apply thread publishes the datasets it holds, or is about to
 * hold, under dcl_yield_lock.  An operation that a long hold would
 * make fail (destroy, promote, rollback, receive, mount, volume open)
 * brackets itself with dsl_clonedup_yield_begin() and _end(): begin
 * asks the thread to let go of everything and waits for that, and
 * the thread holds nothing again until the last such operation has
 * ended.  The pause is global rather than per dataset because promote
 * cannot name the snapshots it is about to move without repeating
 * its own work.  It counts operations, not txgs, because the
 * thread's own txg waits push txgs through in milliseconds on a
 * quiet pool.  An owner that holds a lock the thread could need to
 * let go cannot wait, and uses dsl_clonedup_yield_nudge() instead.
 * A receive's pass holds only the dataset its receive owns, which
 * none of those operations can take from the receive, so the pass
 * neither makes them wait nor waits out their pauses.  A nudge sets
 * no lease while a pass runs, see dsl_clonedup_yield_nudge().
 */
static boolean_t
dsl_clonedup_yield_pending(dsl_clonedup_t *dcl)
{
	boolean_t pass = dcl->dcl_recv_os != NULL;

	if (!pass && atomic_load_32(&dcl->dcl_yield_pause) != 0)
		return (B_TRUE);
	if (!pass && dsl_clonedup_idle_held(dcl))
		return (B_TRUE);
	return (ddi_get_lbolt64() < (int64_t)atomic_load_64(
	    (volatile uint64_t *)&dcl->dcl_yield_lease));
}

/*
 * Whether the worker must let go of what it holds, as for a yield:
 * one is pending, or an unmount or the removal of a volume's minor
 * waits for a dataset the worker holds, see
 * zfs_clonedup_held_wanted().
 */
static boolean_t
dsl_clonedup_let_go(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;

	return (dsl_clonedup_yield_pending(dcl) ||
	    zfs_clonedup_held_wanted(w->dcw_dst, w->dcw_spin) ||
	    (b->dcb_ndst > 0 &&
	    zfs_clonedup_held_wanted(b->dcb_dsts[0], NULL)));
}

/* zthr_iscancelled() is for the zthr's own thread alone */
static boolean_t
dsl_clonedup_stop(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	if (atomic_load_32(&dcl->dcl_apply_stop))
		return (B_TRUE);
	if (zthr == NULL && issig()) {
		atomic_store_32(&dcl->dcl_apply_stop, B_TRUE);
		return (B_TRUE);
	}
	if (zthr == NULL || !zthr_iscurthread(zthr) ||
	    !zthr_iscancelled(zthr))
		return (B_FALSE);
	atomic_store_32(&dcl->dcl_apply_stop, B_TRUE);
	return (B_TRUE);
}

/*
 * Wait out the yields, then publish dsobj in *heldp.  Waiting while
 * the other slot is published would hold what the yielding operation
 * is about to need, so that case is ERESTART instead: the caller
 * releases everything and comes back.
 */
static int
dsl_clonedup_hold_begin(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    uint64_t *heldp, uint64_t dsobj)
{
	boolean_t waited = B_FALSE;

	mutex_enter(&dcl->dcl_yield_lock);
	while (dsl_clonedup_yield_pending(dcl)) {
		/* issig() can stop this thread, so drop the lock */
		mutex_exit(&dcl->dcl_yield_lock);
		if (dsl_clonedup_stop(dcl, dcl->dcl_zthr))
			return (SET_ERROR(EINTR));
		mutex_enter(&dcl->dcl_yield_lock);
		if (!dsl_clonedup_yield_pending(dcl))
			break;
		if (w->dcw_held_src != 0 ||
		    w->dcw_held_dst != 0) {
			mutex_exit(&dcl->dcl_yield_lock);
			return (SET_ERROR(ERESTART));
		}
		if (!waited) {
			waited = B_TRUE;
			DCL_BUMP(dcl, DCK_YIELD_WAITS, 1);
			zfs_dbgmsg("clonedup hold %llu waits for %u "
			    "operations and a lease of %lld ticks",
			    (u_longlong_t)dsobj, dcl->dcl_yield_pause,
			    (longlong_t)MAX(0, dcl->dcl_yield_lease -
			    ddi_get_lbolt64()));
		}
		(void) cv_timedwait(&dcl->dcl_yield_cv,
		    &dcl->dcl_yield_lock, ddi_get_lbolt() + hz);
	}
	*heldp = dsobj;
	mutex_exit(&dcl->dcl_yield_lock);
	return (0);
}

static void
dsl_clonedup_hold_end(dsl_clonedup_t *dcl, uint64_t *heldp)
{
	mutex_enter(&dcl->dcl_yield_lock);
	*heldp = 0;
	cv_broadcast(&dcl->dcl_yield_cv);
	mutex_exit(&dcl->dcl_yield_lock);
}

/* how many workers hold, or are acquiring, a dataset */
static uint_t
dsl_clonedup_any_held(dsl_clonedup_t *dcl)
{
	uint_t n = 0;

	for (uint_t i = 0; i < dcl->dcl_nworkers; i++) {
		dsl_clonedup_worker_t *w = dcl->dcl_workers[i];

		if (w != NULL &&
		    (w->dcw_held_src != 0 || w->dcw_held_dst != 0))
			n++;
	}
	return (n);
}

/*
 * How many workers hold a destination.  Sources are shared, so
 * dsl_clonedup_any_held() cannot tell two workers sharing a
 * destination from two holding the same source.
 */
static uint_t
dsl_clonedup_dst_held(dsl_clonedup_t *dcl)
{
	uint_t n = 0;

	for (uint_t i = 0; i < dcl->dcl_nworkers; i++) {
		dsl_clonedup_worker_t *w = dcl->dcl_workers[i];

		if (w != NULL && w->dcw_held_dst != 0)
			n++;
	}
	return (n);
}

static const char dsl_clonedup_yield_tag[] = "clonedup yield";

/*
 * Ask the apply to let go of everything, and wait until it has or
 * until zfs_clonedup_yield_timeout_ms.  The caller holds a reference
 * on spa and no lock the apply could need to let go.  The pause lasts
 * until the caller hands the return value to
 * dsl_clonedup_yield_end().  Until then a reference of the pause's
 * own keeps the pool from being exported, so the end reaches the same
 * pause.  NULL is a pool with no clonedup state and nothing to end.
 * A receive's pass is not waited for, see
 * dsl_clonedup_yield_pending().
 */
dsl_clonedup_t *
dsl_clonedup_yield_begin(spa_t *spa)
{
	dsl_pool_t *dp = spa_get_dsl(spa);
	dsl_clonedup_t *dcl;
	clock_t deadline;

	if (dp == NULL || (dcl = dp->dp_clonedup) == NULL)
		return (NULL);

	spa_open_ref(spa, dsl_clonedup_yield_tag);
	mutex_enter(&dcl->dcl_yield_lock);
	atomic_inc_32(&dcl->dcl_yield_pause);
	if (dcl->dcl_recv_os != NULL || !dsl_clonedup_any_held(dcl)) {
		mutex_exit(&dcl->dcl_yield_lock);
		return (dcl);
	}
	zfs_dbgmsg("clonedup yield: %u worker(s) holding, %u of them "
	    "a destination", dsl_clonedup_any_held(dcl),
	    dsl_clonedup_dst_held(dcl));
	DCL_BUMP(dcl, DCK_YIELDS, 1);
	dsl_clonedup_apply_wakeup(spa);
	deadline = ddi_get_lbolt() +
	    MSEC_TO_TICK(zfs_clonedup_yield_timeout_ms);
	while (dsl_clonedup_any_held(dcl)) {
		if (cv_timedwait(&dcl->dcl_yield_cv,
		    &dcl->dcl_yield_lock, deadline) == -1)
			break;
	}
	zfs_dbgmsg("clonedup yield done: %u worker(s) holding",
	    dsl_clonedup_any_held(dcl));
	mutex_exit(&dcl->dcl_yield_lock);
	return (dcl);
}

void
dsl_clonedup_yield_end(dsl_clonedup_t *dcl)
{
	if (dcl == NULL)
		return;
	if (DSL_CLONEDUP_IS_IDLE(dcl)) {
		dsl_clonedup_idle_t *di = (dsl_clonedup_idle_t *)
		    ((uintptr_t)dcl & ~(uintptr_t)1);

		mutex_enter(&dsl_clonedup_idle_lock);
		list_remove(&dsl_clonedup_idle_list, di);
		mutex_exit(&dsl_clonedup_idle_lock);
		atomic_dec_64(&dsl_clonedup_unpaused);
		kmem_free(di, sizeof (*di));
		return;
	}

	mutex_enter(&dcl->dcl_yield_lock);
	ASSERT3U(dcl->dcl_yield_pause, >, 0);
	if (dcl->dcl_yield_pause > 0)
		atomic_dec_32(&dcl->dcl_yield_pause);
	cv_broadcast(&dcl->dcl_yield_cv);
	mutex_exit(&dcl->dcl_yield_lock);
	spa_close(dcl->dcl_dp->dp_spa, dsl_clonedup_yield_tag);
}

/*
 * A pause for an operation on the pool that name begins with, which
 * starts while no pool's apply can hold a dataset.  It looks up no
 * pool and takes no pool's lock.  An apply of that pool that starts
 * before the caller hands the pause to dsl_clonedup_yield_end()
 * holds nothing until then.  NULL means an apply is running, and the
 * caller needs its pool's own pause.
 */
dsl_clonedup_t *
dsl_clonedup_yield_idle(const char *name)
{
	dsl_clonedup_idle_t *di = kmem_alloc(sizeof (*di), KM_SLEEP);
	dsl_clonedup_t *dy = (dsl_clonedup_t *)((uintptr_t)di | 1);
	size_t len = MIN(strcspn(name, "/@#"),
	    sizeof (di->dci_pool) - 1);

	memcpy(di->dci_pool, name, len);
	di->dci_pool[len] = '\0';
	mutex_enter(&dsl_clonedup_idle_lock);
	list_insert_tail(&dsl_clonedup_idle_list, di);
	mutex_exit(&dsl_clonedup_idle_lock);
	atomic_inc_64(&dsl_clonedup_unpaused);
	membar_sync();
	if (atomic_load_64(&dsl_clonedup_appliers) == 0)
		return (dy);
	dsl_clonedup_yield_end(dy);
	return (NULL);
}

/*
 * The same, with the pool found from a dataset name.  spa_open()
 * takes spa_namespace_lock unless the caller holds it already.
 * While no apply runs, dsl_clonedup_yield_idle() answers instead.
 */
dsl_clonedup_t *
dsl_clonedup_yield_begin_name(const char *name)
{
	dsl_clonedup_t *dcl;
	spa_t *spa;

	if ((dcl = dsl_clonedup_yield_idle(name)) != NULL)
		return (dcl);
	if (spa_open(name, &spa, FTAG) != 0)
		return (NULL);
	dcl = dsl_clonedup_yield_begin(spa);
	spa_close(spa, FTAG);
	return (dcl);
}

/*
 * For an owner that holds a lock the apply could need to let go, a
 * volume's state lock or spa_namespace_lock, and so cannot wait in
 * dsl_clonedup_yield_begin().  Keep the workers off for a moment
 * without waiting for them.  The request lapses by itself.  The
 * caller drops its locks, tries again, and nudges again for as long
 * as the dataset stays busy.  B_TRUE says a worker still holds a
 * dataset, so a retry can succeed.  After
 * zfs_clonedup_yield_timeout_ms of nudges the answer is B_FALSE, as
 * for a yield that times out.  While a receive's pass runs, the
 * answer is B_FALSE and no lease is set, see
 * dsl_clonedup_yield_pending().
 */
boolean_t
dsl_clonedup_yield_nudge(spa_t *spa)
{
	dsl_pool_t *dp = spa_get_dsl(spa);
	dsl_clonedup_t *dcl;
	int64_t now = ddi_get_lbolt64();
	boolean_t lapsed;
	boolean_t held;

	if (dp == NULL || (dcl = dp->dp_clonedup) == NULL)
		return (B_FALSE);

	mutex_enter(&dcl->dcl_yield_lock);
	lapsed = now >= dcl->dcl_yield_lease;
	if (lapsed)
		dcl->dcl_yield_since = now;
	held = dcl->dcl_recv_os == NULL &&
	    dsl_clonedup_any_held(dcl) &&
	    now - dcl->dcl_yield_since <
	    MSEC_TO_TICK(zfs_clonedup_yield_timeout_ms);
	if (held) {
		if (lapsed)
			DCL_BUMP(dcl, DCK_YIELDS, 1);
		atomic_store_64(
		    (volatile uint64_t *)&dcl->dcl_yield_lease,
		    now + MSEC_TO_TICK(100));
	}
	mutex_exit(&dcl->dcl_yield_lock);
	if (held)
		dsl_clonedup_apply_wakeup(spa);
	return (held);
}

/*
 * How long an owner that dsl_clonedup_yield_nudge() keeps sending
 * back may go on trying, zfs_clonedup_yield_timeout_ms, in
 * nanoseconds.
 */
hrtime_t
dsl_clonedup_yield_timeout(void)
{
	return (MSEC2NSEC(zfs_clonedup_yield_timeout_ms));
}

/*
 * Whether the owner of dsobj, who has just taken it, must let go
 * again because a worker's verify window holds the dataset, see
 * dsl_clonedup_window_open().  The window ends once the reads in
 * flight land, and no new one opens while the dataset is wanted, so
 * the caller drops what it holds and tries again: ERESTART.  After
 * zfs_clonedup_yield_timeout_ms of that the answer is EBUSY, as for a
 * yield that times out.  Each dataset keeps its own mark and clock,
 * so owners refused on two datasets do not reset each other's.
 */
int
dsl_clonedup_src_held(dsl_pool_t *dp, uint64_t dsobj)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	int64_t now = ddi_get_lbolt64();
	dsl_clonedup_want_t *spare = NULL;
	dsl_clonedup_want_t *wt = NULL;
	boolean_t held;
	int err = 0;

	/*
	 * The caller owns the dataset.  A window that opens after
	 * that finds the owner under ds_lock before it relies on a
	 * source having none, so only a window already open can
	 * hold the dataset unowned.
	 */
	if (dcl == NULL ||
	    atomic_load_64(&dsl_clonedup_appliers) == 0)
		return (0);
	mutex_enter(&dcl->dcl_yield_lock);
	for (;;) {
		held = B_FALSE;
		for (uint_t i = 0; i < dcl->dcl_nworkers; i++) {
			dsl_clonedup_worker_t *o;

			o = dcl->dcl_workers[i];
			if (o != NULL && o->dcw_window == dsobj)
				held = B_TRUE;
		}
		if (!held)
			break;
		wt = dsl_clonedup_want_find(dcl, dsobj, now);
		if (wt != NULL || spare != NULL)
			break;
		mutex_exit(&dcl->dcl_yield_lock);
		spare = kmem_alloc(sizeof (*spare), KM_SLEEP);
		mutex_enter(&dcl->dcl_yield_lock);
	}
	if (held) {
		if (wt == NULL) {
			wt = spare;
			spare = NULL;
			wt->dcy_dsobj = dsobj;
			wt->dcy_since = now;
			list_insert_tail(&dcl->dcl_wants, wt);
		}
		wt->dcy_lease = now + MSEC_TO_TICK(100);
		err = now - wt->dcy_since <
		    MSEC_TO_TICK(zfs_clonedup_yield_timeout_ms) ?
		    ERESTART : EBUSY;
	}
	mutex_exit(&dcl->dcl_yield_lock);
	if (spare != NULL)
		kmem_free(spare, sizeof (*spare));
	return (err == 0 ? 0 : SET_ERROR(err));
}

static void
dsl_clonedup_src_unpin(dsl_clonedup_worker_t *w)
{
	zfs_clonedup_src_unpin(w->dcw_spin);
	w->dcw_spin = NULL;
	w->dcw_spin_for = 0;
}

/*
 * Source datasets are long-held so they cannot be destroyed between
 * reading the source bp and cloning it.  The verify pass keeps a
 * source block in place while its read is out, and the previous-txg
 * wait in dsl_clonedup_batch_flush() closes the writer race.
 */
static void
dsl_clonedup_src_rele(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w)
{
	dsl_clonedup_src_unpin(w);
	if (w->dcw_src_ds != NULL) {
		dsl_dataset_long_rele(w->dcw_src_ds, dcl);
		dsl_dataset_rele(w->dcw_src_ds, dcl);
	}
	w->dcw_src_ds = NULL;
	w->dcw_src_os = NULL;
	w->dcw_src_objset = 0;
	dsl_clonedup_hold_end(dcl, &w->dcw_held_src);
}

static int
dsl_clonedup_src_hold(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    uint64_t dsobj, objset_t **osp)
{
	dsl_pool_t *dp = dcl->dcl_dp;
	dsl_dataset_t *ds = NULL;
	objset_t *os = NULL;
	int err;

	if (w->dcw_src_ds != NULL &&
	    w->dcw_src_objset == dsobj) {
		*osp = w->dcw_src_os;
		return (0);
	}
	dsl_clonedup_src_rele(dcl, w);
	err = dsl_clonedup_hold_begin(dcl, w, &w->dcw_held_src,
	    dsobj);
	if (err != 0)
		return (err);

	dsl_pool_config_enter(dp, FTAG);
	err = dsl_dataset_hold_obj(dp, dsobj, dcl, &ds);
	if (err == 0) {
		dsl_dataset_long_hold(ds, dcl);
		err = dmu_objset_from_ds(ds, &os);
		if (err != 0) {
			dsl_dataset_long_rele(ds, dcl);
			dsl_dataset_rele(ds, dcl);
		}
	}
	dsl_pool_config_exit(dp, FTAG);
	if (err != 0) {
		dsl_clonedup_hold_end(dcl, &w->dcw_held_src);
		return (err);
	}

	w->dcw_src_ds = ds;
	w->dcw_src_os = os;
	w->dcw_src_objset = dsobj;
	*osp = os;
	return (0);
}

/*
 * The first few refusals of a run go to the debug log so that a run
 * which cloned nothing can say why.
 */
static void
dsl_clonedup_dbg(dsl_clonedup_t *dcl, const char *what,
    uint64_t dsobj, uint64_t object, uint64_t blkid,
    const dsl_clonedup_loc_t *src, int err, int res)
{
	uint32_t left;

	do {
		left = dcl->dcl_dbg_left;
		if (left == 0)
			return;
	} while (atomic_cas_32(&dcl->dcl_dbg_left, left, left - 1) !=
	    left);
	zfs_dbgmsg("clonedup %s: objset %llu object %llu blkid %llu "
	    "from objset %llu object %llu blkid %llu err %d res %d",
	    what, (u_longlong_t)dsobj, (u_longlong_t)object,
	    (u_longlong_t)blkid,
	    (u_longlong_t)(src != NULL ? src->l_objset : 0),
	    (u_longlong_t)(src != NULL ? src->l_object : 0),
	    (u_longlong_t)(src != NULL ? src->l_blkid : 0), err, res);
}

static void dsl_clonedup_batch_flush(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w);

/*
 * The close can wait for a txg to sync, so the source pin goes
 * first, as it does in dsl_clonedup_batch_flush().
 */
static void
dsl_clonedup_dst_rele(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w)
{
	if (w->dcw_dst != NULL) {
		dsl_clonedup_src_unpin(w);
		zfs_clonedup_dst_close(w->dcw_dst);
	}
	w->dcw_dst = NULL;
	w->dcw_dst_objset = 0;
	w->dcw_dst_object = 0;
	dsl_clonedup_hold_end(dcl, &w->dcw_held_dst);
}

/*
 * The handles a batch has parked, hashed by object, since a batch
 * can hold thousands of them and most lookups miss.  Chains hang off
 * the slot array so nothing else has to move.
 */
static uint_t
dsl_clonedup_dst_bucket(const dsl_clonedup_batch_t *b, uint64_t obj)
{
	return ((uint_t)((obj * 0x9E3779B97F4A7C15ULL) >> 32) &
	    b->dcb_dstmask);
}

static void
dsl_clonedup_dst_link(dsl_clonedup_batch_t *b, uint_t slot)
{
	uint_t h = dsl_clonedup_dst_bucket(b, b->dcb_dstobj[slot]);

	b->dcb_dstnext[slot] = b->dcb_dsthash[h];
	b->dcb_dsthash[h] = slot + 1;
}

static void
dsl_clonedup_dst_unlink(dsl_clonedup_batch_t *b, uint_t slot)
{
	uint_t h = dsl_clonedup_dst_bucket(b, b->dcb_dstobj[slot]);
	uint32_t *pp = &b->dcb_dsthash[h];

	while (*pp != 0) {
		uint_t cur = *pp - 1;

		if (cur == slot) {
			*pp = b->dcb_dstnext[slot];
			return;
		}
		pp = &b->dcb_dstnext[cur];
	}
}

static boolean_t
dsl_clonedup_dst_find(const dsl_clonedup_batch_t *b, uint64_t obj,
    uint_t *slotp)
{
	uint32_t e = b->dcb_dsthash[dsl_clonedup_dst_bucket(b, obj)];

	while (e != 0) {
		uint_t slot = e - 1;

		if (b->dcb_dstobj[slot] == obj) {
			*slotp = slot;
			return (B_TRUE);
		}
		e = b->dcb_dstnext[slot];
	}
	return (B_FALSE);
}

/*
 * Whether a worker other than w reads dsobj as a source that nobody
 * owns, see dsl_clonedup_read_begin().
 */
static boolean_t
dsl_clonedup_sibling_src(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, uint64_t dsobj)
{
	boolean_t held = B_FALSE;

	mutex_enter(&dcl->dcl_yield_lock);
	for (uint_t i = 0; i < dcl->dcl_nworkers; i++) {
		dsl_clonedup_worker_t *o = dcl->dcl_workers[i];

		if (o != NULL && o != w &&
		    (o->dcw_queued_src == dsobj ||
		    o->dcw_window == dsobj))
			held = B_TRUE;
	}
	mutex_exit(&dcl->dcl_yield_lock);
	return (held);
}

static int
dsl_clonedup_dst_hold(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    uint64_t dsobj, uint64_t object, zfs_clonedup_dst_t **dstp)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	boolean_t sib = B_FALSE;
	int err;
	int tries;

	if (w->dcw_dst != NULL &&
	    w->dcw_dst_objset == dsobj &&
	    w->dcw_dst_object == object) {
		*dstp = w->dcw_dst;
		return (0);
	}
	/*
	 * A handle parked for the flush is still open, so look there
	 * before opening another.  In source order the destinations
	 * cycle among the copies of one file, and each would
	 * otherwise pay a fresh zfs_zget.  A batch holds one dataset,
	 * so the object alone identifies the handle.
	 */
	if (b->dcb_count > 0 && b->dcb_dsobj == dsobj) {
		uint_t i;

		if (dsl_clonedup_dst_find(b, object, &i)) {
			zfs_clonedup_dst_t *hit = b->dcb_dsts[i];

			dsl_clonedup_dst_unlink(b, i);
			if (w->dcw_dst != NULL) {
				b->dcb_dsts[i] = w->dcw_dst;
				b->dcb_dstobj[i] = w->dcw_dst_object;
				dsl_clonedup_dst_link(b, i);
			} else {
				uint_t last = --b->dcb_ndst;

				if (last != i) {
					dsl_clonedup_dst_unlink(b,
					    last);
					b->dcb_dsts[i] =
					    b->dcb_dsts[last];
					b->dcb_dstobj[i] =
					    b->dcb_dstobj[last];
					dsl_clonedup_dst_link(b, i);
				}
			}
			w->dcw_dst = hit;
			w->dcw_dst_objset = dsobj;
			w->dcw_dst_object = object;
			*dstp = hit;
			return (0);
		}
	}
	if (b->dcb_count > 0 && (b->dcb_dsobj != dsobj ||
	    b->dcb_ndst == b->dcb_max))
		dsl_clonedup_batch_flush(dcl, w);
	if (b->dcb_count > 0) {
		/*
		 * Same dataset, another object: a queued block still
		 * needs the open handle, so park it for the flush and
		 * leave the dataset published to the yield handshake.
		 * A dataset is owned only once and a filesystem
		 * entered once, so another object shares the parked
		 * handle's ownership or entry.
		 */
		if (w->dcw_dst != NULL) {
			b->dcb_dstobj[b->dcb_ndst] =
			    w->dcw_dst_object;
			b->dcb_dsts[b->dcb_ndst] = w->dcw_dst;
			dsl_clonedup_dst_link(b, b->dcb_ndst++);
			w->dcw_dst = NULL;
			w->dcw_dst_objset = 0;
			w->dcw_dst_object = 0;
		}
	} else {
		if (w->dcw_spin_for != dsobj)
			dsl_clonedup_src_unpin(w);
		w->dcw_spin_for = 0;
		dsl_clonedup_dst_rele(dcl, w);
		if (dsobj == w->dcw_busy_dst &&
		    ddi_get_lbolt64() < w->dcw_busy_until)
			return (SET_ERROR(EBUSY));
		err = dsl_clonedup_hold_begin(dcl, w,
		    &w->dcw_held_dst, dsobj);
		if (err != 0)
			return (err);
	}
	for (tries = 0; ; ) {
		if (b->dcb_ndst > 0) {
			err = zfs_clonedup_dst_share(b->dcb_dsts[0],
			    object, &w->dcw_dst);
		} else if (dcl->dcl_recv_os != NULL &&
		    dsobj == dcl->dcl_recv_dsobj) {
			err = zfs_clonedup_dst_wrap(dcl->dcl_recv_os,
			    object, &w->dcw_dst);
		} else if (dsl_clonedup_sibling_src(dcl, w, dsobj)) {
			err = SET_ERROR(EALREADY);
		} else {
			err = zfs_clonedup_dst_open(
			    dcl->dcl_dp->dp_spa, dsobj, object,
			    &w->dcw_dst);
		}
		/*
		 * The hold is dropped for the wait: the operation
		 * that answered EBUSY may be waiting for it.  Another
		 * worker that owns the dataset or reads it as a
		 * source answers EALREADY.  It is no outside
		 * operation, so the wait goes on until it is done,
		 * and such a try does not count.  This worker holds
		 * no destination meanwhile, so that worker never
		 * waits for it.
		 */
		if (err == EBUSY) {
			tries++;
		} else if (err == EALREADY && !sib) {
			sib = B_TRUE;
			DCL_BUMP(dcl, DCK_SIBLING_WAITS, 1);
		}
		if ((err != EBUSY && err != EALREADY) ||
		    b->dcb_count != 0 || tries >= DCL_OPEN_RETRIES ||
		    dsl_clonedup_stop(dcl, dcl->dcl_zthr))
			break;
		dsl_clonedup_hold_end(dcl, &w->dcw_held_dst);
		if (dsl_clonedup_let_go(dcl, w))
			return (SET_ERROR(ERESTART));
		delay(MSEC_TO_TICK(DCL_OPEN_RETRY_MS));
		err = dsl_clonedup_hold_begin(dcl, w,
		    &w->dcw_held_dst, dsobj);
		if (err != 0)
			return (err);
	}
	if (err == EBUSY && tries >= DCL_OPEN_RETRIES) {
		w->dcw_busy_dst = dsobj;
		w->dcw_busy_until = ddi_get_lbolt64() +
		    MSEC_TO_TICK(DCL_BUSY_MS);
	}
	if (err == EALREADY)
		err = SET_ERROR(EBUSY);
	if (err != 0) {
		dsl_clonedup_dbg(dcl, "open", dsobj, object, 0, NULL,
		    err, -1);
		if (b->dcb_count == 0)
			dsl_clonedup_hold_end(dcl, &w->dcw_held_dst);
		return (err);
	}
	DCL_BUMP(dcl, zfs_clonedup_dst_kind(w->dcw_dst), 1);
	w->dcw_dst_objset = dsobj;
	w->dcw_dst_object = object;
	*dstp = w->dcw_dst;
	return (0);
}

/* Release everything when asked to; the source is re-held later. */
static void
dsl_clonedup_yield_release(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w)
{
	if (!dsl_clonedup_let_go(dcl, w))
		return;
	dsl_clonedup_batch_flush(dcl, w);
	dsl_clonedup_dst_rele(dcl, w);
	dsl_clonedup_src_rele(dcl, w);
}

static void
dsl_clonedup_entry_to_src(const dsl_clonedup_entry_t *e,
    dsl_clonedup_src_t *s)
{
	memset(s, 0, sizeof (*s));
	s->dcs_dva = e->dce_dva;
	s->dcs_birth = e->dce_birth;
	s->dcs_objset = e->dce_objset;
	s->dcs_object = e->dce_object;
	s->dcs_blkid = e->dce_blkid;
	s->dcs_blkszsec = e->dce_blkszsec;
	s->dcs_dntype = e->dce_dntype;
	s->dcs_flags = e->dce_flags;
	s->dcs_lboff = e->dce_lboff;
}

/*
 * Source preference: a block that is not a gang block, so the
 * redirects free the gang trees; then a block on a special-class
 * vdev; then a snapshot-held or source-only block, which cannot be
 * rewritten anyway; then a block whose BRT range held an entry when
 * the walk saw it, an entry that may be another block's; then the
 * older block; then the lowest locator.  A block on a removing or
 * indirect vdev ranks below every other, since it never survives,
 * see dsl_clonedup_bp_eligible().
 */
static int
dsl_clonedup_src_rank(const dsl_clonedup_src_t *s)
{
	int rank = 0;

	if (s->dcs_flags & DCE_F_REMOVED)
		return (-1);
	if (!DVA_GET_GANG(&s->dcs_dva))
		rank += 8;
	if (s->dcs_flags & DCE_F_SPECIAL)
		rank += 4;
	if (s->dcs_flags & (DCE_F_SNAPHELD | DCE_F_SRCONLY))
		rank += 2;
	if (s->dcs_flags & DCE_F_MAYBE_SHARED)
		rank += 1;
	return (rank);
}

static boolean_t
dsl_clonedup_src_better_ranked(int ra, const dsl_clonedup_src_t *a,
    int rb, const dsl_clonedup_src_t *b)
{
	if (ra != rb)
		return (ra > rb);
	if (a->dcs_birth != b->dcs_birth)
		return (a->dcs_birth < b->dcs_birth);
	if (a->dcs_objset != b->dcs_objset)
		return (a->dcs_objset < b->dcs_objset);
	if (a->dcs_object != b->dcs_object)
		return (a->dcs_object < b->dcs_object);
	return (a->dcs_blkid < b->dcs_blkid);
}

boolean_t
dsl_clonedup_src_better(const dsl_clonedup_src_t *a,
    const dsl_clonedup_src_t *b)
{
	return (dsl_clonedup_src_better_ranked(
	    dsl_clonedup_src_rank(a), a,
	    dsl_clonedup_src_rank(b), b));
}

/*
 * Whether src may serve the entries of g from index start on.  A src
 * on a removing or indirect vdev serves none.  A gang src may not
 * serve a copy that is not a gang block, since that copy survives.  A
 * src off the special class may not serve a copy on it, since the
 * copy on the special class survives.  The one exception is a gang
 * copy on the special class under a src that is not a gang block.
 * The src serves the rest of the group, and that copy keeps its own
 * block, see dsl_clonedup_src_keeps().  A copy on a removing or
 * indirect vdev never survives, so it bars no src.  A src off the
 * special class does not take such a copy on the special class, see
 * dsl_clonedup_group_spec().
 */
static boolean_t
dsl_clonedup_src_serves(const dsl_clonedup_group_t *g, uint_t start,
    const dsl_clonedup_src_t *src)
{
	boolean_t gang = DVA_GET_GANG(&src->dcs_dva);
	boolean_t special = (src->dcs_flags & DCE_F_SPECIAL) != 0;

	if (src->dcs_flags & DCE_F_REMOVED)
		return (B_FALSE);
	for (uint_t i = start; i < g->g_count; i++) {
		const dsl_clonedup_entry_t *e = g->g_entries[i];
		boolean_t egang = DVA_GET_GANG(&e->dce_dva);

		if (e->dce_flags & DCE_F_REMOVED)
			continue;
		if (gang && !egang)
			return (B_FALSE);
		if (!special && (e->dce_flags & DCE_F_SPECIAL) &&
		    egang == gang)
			return (B_FALSE);
	}
	return (B_TRUE);
}

/*
 * Whether e keeps its own block under src.  No copy on the special
 * class is redirected off it.  The ranks and
 * dsl_clonedup_src_serves() leave such a copy under a src off the
 * special class only when the copy is a gang block and the src is
 * not, or the copy is on a removing or indirect vdev.
 */
static boolean_t
dsl_clonedup_src_keeps(const dsl_clonedup_src_t *src,
    const dsl_clonedup_entry_t *e)
{
	return ((e->dce_flags & DCE_F_SPECIAL) != 0 &&
	    !(src->dcs_flags & DCE_F_SPECIAL));
}

/*
 * Pick the surviving copy for a group.  Tier 0 reuses the source of
 * the previous take of the same group, so a group larger than one
 * take still ends up sharing one block, or else the copy that
 * removed copies of the group went onto, see
 * dsl_clonedup_group_spec().  Tier 1 is the older block
 * the match walk found, tier 2 the best copy after the decided source
 * that the order pass kept, see dsl_clonedup_gsrc_t, and tier 3 the
 * best of the entries from index start on.  Tiers 0 to 2 are passed
 * over when dsl_clonedup_src_serves() refuses their source.  Returns
 * the tier used, so a caller that finds the block gone can ask for
 * the next one.
 */
static int
dsl_clonedup_group_choose_src(dsl_clonedup_worker_t *w,
    const dsl_clonedup_group_t *g, uint_t start, int tier,
    dsl_clonedup_src_t *src)
{
	int used = 3;

	if (tier <= 0 && w->dcw_group_src_valid &&
	    w->dcw_group_key == g->g_key &&
	    w->dcw_group_prop == g->g_prop &&
	    dsl_clonedup_src_serves(g, start, &w->dcw_group_src)) {
		*src = w->dcw_group_src;
		used = 0;
	} else if (tier <= 0 &&
	    (w->dcw_group_spec.dcs_flags & DCE_F_KEPT) &&
	    dsl_clonedup_src_serves(g, start, &w->dcw_group_spec)) {
		*src = w->dcw_group_spec;
		used = 0;
	} else if (tier <= 1 && g->g_src != NULL &&
	    dsl_clonedup_src_serves(g, start, g->g_src)) {
		*src = *g->g_src;
		used = 1;
	} else if (tier <= 2 && g->g_next != NULL &&
	    dsl_clonedup_src_serves(g, start, g->g_next)) {
		*src = *g->g_next;
		used = 2;
	} else {
		dsl_clonedup_src_t cand;
		int rsrc;
		int rcand;

		dsl_clonedup_entry_to_src(g->g_entries[start], src);
		rsrc = dsl_clonedup_src_rank(src);
		for (uint_t i = start + 1; i < g->g_count; i++) {
			dsl_clonedup_entry_to_src(g->g_entries[i],
			    &cand);
			rcand = dsl_clonedup_src_rank(&cand);
			if (dsl_clonedup_src_better_ranked(rcand,
			    &cand, rsrc, src)) {
				*src = cand;
				rsrc = rcand;
			}
		}
	}
	w->dcw_group_src = *src;
	w->dcw_group_key = g->g_key;
	w->dcw_group_prop = g->g_prop;
	w->dcw_group_src_valid = B_TRUE;
	return (used);
}

/*
 * The entry whose block was chosen as source turned out stale.  Move
 * it to index start so the next choice and the apply loop skip it.
 */
static void
dsl_clonedup_group_drop_src(dsl_clonedup_group_t *g, uint_t start,
    const dsl_clonedup_src_t *src)
{
	for (uint_t i = start; i < g->g_count; i++) {
		dsl_clonedup_entry_t *e = g->g_entries[i];

		if (DVA_EQUAL(&e->dce_dva, &src->dcs_dva) &&
		    e->dce_birth == src->dcs_birth) {
			g->g_entries[i] = g->g_entries[start];
			g->g_entries[start] = e;
			return;
		}
	}
}

/*
 * How many entries of one group the apply weighs together.  A group
 * is copies of one block and needs two of them to form a pair, so it
 * floors at two however small the per-txg cap is.  The tunable can
 * change at any time, so dsl_clonedup_order_index() reads it once,
 * sizes its borrowed buffer from it and hands the same value to every
 * take of the pass.
 */
static uint_t
dsl_clonedup_group_max(void)
{
	return (MIN(MAX(2, zfs_clonedup_apply_blocks_per_txg),
	    DCL_GROUP_MAX));
}

/* Is b another reference to a's block? */
static boolean_t
dsl_clonedup_same_ref(const dsl_clonedup_entry_t *a,
    const dsl_clonedup_entry_t *b)
{
	return (b != NULL && DVA_EQUAL(&a->dce_dva, &b->dce_dva) &&
	    a->dce_birth == b->dce_birth);
}

/*
 * e is the first reference to its block that the takes reach, and
 * next follows it in the index.  A block's references sort together,
 * so the rest are all still there.  Saved counts the block at one of
 * them, and this flags the others.  A block that a snapshot holds
 * through any reference frees nothing until the snapshot goes, so
 * the first snapshot-held reference carries the count, and the block
 * lands in saved_snapheld whatever order the objsets sort in.
 */
static void
dsl_clonedup_count_at(dsl_clonedup_t *dcl, dsl_clonedup_entry_t *e,
    dsl_clonedup_entry_t *next)
{
	dsl_clonedup_entry_t *c = e;
	dsl_clonedup_entry_t *n;
	boolean_t kept;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	/*
	 * The run never rewrites a source-only reference, so one
	 * keeps the block whatever happens to the rest, and none of
	 * them counts.  dsl_clonedup_group_take() notes one that
	 * sorts before e.
	 */
	kept = e->dce_birth == dcl->dcl_kept_birth &&
	    DVA_EQUAL(&e->dce_dva, &dcl->dcl_kept_dva);
	for (n = next; !kept && dsl_clonedup_same_ref(e, n);
	    n = AVL_NEXT(&dcl->dcl_index, n))
		kept = (n->dce_flags & DCE_F_SRCONLY) != 0;
	if (kept)
		c = NULL;
	if (!(e->dce_flags & DCE_F_SNAPHELD)) {
		for (n = next; c == e && dsl_clonedup_same_ref(e, n);
		    n = AVL_NEXT(&dcl->dcl_index, n)) {
			if ((n->dce_flags & (DCE_F_SNAPHELD |
			    DCE_F_SRCONLY)) == DCE_F_SNAPHELD)
				c = n;
		}
	}
	if (c != e)
		e->dce_flags |= DCE_F_REPEAT;
	for (n = next; dsl_clonedup_same_ref(e, n);
	    n = AVL_NEXT(&dcl->dcl_index, n)) {
		if (n != c && !(n->dce_flags & DCE_F_SRCONLY))
			n->dce_flags |= DCE_F_REPEAT;
	}
}

/*
 * Take the next group of equal-content candidates out of the index
 * into buf, which has room for max of them.  The entries now belong
 * to the caller.
 */
static boolean_t
dsl_clonedup_group_take(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    dsl_clonedup_group_t *g, dsl_clonedup_entry_t **buf, uint_t max)
{
	dsl_clonedup_entry_t *e;
	dsl_clonedup_entry_t *next;

	memset(g, 0, sizeof (*g));
	g->g_max = max;

	mutex_enter(&dcl->dcl_lock);
	if (!dcl->dcl_index_active || w->dcw_gen != dcl->dcl_gen ||
	    (e = avl_first(&dcl->dcl_index)) == NULL) {
		mutex_exit(&dcl->dcl_lock);
		return (B_FALSE);
	}
	g->g_key = e->dce_key;
	g->g_prop = e->dce_prop;
	g->g_entries = buf;
	while (e != NULL && e->dce_key == g->g_key &&
	    e->dce_prop == g->g_prop && g->g_count < g->g_max) {
		next = AVL_NEXT(&dcl->dcl_index, e);
		avl_remove(&dcl->dcl_index, e);
		if (e->dce_key == dcl->dcl_big_key)
			dcl->dcl_big_bytes = 0;
		dcl->dcl_nentries--;
		dcl->dcl_mem_used -= sizeof (*e);
		if (e->dce_src != NULL) {
			dcl->dcl_nsrc--;
			dcl->dcl_mem_used -=
			    sizeof (dsl_clonedup_src_t);
			if (g->g_src == NULL)
				g->g_src = e->dce_src;
			else
				kmem_free(e->dce_src,
				    sizeof (*e->dce_src));
			e->dce_src = NULL;
		}
		if (e->dce_flags & DCE_F_SRCONLY) {
			dcl->dcl_kept_dva = e->dce_dva;
			dcl->dcl_kept_birth = e->dce_birth;
		}
		/*
		 * References to one physical block share DVA[0] and
		 * physical birth, as zfs_dedupe_bp_same_block()
		 * checks, so they sort together and the takes reach
		 * them in a row.  At the first of them that can be a
		 * destination, dsl_clonedup_count_at() picks the one
		 * that carries the count.
		 */
		if (!(e->dce_flags & DCE_F_SRCONLY)) {
			dva_t *last = &dcl->dcl_take_dva;

			if (e->dce_birth != dcl->dcl_take_birth ||
			    !DVA_EQUAL(&e->dce_dva, last))
				dsl_clonedup_count_at(dcl, e, next);
			*last = e->dce_dva;
			dcl->dcl_take_birth = e->dce_birth;
		}
		g->g_entries[g->g_count++] = e;
		e = next;
	}
	dcl->dcl_apply_busy++;
	mutex_exit(&dcl->dcl_lock);
	return (B_TRUE);
}

static void
dsl_clonedup_group_free(dsl_clonedup_group_t *g)
{
	for (uint_t i = 0; i < g->g_count; i++) {
		if (g->g_entries[i] != NULL)
			kmem_cache_free(dsl_clonedup_entry_cache,
			    g->g_entries[i]);
	}
	if (g->g_src != NULL)
		kmem_free(g->g_src, sizeof (*g->g_src));
	memset(g, 0, sizeof (*g));
}

/*
 * Count n blocks in tx's txg and return B_TRUE, or commit tx and
 * return B_FALSE, with *waitp the txg that opens next on its own, or
 * 0 for none to wait for.
 */
static boolean_t
dsl_clonedup_pace(dmu_tx_t *tx, uint_t n, uint64_t *waitp)
{
	dsl_pool_t *dp = dmu_tx_pool(tx);
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	uint64_t cap = MAX(1, zfs_clonedup_apply_blocks_per_txg);
	uint64_t txg = dmu_tx_get_txg(tx);
	boolean_t room;
	boolean_t newest;

	mutex_enter(&dcl->dcl_lock);
	if (txg > dcl->dcl_apply_txg) {
		dcl->dcl_apply_txg = txg;
		dcl->dcl_apply_in_txg = 0;
	}
	newest = txg == dcl->dcl_apply_txg;
	room = newest && (dcl->dcl_apply_in_txg == 0 ||
	    dcl->dcl_apply_in_txg + n <= cap);
	if (room)
		dcl->dcl_apply_in_txg += n;
	mutex_exit(&dcl->dcl_lock);
	*waitp = 0;
	if (room)
		return (B_TRUE);
	dmu_tx_commit(tx);
	if (newest)
		*waitp = txg + 1;
	return (B_FALSE);
}

/*
 * The waits of a batch's commit, a nap at a time, so that a worker
 * asked to let go stops waiting: for txg to open, which it does on
 * its own, and for txg to sync, while the worker holds a transaction
 * in the txg after it.  B_FALSE says that the worker must let go, see
 * dsl_clonedup_let_go(), or that its run has ended, see
 * dsl_clonedup_stale().  A pool that suspends ends the second wait,
 * and txg_wait_synced_flags() then reports it.
 */
static boolean_t
dsl_clonedup_wait_open(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    uint64_t txg)
{
	dsl_pool_t *dp = dcl->dcl_dp;

	while (atomic_load_64(&dp->dp_tx.tx_open_txg) < txg) {
		if (dsl_clonedup_let_go(dcl, w) ||
		    dsl_clonedup_stale(dcl, w))
			return (B_FALSE);
		delay(MAX(1, MSEC_TO_TICK(DCL_BUDGET_NAP_MS)));
	}
	return (B_TRUE);
}

static boolean_t
dsl_clonedup_wait_synced(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, uint64_t txg)
{
	spa_t *spa = dcl->dcl_dp->dp_spa;

	while (spa_last_synced_txg(spa) < txg &&
	    !spa_suspended(spa)) {
		if (dsl_clonedup_let_go(dcl, w) ||
		    dsl_clonedup_stale(dcl, w))
			return (B_FALSE);
		delay(MAX(1, MSEC_TO_TICK(DCL_BUDGET_NAP_MS)));
	}
	return (B_TRUE);
}

/*
 * Count n blocks in tx's txg, or commit tx and wait for the next txg
 * to open on its own, a nap at a time.  ERESTART says that tx is
 * committed and the caller tries again, and EBUSY that it is
 * committed and the worker must let go, see dsl_clonedup_wait_open().
 */
int
dsl_clonedup_apply_paced(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, dmu_tx_t *tx, uint_t n)
{
	uint64_t wait;

	if (dsl_clonedup_pace(tx, n, &wait))
		return (0);
	if (wait != 0 && !dsl_clonedup_wait_open(dcl, w, wait))
		return (SET_ERROR(EBUSY));
	return (SET_ERROR(ERESTART));
}

/*
 * Wait for the txg before tx's to sync, a nap at a time.  EBUSY says
 * that the worker must let go, see dsl_clonedup_wait_synced().
 */
int
dsl_clonedup_apply_wait_prev(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, dmu_tx_t *tx)
{
	uint64_t txg = dmu_tx_get_txg(tx);

	if (!dsl_clonedup_wait_synced(dcl, w, txg - 1))
		return (SET_ERROR(EBUSY));
	return (txg_wait_synced_flags(dcl->dcl_dp, txg - 1,
	    TXG_WAIT_SUSPEND));
}

/*
 * dcl_gen only grows.  A worker that reads it a moment late learns of
 * the change at its next look, as it would from a locked read made
 * just before the change.
 */
static boolean_t
dsl_clonedup_stale(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w)
{
	return (w->dcw_gen != atomic_load_64(&dcl->dcl_gen));
}

static void
dsl_clonedup_stats_add(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    const dsl_clonedup_stats_t *st)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (w->dcw_gen != dcl->dcl_gen)
		return;
	p->dclp_groups += st->s_groups;
	p->dclp_candidates += st->s_candidates;
	p->dclp_applied += st->s_applied;
	p->dclp_bytes_saved += st->s_saved;
	p->dclp_bytes_saved_snapheld += st->s_saved_snapheld;
	p->dclp_skipped_stale += st->s_stale;
	p->dclp_skipped_dirty += st->s_dirty;
	p->dclp_skipped_differs += st->s_differs;
	p->dclp_skipped_busy += st->s_busy;
	p->dclp_skipped_policy += st->s_policy;
	p->dclp_skipped_other += st->s_other;
	p->dclp_freed_dsize += st->s_freed;
	dcl->dcl_flookups += st->s_flookups;
}

static void
dsl_clonedup_stats_fold(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    const dsl_clonedup_stats_t *st)
{
	mutex_enter(&dcl->dcl_lock);
	dsl_clonedup_stats_add(dcl, w, st);
	mutex_exit(&dcl->dcl_lock);
}

static void
dsl_clonedup_stats_sum(dsl_clonedup_stats_t *a,
    const dsl_clonedup_stats_t *b)
{
	a->s_groups += b->s_groups;
	a->s_candidates += b->s_candidates;
	a->s_applied += b->s_applied;
	a->s_saved += b->s_saved;
	a->s_saved_snapheld += b->s_saved_snapheld;
	a->s_stale += b->s_stale;
	a->s_dirty += b->s_dirty;
	a->s_differs += b->s_differs;
	a->s_busy += b->s_busy;
	a->s_policy += b->s_policy;
	a->s_other += b->s_other;
	a->s_freed += b->s_freed;
	a->s_flookups += b->s_flookups;
}

/*
 * What one transaction may hold.  Each clone reserves
 * brt_sync_dirty_est() of sync space, and a full
 * zfs_clonedup_apply_blocks_per_txg of them is more than a small
 * pool can reserve.  So a batch takes at most a quarter of the
 * dirty budget and a 64th of what the pool can still allocate: a
 * large pool still reaches the tunable, a small one gets a batch
 * it can afford.
 *
 * Each clone hold also counts memory, see dsl_clonedup_hold_mem().
 * dmu_tx_assign() retries for as long as a transaction's memory is
 * more than the ARC target, forever once it is more than the ARC
 * maximum, which zfs_arc_max cannot set below DMU_MAX_ACCESS.  With
 * 128K indirect blocks a one-block hold counts 131752 bytes, or
 * 262824 on the last block a level-1 block maps, where it counts the
 * next level-1 block too.  So a batch takes at most 256 clones, and a
 * transaction takes a further hold only while its holds count no more
 * than 131752 bytes for each clone the batch may take, 33728512 bytes
 * at most, see dsl_clonedup_batch_hold().  The first hold always goes
 * in and counts at most 434688.
 */
uint_t
dsl_clonedup_batch_max(dsl_clonedup_t *dcl)
{
	uint64_t want = MAX(1, zfs_clonedup_apply_blocks_per_txg);
	uint64_t ind = DMU_MAX_ACCESS >> (DN_MAX_INDBLKSHIFT + 1);
	uint64_t room;

	room = MIN(zfs_dirty_data_max / 4,
	    dsl_pool_adjustedsize(dcl->dcl_dp,
	    ZFS_SPACE_CHECK_NORMAL) / 64) /
	    brt_sync_dirty_est(dcl->dcl_dp->dp_spa);
	room = MIN(MAX(DCL_BATCH_MIN, room), ind);
	return ((uint_t)MIN(want, room));
}

/*
 * The memory dmu_tx_hold_clone_by_dnode() counts for a hold of blocks
 * lo to hi of an object whose level-1 blocks map 1 << epbs blocks
 * each: the dnode, the level-1 blocks from lo's to that of the block
 * after hi, and a brt_entry_t for each block.
 * dmu_tx_hold_free() counts no more for the same blocks, except for
 * an object whose block size is not a power of 2 and larger than the
 * hold, as a file grown since its pair was queued has.  It then also
 * counts a write of the block size.
 */
uint64_t
dsl_clonedup_hold_mem(uint_t epbs, uint64_t lo, uint64_t hi)
{
	uint64_t nl1 = ((hi + 1) >> epbs) - (lo >> epbs) + 1;

	return (DNODE_MIN_SIZE + (nl1 << (epbs + SPA_BLKPTRSHIFT)) +
	    (hi - lo + 1) * sizeof (brt_entry_t));
}

static void
dsl_clonedup_batch_init(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	uint_t nb;

	b->dcb_max = dsl_clonedup_batch_max(dcl);
	b->dcb_count = 0;
	b->dcb_ndst = 0;
	b->dcb_pend = vmem_alloc(sizeof (*b->dcb_pend) * b->dcb_max,
	    KM_SLEEP);
	b->dcb_dsts = vmem_alloc(sizeof (*b->dcb_dsts) * b->dcb_max,
	    KM_SLEEP);
	b->dcb_dstobj = vmem_alloc(sizeof (*b->dcb_dstobj) *
	    b->dcb_max, KM_SLEEP);
	nb = 64;
	while (nb < b->dcb_max)
		nb <<= 1;
	b->dcb_dstmask = nb - 1;
	b->dcb_dsthash = vmem_zalloc(sizeof (*b->dcb_dsthash) * nb,
	    KM_SLEEP);
	b->dcb_dstnext = vmem_alloc(sizeof (*b->dcb_dstnext) *
	    b->dcb_max, KM_SLEEP);
}

static void
dsl_clonedup_batch_fini(dsl_clonedup_worker_t *w)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;

	if (b->dcb_pend != NULL)
		vmem_free(b->dcb_pend,
		    sizeof (*b->dcb_pend) * b->dcb_max);
	if (b->dcb_dsts != NULL)
		vmem_free(b->dcb_dsts,
		    sizeof (*b->dcb_dsts) * b->dcb_max);
	if (b->dcb_dstobj != NULL)
		vmem_free(b->dcb_dstobj,
		    sizeof (*b->dcb_dstobj) * b->dcb_max);
	if (b->dcb_dsthash != NULL)
		vmem_free(b->dcb_dsthash,
		    sizeof (*b->dcb_dsthash) * (b->dcb_dstmask + 1));
	if (b->dcb_dstnext != NULL)
		vmem_free(b->dcb_dstnext,
		    sizeof (*b->dcb_dstnext) * b->dcb_max);
	b->dcb_pend = NULL;
	b->dcb_dsts = NULL;
	b->dcb_dstobj = NULL;
	b->dcb_dsthash = NULL;
	b->dcb_dstnext = NULL;
	b->dcb_dstmask = 0;
	b->dcb_max = 0;
	b->dcb_count = 0;
	b->dcb_ndst = 0;
}

/*
 * Whether a snapshot of os has passed its check, which sets
 * ds_trysnap_txg in open context, and may still sync in a txg before
 * txg.  Once on disk such a snapshot holds the old blocks of os that
 * a transaction in txg replaces.  The check runs in a transaction
 * that holds its txg open, so the answer is complete for a txg only
 * once that txg has quiesced.  A caller that needs txg - 1 covered
 * first sees spa_syncing_txg() reach it, and the barrier keeps that
 * read ahead of this one.
 */
static boolean_t
dsl_clonedup_snap_pending(objset_t *os, uint64_t txg)
{
	uint64_t snap;

	membar_consumer();
	snap = dmu_objset_ds(os)->ds_trysnap_txg;
	return (snap < txg &&
	    snap > spa_last_synced_txg(dmu_objset_spa(os)));
}

/*
 * Whether the head of ds's dsl_dir has a snapshot and nothing written
 * since its latest one, as dsl_dataset_modified_since_snap() tells
 * zfs receive.  ds is the head or one of its snapshots, and the
 * caller holds the pool's config lock.  Such a head is never a
 * destination.  All its data sits in that snapshot, so a redirect
 * there would write past the snapshot, grow USED and free nothing.
 * Its blocks still serve as sources, as those of a clonedup=source
 * dataset do.  A clone with no snapshot of its own compares with
 * its origin.  Any other head with no snapshot of its own has
 * $ORIGIN@$ORIGIN as its previous one, which has no objset to
 * compare, so such a head counts as changed.
 */
static boolean_t
dsl_clonedup_unchanged(dsl_dataset_t *ds)
{
	dsl_pool_t *dp = ds->ds_dir->dd_pool;
	dsl_dataset_t *head = ds;
	boolean_t unchanged;

	ASSERT(dsl_pool_config_held(dp));
	if (ds->ds_is_snapshot && dsl_dataset_hold_obj(dp,
	    dsl_dir_phys(ds->ds_dir)->dd_head_dataset_obj, FTAG,
	    &head) != 0)
		return (B_FALSE);
	unchanged = head->ds_prev != NULL &&
	    head->ds_prev != dp->dp_origin_snap &&
	    !dsl_dataset_modified_since_snap(head, head->ds_prev);
	if (head != ds)
		dsl_dataset_rele(head, FTAG);
	return (unchanged);
}

/*
 * dsl_clonedup_unchanged() for the walk, which visits every snapshot
 * of a dsl_dir and needs the same answer for each.  The walk runs in
 * sync pass 1, after the txg's datasets and sync tasks, so the answer
 * holds until the next txg.  The walk keeps it per dsl_dir until
 * then, as dsl_clonedup_ds_info() keeps a dataset's facts.
 */
boolean_t
dsl_clonedup_walk_unchanged(dsl_dataset_t *ds)
{
	dsl_pool_t *dp = ds->ds_dir->dd_pool;
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	uint64_t txg = spa_syncing_txg(dp->dp_spa);
	dsl_clonedup_unch_t probe;
	dsl_clonedup_unch_t *u;
	avl_index_t where;
	boolean_t unchanged;

	if (dcl->dcl_unch_txg != txg) {
		dsl_clonedup_unch_vacate(dcl);
		dcl->dcl_unch_txg = txg;
	}
	probe.dcn_dir = ds->ds_dir->dd_object;
	u = avl_find(&dcl->dcl_unch, &probe, &where);
	if (u != NULL)
		return (u->dcn_unchanged);
	unchanged = dsl_clonedup_unchanged(ds);
	if (avl_numnodes(&dcl->dcl_unch) < DCL_DSINFO_MAX) {
		u = kmem_alloc(sizeof (*u), KM_SLEEP);
		u->dcn_dir = probe.dcn_dir;
		u->dcn_unchanged = unchanged;
		avl_insert(&dcl->dcl_unch, u, where);
	}
	return (unchanged);
}

/*
 * Whether a snapshot of os will hold bp when tx's txg syncs, so that
 * a punch of bp in tx would free nothing.  dsl_clonedup_punch_one()
 * asks before it has a transaction, which misses a snapshot whose
 * check runs after that.  A real run asks again here, in the punch's
 * transaction, after the wait dsl_clonedup_batch_flush() makes for
 * the same reason, and EBUSY says that the worker must let go
 * meanwhile.  A snapshot in tx's own txg syncs after the punch and
 * does not hold bp.
 */
int
dsl_clonedup_punch_held(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, objset_t *os, const blkptr_t *bp,
    dmu_tx_t *tx, boolean_t *heldp)
{
	dsl_pool_t *dp = dmu_objset_pool(os);
	uint64_t txg = dmu_tx_get_txg(tx);
	int err;

	if (spa_syncing_txg(dp->dp_spa) < txg - 1 ||
	    dsl_clonedup_snap_pending(os, txg)) {
		err = dsl_clonedup_apply_wait_prev(dcl, w, tx);
		if (err != 0)
			return (err);
	}
	*heldp = BP_GET_BIRTH(bp) <= dsl_dataset_phys(
	    dmu_objset_ds(os))->ds_prev_snap_txg;
	return (0);
}

/*
 * Punch one all-zero source, or in a dry run check the punch and
 * count it.  The worker's batch is empty, so taking a handle cannot
 * re-enter a flush.  A punch that does not happen counts as the skip
 * dsl_clonedup_group_process() counts for a destination.
 */
static void
dsl_clonedup_punch_one(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    const dsl_clonedup_loc_t *sl, const blkptr_t *sbp,
    boolean_t dryrun, dsl_clonedup_stats_t *st)
{
	dsl_clonedup_dsinfo_t di;
	zfs_clonedup_dst_t *dst;
	zfs_clonedup_result_t res = ZCR_ERROR;
	uint64_t freed = 0;
	objset_t *os;
	int err;

	if (dsl_clonedup_ds_info(dcl, w, sl->l_objset, &di) != 0) {
		st->s_stale++;
		return;
	}
	if (di.di_snapshot || di.di_mode != ZFS_CLONEDUP_ON ||
	    (di.di_inconsistent &&
	    sl->l_objset != dcl->dcl_recv_dsobj)) {
		st->s_policy++;
		return;
	}
	while ((err = dsl_clonedup_dst_hold(dcl, w, sl->l_objset,
	    sl->l_object, &dst)) == ERESTART)
		dsl_clonedup_yield_release(dcl, w);
	if (err == 0) {
		os = zfs_clonedup_dst_objset(dst);
		/*
		 * The walk leaves a source that a snapshot holds
		 * whole, see dsl_clonedup_group_process().  One
		 * taken since holds it too, and one on its way may.
		 * Either way the punch would free nothing, and it
		 * counts as stale, as a source changed since does.
		 * A real run asks again in the punch's transaction,
		 * see dsl_clonedup_punch_held(), and a dry run
		 * takes the answer as it stands.
		 */
		if (BP_GET_BIRTH(sbp) <= dsl_dataset_phys(
		    dmu_objset_ds(os))->ds_prev_snap_txg ||
		    dsl_clonedup_snap_pending(os, UINT64_MAX)) {
			st->s_stale++;
			return;
		}
		if (!dryrun)
			freed = dsl_clonedup_freed(dcl, sbp, st);
		err = zfs_clonedup_dst_apply(dcl, w, dst, sl->l_blkid,
		    sbp, os, sl->l_object,
		    sl->l_blkid, sbp, B_TRUE, dryrun, &res);
	} else if (dsl_clonedup_err_moved(err)) {
		st->s_stale++;
		return;
	}
	if (err == EBUSY || err == EINTR || err == EAGAIN ||
	    err == EDEADLK) {
		st->s_busy++;
	} else if (err == EROFS || err == EPERM || err == ENOSPC) {
		st->s_policy++;
	} else if (err != 0) {
		st->s_other++;
	} else if (res == ZCR_APPLIED) {
		st->s_applied++;
		st->s_saved += BP_GET_ASIZE(sbp);
		if (!dryrun) {
			DCL_BUMP(dcl, DCK_PUNCHED, 1);
			st->s_freed += freed;
		}
	} else if (res == ZCR_SRC_STALE || res == ZCR_DST_STALE) {
		st->s_stale++;
	} else if (res == ZCR_SRC_DIRTY || res == ZCR_DST_DIRTY) {
		st->s_dirty++;
	} else {
		ASSERT(0);
		st->s_other++;
	}
}

/*
 * Every block of an all-zero group becomes a hole, so the copy kept
 * as their source ends up holding zeros nothing refers to.  The
 * apply punches it too, or a scrub would keep reading it, but only
 * once every candidate is done.  A later batch of the group still
 * verifies against the source, and a destination that found a hole
 * there would take itself as the source and be skipped.  A real run
 * keeps each source here once, however many batches name it, for
 * dsl_clonedup_punch_srcs().  A dry run punches nothing and counts
 * the punch here.
 */
static void
dsl_clonedup_batch_punch_src(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, uint_t n, dsl_clonedup_stats_t *st)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	const blkptr_t *last = NULL;

	ASSERT0(b->dcb_count);
	for (uint_t i = 0; i < n; i++) {
		dsl_clonedup_pend_t *pd = &b->dcb_pend[i];
		dsl_clonedup_loc_t sl = { b->dcb_srcobj,
		    pd->dcp_sobject, pd->dcp_sblkid };
		dsl_clonedup_punch_t *u;
		avl_index_t where;

		if (!pd->dcp_src_punch)
			continue;
		if (last != NULL &&
		    zfs_dedupe_bp_same_block(&pd->dcp_sbp, last))
			continue;
		last = &pd->dcp_sbp;

		if (b->dcb_dryrun) {
			dsl_clonedup_punch_one(dcl, w, &sl,
			    &pd->dcp_sbp, B_TRUE, st);
			continue;
		}
		u = kmem_alloc(sizeof (*u), KM_SLEEP);
		u->dcu_loc = sl;
		u->dcu_bp = pd->dcp_sbp;
		mutex_enter(&dcl->dcl_lock);
		if (w->dcw_gen == dcl->dcl_gen &&
		    avl_find(&dcl->dcl_punch, u, &where) == NULL) {
			avl_insert(&dcl->dcl_punch, u, where);
			dcl->dcl_mem_used += sizeof (*u);
			u = NULL;
		}
		mutex_exit(&dcl->dcl_lock);
		if (u != NULL)
			kmem_free(u, sizeof (*u));
	}
}

/*
 * Punch the sources dsl_clonedup_batch_punch_src() kept.  The apply
 * has taken every candidate and every worker has flushed, so nothing
 * reads them any more.  This holds dcl_apply_busy until its counts
 * are folded in, so the partition cannot end under it.  A cancel
 * leaves the rest for the thread's next run.
 */
static void
dsl_clonedup_punch_srcs(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    zthr_t *zthr)
{
	dsl_clonedup_stats_t st = { 0 };
	dsl_clonedup_punch_t *u;

	mutex_enter(&dcl->dcl_lock);
	if (w->dcw_gen != dcl->dcl_gen || dcl->dcl_nentries != 0 ||
	    avl_is_empty(&dcl->dcl_punch)) {
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	dcl->dcl_apply_busy++;
	mutex_exit(&dcl->dcl_lock);
	dsl_clonedup_src_rele(dcl, w);
	while (!dsl_clonedup_stop(dcl, zthr)) {
		dsl_clonedup_yield_release(dcl, w);
		mutex_enter(&dcl->dcl_lock);
		u = NULL;
		if (w->dcw_gen == dcl->dcl_gen &&
		    (u = avl_first(&dcl->dcl_punch)) != NULL) {
			avl_remove(&dcl->dcl_punch, u);
			dcl->dcl_mem_used -= sizeof (*u);
		}
		mutex_exit(&dcl->dcl_lock);
		if (u == NULL)
			break;
		dsl_clonedup_punch_one(dcl, w, &u->dcu_loc,
		    &u->dcu_bp, B_FALSE, &st);
		kmem_free(u, sizeof (*u));
	}
	dsl_clonedup_stats_fold(dcl, w, &st);
	mutex_enter(&dcl->dcl_lock);
	if (dcl->dcl_apply_busy > 0)
		dcl->dcl_apply_busy--;
	mutex_exit(&dcl->dcl_lock);
}

/* Bytes the run booked against dsl_dir dir in txgs after synced. */
static uint64_t
dsl_clonedup_qdir_held(dsl_clonedup_t *dcl, uint64_t dir,
    uint64_t synced)
{
	dsl_clonedup_qdir_t probe;
	dsl_clonedup_qdir_t *q;
	uint64_t held = 0;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	probe.dqd_dir = dir;
	if ((q = avl_find(&dcl->dcl_qdirs, &probe, NULL)) == NULL)
		return (0);
	for (int i = 0; i < TXG_SIZE; i++) {
		if (q->dqd_txg[i] > synced)
			held += q->dqd_grow[i];
	}
	return (held);
}

static void
dsl_clonedup_qdir_add(dsl_clonedup_qdir_t *q, uint64_t txg,
    uint64_t grow)
{
	int t = txg & TXG_MASK;

	if (q->dqd_txg[t] != txg) {
		q->dqd_txg[t] = txg;
		q->dqd_grow[t] = 0;
	}
	q->dqd_grow[t] += grow;
}

/*
 * A rename's sync task is about to move dd under newparent.  The
 * datasets of the rename's txg have synced, so what the run booked
 * under dd in that txg is in dd's usage on disk, which the task
 * moves.  What it booked in a later txg went against the old way up,
 * and its growth lands on the new one when that txg syncs, so it
 * moves now.  dd's own entry holds the sum of it.  A dry run's
 * bookings move the same way, all of them.  Every booking walks the
 * way up under dp_config_rwlock, which the task holds as writer.
 */
void
dsl_clonedup_dir_rename(dsl_dir_t *dd, dsl_dir_t *newparent,
    dmu_tx_t *tx)
{
	dsl_clonedup_t *dcl = dd->dd_pool->dp_clonedup;
	uint64_t txg = dmu_tx_get_txg(tx);
	dsl_clonedup_qdir_t *qspare = NULL;
	dsl_clonedup_dry_t *dspare = NULL;
	dsl_clonedup_qdir_t qprobe;
	dsl_clonedup_dry_t dprobe;
	dsl_clonedup_qdir_t *m;
	dsl_clonedup_qdir_t *q;
	dsl_clonedup_dry_t *dm;
	dsl_clonedup_dry_t *d;
	avl_index_t where;
	dsl_dir_t *p;

	ASSERT(dsl_pool_config_held_writer(dd->dd_pool));
	mutex_enter(&dcl->dcl_lock);
	for (;;) {
		qprobe.dqd_dir = dd->dd_object;
		m = avl_find(&dcl->dcl_qdirs, &qprobe, NULL);
		for (p = newparent; m != NULL && p != NULL;
		    p = p->dd_parent) {
			qprobe.dqd_dir = p->dd_object;
			if (avl_find(&dcl->dcl_qdirs, &qprobe,
			    &where) == NULL)
				break;
		}
		if (m == NULL || p == NULL)
			break;
		if (qspare != NULL) {
			qspare->dqd_dir = p->dd_object;
			avl_insert(&dcl->dcl_qdirs, qspare, where);
			qspare = NULL;
			continue;
		}
		mutex_exit(&dcl->dcl_lock);
		qspare = kmem_zalloc(sizeof (*qspare), KM_SLEEP);
		mutex_enter(&dcl->dcl_lock);
	}
	for (int i = 0; m != NULL && i < TXG_SIZE; i++) {
		uint64_t x = m->dqd_txg[i];
		uint64_t g = m->dqd_grow[i];

		if (x <= txg || g == 0)
			continue;
		for (p = dd->dd_parent; p != NULL; p = p->dd_parent) {
			qprobe.dqd_dir = p->dd_object;
			q = avl_find(&dcl->dcl_qdirs, &qprobe, NULL);
			ASSERT3P(q, !=, NULL);
			ASSERT3U(q->dqd_txg[i], ==, x);
			ASSERT3U(q->dqd_grow[i], >=, g);
			q->dqd_grow[i] -= g;
		}
		for (p = newparent; p != NULL; p = p->dd_parent) {
			qprobe.dqd_dir = p->dd_object;
			q = avl_find(&dcl->dcl_qdirs, &qprobe, NULL);
			dsl_clonedup_qdir_add(q, x, g);
		}
	}
	for (;;) {
		dsl_clonedup_dry_key(&dprobe, DCD_DIR, dd->dd_object,
		    0, 0);
		dm = avl_find(&dcl->dcl_dry, &dprobe, NULL);
		for (p = newparent; dm != NULL && p != NULL;
		    p = p->dd_parent) {
			dsl_clonedup_dry_key(&dprobe, DCD_DIR,
			    p->dd_object, 0, 0);
			if (avl_find(&dcl->dcl_dry, &dprobe,
			    &where) == NULL)
				break;
		}
		if (dm == NULL || p == NULL)
			break;
		if (dspare != NULL) {
			memcpy(dspare->dcd_key, dprobe.dcd_key,
			    sizeof (dprobe.dcd_key));
			avl_insert(&dcl->dcl_dry, dspare, where);
			dspare = NULL;
			continue;
		}
		mutex_exit(&dcl->dcl_lock);
		dspare = kmem_zalloc(sizeof (*dspare), KM_SLEEP);
		mutex_enter(&dcl->dcl_lock);
	}
	for (p = dd->dd_parent; dm != NULL && p != NULL;
	    p = p->dd_parent) {
		dsl_clonedup_dry_key(&dprobe, DCD_DIR, p->dd_object,
		    0, 0);
		d = avl_find(&dcl->dcl_dry, &dprobe, NULL);
		if (d != NULL)
			d->dcd_grow -= MIN(d->dcd_grow, dm->dcd_grow);
	}
	for (p = newparent; dm != NULL && p != NULL;
	    p = p->dd_parent) {
		dsl_clonedup_dry_key(&dprobe, DCD_DIR, p->dd_object,
		    0, 0);
		d = avl_find(&dcl->dcl_dry, &dprobe, NULL);
		d->dcd_grow += dm->dcd_grow;
	}
	mutex_exit(&dcl->dcl_lock);
	if (qspare != NULL)
		kmem_free(qspare, sizeof (*qspare));
	if (dspare != NULL)
		kmem_free(dspare, sizeof (*dspare));
}

/*
 * What dsl_clonedup_quota_take() booked for one pair, against every
 * dsl_dir on its way up, for dsl_clonedup_quota_done().
 */
typedef struct dsl_clonedup_qtake {
	uint64_t	dqt_grow;
} dsl_clonedup_qtake_t;

/*
 * A redirect of a block that a snapshot also holds leaves the old
 * block on the head's deadlist and charges the clone to the head, so
 * USED grows by the block in the head's dsl_dir and in every
 * ancestor.  The referenced bytes, the owner's usage and the pool's
 * free space do not change.  A clone that zfs_clone_range() makes
 * over such a block is charged the same way.  dmu_tx_count_clone()
 * holds only the indirect blocks, and zfs_clone_range() refuses only
 * an owner already over its quota, so dmu_tx_assign() never sees the
 * data.  Each quota on the way up therefore needs room for the
 * growth, the deflated size that dsl_dataset_block_born() charges.
 * The room is the quota less the dsl_dir's usage on disk and less
 * what the run booked against that dsl_dir in txgs that have not
 * synced.  A booking goes against every dsl_dir on the way up, with
 * a quota or not, as dsl_clonedup_dry_take() books.  So only the
 * quotas on its own way up count it, and so does a quota set before
 * its txg syncs.  The walk and the booking hold dp_config_rwlock,
 * which a rename's sync task holds as writer when it moves the
 * bookings, see dsl_clonedup_dir_rename().  dcl_lock keeps two
 * workers from taking the same room.  The booking comes before the
 * clone's last checks, so *qt says what it took, and
 * dsl_clonedup_quota_done() settles it once the pair is done.
 */
static boolean_t
dsl_clonedup_quota_take(dsl_clonedup_t *dcl, objset_t *os,
    const blkptr_t *bp, dmu_tx_t *tx, dsl_clonedup_qtake_t *qt)
{
	dsl_pool_t *dp = dcl->dcl_dp;
	dsl_dir_t *dd = dmu_objset_ds(os)->ds_dir;
	uint64_t synced = spa_last_synced_txg(dp->dp_spa);
	uint64_t txg = dmu_tx_get_txg(tx);
	uint64_t grow = bp_get_dsize(dp->dp_spa, bp);
	dsl_clonedup_qdir_t *spare = NULL;
	dsl_clonedup_qdir_t probe;
	dsl_clonedup_qdir_t *q;
	avl_index_t where;
	boolean_t ok;
	dsl_dir_t *d;

	memset(qt, 0, sizeof (*qt));
	dsl_pool_config_enter(dp, FTAG);
	mutex_enter(&dcl->dcl_lock);
	for (;;) {
		ok = B_TRUE;
		for (d = dd; d != NULL; d = d->dd_parent) {
			uint64_t quota = dsl_dir_phys(d)->dd_quota;
			uint64_t used;

			if (quota == 0)
				continue;
			mutex_enter(&d->dd_lock);
			used = dsl_dir_phys(d)->dd_used_bytes;
			mutex_exit(&d->dd_lock);
			used += dsl_clonedup_qdir_held(dcl,
			    d->dd_object, synced);
			if (used >= quota || quota - used < grow)
				ok = B_FALSE;
		}
		if (!ok)
			break;
		for (d = dd; d != NULL; d = d->dd_parent) {
			probe.dqd_dir = d->dd_object;
			if (avl_find(&dcl->dcl_qdirs, &probe,
			    &where) == NULL)
				break;
		}
		if (d == NULL)
			break;
		if (spare != NULL) {
			spare->dqd_dir = d->dd_object;
			avl_insert(&dcl->dcl_qdirs, spare, where);
			spare = NULL;
			continue;
		}
		mutex_exit(&dcl->dcl_lock);
		spare = kmem_zalloc(sizeof (*spare), KM_SLEEP);
		mutex_enter(&dcl->dcl_lock);
	}
	for (d = dd; ok && d != NULL; d = d->dd_parent) {
		probe.dqd_dir = d->dd_object;
		q = avl_find(&dcl->dcl_qdirs, &probe, NULL);
		dsl_clonedup_qdir_add(q, txg, grow);
	}
	mutex_exit(&dcl->dcl_lock);
	dsl_pool_config_exit(dp, FTAG);
	if (spare != NULL)
		kmem_free(spare, sizeof (*spare));
	if (ok)
		qt->dqt_grow = grow;
	return (ok);
}

/*
 * A pair that dsl_clonedup_quota_take() booked bytes for has ended
 * with res.  A clone shows its growth to other writers, and to the
 * check of zfs set quota, through dsl_dir_willuse_space(), until it
 * syncs.  dsl_clonedup_space_towrite() keeps the tests of the pool's
 * free space from counting it.  A reservation on the way up can stop
 * some of the growth short of the root, so with one there dcl_towrite
 * does not record the growth, and the root counts it as a write's.
 * The config lock keeps the reservations as they are meanwhile.  Any
 * other end gives the booking back to every dsl_dir on the way up,
 * where a rename since has moved it, so the pairs after it see the
 * room it left.
 */
static void
dsl_clonedup_quota_done(dsl_clonedup_t *dcl, objset_t *os,
    dsl_clonedup_qtake_t *qt, zfs_clonedup_result_t res,
    dmu_tx_t *tx)
{
	dsl_dir_t *dd = dmu_objset_ds(os)->ds_dir;
	uint64_t txg = dmu_tx_get_txg(tx);
	dsl_clonedup_qdir_t probe;
	dsl_clonedup_qdir_t *q;
	int t = txg & TXG_MASK;

	if (qt->dqt_grow == 0)
		return;
	if (res == ZCR_APPLIED) {
		boolean_t whole = B_TRUE;

		dsl_pool_config_enter(dcl->dcl_dp, FTAG);
		for (dsl_dir_t *d = dd; d->dd_parent != NULL;
		    d = d->dd_parent) {
			if (dsl_dir_phys(d)->dd_reserved != 0)
				whole = B_FALSE;
		}
		dsl_dir_willuse_space(dd, qt->dqt_grow, tx);
		dsl_pool_config_exit(dcl->dcl_dp, FTAG);
		if (whole) {
			membar_producer();
			mutex_enter(&dcl->dcl_lock);
			if (dcl->dcl_towrite_txg[t] != txg) {
				dcl->dcl_towrite[t] = 0;
				membar_producer();
				dcl->dcl_towrite_txg[t] = txg;
			}
			atomic_add_64(&dcl->dcl_towrite[t],
			    qt->dqt_grow);
			mutex_exit(&dcl->dcl_lock);
		}
	} else {
		dsl_pool_config_enter(dcl->dcl_dp, FTAG);
		mutex_enter(&dcl->dcl_lock);
		for (dsl_dir_t *d = dd; d != NULL; d = d->dd_parent) {
			probe.dqd_dir = d->dd_object;
			q = avl_find(&dcl->dcl_qdirs, &probe, NULL);
			ASSERT3P(q, !=, NULL);
			ASSERT3U(q->dqd_txg[t], ==, txg);
			ASSERT3U(q->dqd_grow[t], >=, qt->dqt_grow);
			q->dqd_grow[t] -= qt->dqt_grow;
		}
		mutex_exit(&dcl->dcl_lock);
		dsl_pool_config_exit(dcl->dcl_dp, FTAG);
	}
	memset(qt, 0, sizeof (*qt));
}

/*
 * The dd_space_towrite of dd, the root dsl_dir, and in *growthp the
 * part of it that is the growth of the redirects that
 * dsl_clonedup_quota_done() put in flight.  A redirect allocates
 * nothing: when its txg syncs, the BRT adds the block to the pool's
 * size as USED grows by it.  So the tests of the pool's free space
 * in dsl_dir.c take *growthp out of the writes in flight and add
 * nothing to the pool's size.  Each txg reads its record before its
 * slot of dd_space_towrite, which a redirect adds to first, and
 * counts no more growth than that slot holds.  A redirect that
 * lands between the two reads counts as a write, a slot cleared
 * between them counts as neither, and a txg that has synced counts
 * no growth.
 */
uint64_t
dsl_clonedup_space_towrite(dsl_dir_t *dd, uint64_t *growthp)
{
	dsl_clonedup_t *dcl = dd->dd_pool->dp_clonedup;
	uint64_t synced = spa_last_synced_txg(dd->dd_pool->dp_spa);
	uint64_t space = 0;

	*growthp = 0;
	for (int t = 0; t < TXG_SIZE; t++) {
		uint64_t grow = 0;
		uint64_t towrite;

		if (dcl != NULL && dcl->dcl_towrite_txg[t] > synced) {
			membar_consumer();
			grow = dcl->dcl_towrite[t];
		}
		membar_consumer();
		towrite = dd->dd_space_towrite[t];
		space += towrite;
		*growthp += MIN(grow, towrite);
	}
	return (space);
}

/*
 * dmu_tx_assign() found a quota, or the pool, out of room.  Its test
 * leaves out the transaction's own reservation, so a smaller batch
 * would fail the same way, as would zfs_clone_range().  Skip the
 * clones, and mark them dropped the way a failed verify does.  The
 * punches only free space, so they stay for a netfree transaction.
 * Returns how many stay.
 */
static uint_t
dsl_clonedup_batch_refuse(dsl_clonedup_worker_t *w,
    dsl_clonedup_stats_t *st)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	uint_t left = 0;

	for (uint_t i = 0; i < b->dcb_count; i++) {
		dsl_clonedup_pend_t *pd = &b->dcb_pend[i];

		if (pd->dcp_drop)
			continue;
		if (pd->dcp_punch) {
			left++;
		} else {
			pd->dcp_drop = B_TRUE;
			st->s_policy++;
		}
	}
	return (left);
}

/* Bytes a dry run has booked against dd, see dsl_clonedup_dry_t. */
static uint64_t
dsl_clonedup_dry_booked(dsl_clonedup_t *dcl, dsl_dir_t *dd)
{
	dsl_clonedup_dry_t probe;
	dsl_clonedup_dry_t *d;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	dsl_clonedup_dry_key(&probe, DCD_DIR, dd->dd_object, 0, 0);
	d = avl_find(&dcl->dcl_dry, &probe, NULL);
	return (d != NULL ? d->dcd_grow : 0);
}

/*
 * Whether dmu_tx_assign() would find no room for a batch of clones
 * into os.  A dry run assigns no tx, so this makes the test
 * dsl_dir_tempreserve_space() makes on a quiet pool.  A refquota, or
 * a quota on the way up, is already reached, or the pool's unreserved
 * space is used up.  The growth the run booked counts as used,
 * except where the pool's space is the limit, as for a real run,
 * see dsl_clonedup_space_towrite().  A real run then skips the
 * batch's clones, see dsl_clonedup_batch_refuse().  The
 * walk holds dp_config_rwlock, as dsl_clonedup_dry_take() does.
 */
static boolean_t
dsl_clonedup_dry_full(dsl_clonedup_t *dcl, objset_t *os)
{
	dsl_dataset_t *ds = dmu_objset_ds(os);
	boolean_t full = B_FALSE;
	uint64_t used;
	uint64_t rsrv;

	if (dsl_dataset_check_quota(ds, B_TRUE, 1, 0, &used,
	    &rsrv) == EDQUOT)
		return (B_TRUE);
	dsl_pool_config_enter(dcl->dcl_dp, FTAG);
	for (dsl_dir_t *d = ds->ds_dir; d != NULL;
	    d = d->dd_parent) {
		uint64_t quota = dsl_dir_phys(d)->dd_quota;
		uint64_t booked;

		if (d != ds->ds_dir) {
			mutex_enter(&d->dd_lock);
			used = dsl_dir_phys(d)->dd_used_bytes;
			mutex_exit(&d->dd_lock);
		}
		mutex_enter(&dcl->dcl_lock);
		booked = dsl_clonedup_dry_booked(dcl, d);
		mutex_exit(&dcl->dcl_lock);
		used += booked;
		if (d->dd_parent == NULL) {
			uint64_t avail = dsl_pool_unreserved_space(
			    dcl->dcl_dp, ZFS_SPACE_CHECK_NORMAL);

			if (quota == 0 || avail < quota) {
				quota = avail;
				used -= booked;
			}
		}
		if (quota != 0 && used >= quota) {
			full = B_TRUE;
			break;
		}
		/* a reservation keeps the parent out of it */
		if ((d == ds->ds_dir && rsrv != 0) ||
		    dsl_dir_phys(d)->dd_reserved > used)
			break;
	}
	dsl_pool_config_exit(dcl->dcl_dp, FTAG);
	return (full);
}

/*
 * dsl_clonedup_quota_take() for a dry run, which has no tx.  The
 * growth is booked against every dsl_dir on the way up, so the room
 * later redirects and dsl_clonedup_dry_full() see has it taken out.
 * A dsl_dir booked for the first time gets its node with dcl_lock
 * dropped, and the room is measured again after that.  The walk and
 * the booking hold dp_config_rwlock, as the real run's do.
 */
static boolean_t
dsl_clonedup_dry_take(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    objset_t *os, const blkptr_t *bp)
{
	dsl_dir_t *dd = dmu_objset_ds(os)->ds_dir;
	uint64_t grow = bp_get_dsize(dcl->dcl_dp->dp_spa, bp);
	dsl_clonedup_dry_t *spare = NULL;
	dsl_clonedup_dry_t probe;
	dsl_clonedup_dry_t *d;
	avl_index_t where;
	dsl_dir_t *p;
	boolean_t ok;

	dsl_pool_config_enter(dcl->dcl_dp, FTAG);
	mutex_enter(&dcl->dcl_lock);
	for (;;) {
		uint64_t room = UINT64_MAX;

		ok = w->dcw_gen == dcl->dcl_gen;
		for (p = dd; ok && p != NULL; p = p->dd_parent) {
			uint64_t quota = dsl_dir_phys(p)->dd_quota;
			uint64_t used;

			if (quota == 0)
				continue;
			mutex_enter(&p->dd_lock);
			used = dsl_dir_phys(p)->dd_used_bytes;
			mutex_exit(&p->dd_lock);
			used += dsl_clonedup_dry_booked(dcl, p);
			room = MIN(room,
			    quota > used ? quota - used : 0);
		}
		ok = ok && grow <= room;
		for (p = dd; ok && p != NULL; p = p->dd_parent) {
			dsl_clonedup_dry_key(&probe, DCD_DIR,
			    p->dd_object, 0, 0);
			if (avl_find(&dcl->dcl_dry, &probe,
			    &where) == NULL)
				break;
		}
		if (!ok || p == NULL)
			break;
		if (spare != NULL) {
			memcpy(spare->dcd_key, probe.dcd_key,
			    sizeof (probe.dcd_key));
			avl_insert(&dcl->dcl_dry, spare, where);
			spare = NULL;
			continue;
		}
		mutex_exit(&dcl->dcl_lock);
		spare = kmem_zalloc(sizeof (*spare), KM_SLEEP);
		mutex_enter(&dcl->dcl_lock);
	}
	for (p = dd; ok && p != NULL; p = p->dd_parent) {
		dsl_clonedup_dry_key(&probe, DCD_DIR, p->dd_object,
		    0, 0);
		d = avl_find(&dcl->dcl_dry, &probe, NULL);
		d->dcd_grow += grow;
	}
	mutex_exit(&dcl->dcl_lock);
	dsl_pool_config_exit(dcl->dcl_dp, FTAG);
	if (spare != NULL)
		kmem_free(spare, sizeof (*spare));
	return (ok);
}

/*
 * Give back what dsl_clonedup_dry_take() booked for a pair that a
 * real run would not clone after all.
 */
static void
dsl_clonedup_dry_give(dsl_clonedup_t *dcl, objset_t *os,
    const blkptr_t *bp)
{
	uint64_t grow = bp_get_dsize(dcl->dcl_dp->dp_spa, bp);
	dsl_clonedup_dry_t probe;
	dsl_clonedup_dry_t *d;

	dsl_pool_config_enter(dcl->dcl_dp, FTAG);
	mutex_enter(&dcl->dcl_lock);
	for (dsl_dir_t *p = dmu_objset_ds(os)->ds_dir; p != NULL;
	    p = p->dd_parent) {
		dsl_clonedup_dry_key(&probe, DCD_DIR, p->dd_object,
		    0, 0);
		d = avl_find(&dcl->dcl_dry, &probe, NULL);
		if (d != NULL)
			d->dcd_grow -= MIN(d->dcd_grow, grow);
	}
	mutex_exit(&dcl->dcl_lock);
	dsl_pool_config_exit(dcl->dcl_dp, FTAG);
}

/*
 * Whether pd is the first destination of its all-zero source that
 * the dry run found would become a hole.  A real run punches such a
 * source once if any destination of it became a hole, so the dry run
 * counts the punch at the first one.
 */
static boolean_t
dsl_clonedup_dry_first(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    const dsl_clonedup_pend_t *pd)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	dsl_clonedup_dry_t *d = NULL;
	dsl_clonedup_dry_t probe;
	avl_index_t where;
	boolean_t first = B_FALSE;

	dsl_clonedup_dry_key(&probe, DCD_SRC, b->dcb_srcobj,
	    pd->dcp_sobject, pd->dcp_sblkid);
	mutex_enter(&dcl->dcl_lock);
	while (w->dcw_gen == dcl->dcl_gen &&
	    avl_find(&dcl->dcl_dry, &probe, &where) == NULL) {
		if (d != NULL) {
			avl_insert(&dcl->dcl_dry, d, where);
			d = NULL;
			first = B_TRUE;
			break;
		}
		mutex_exit(&dcl->dcl_lock);
		d = kmem_zalloc(sizeof (*d), KM_SLEEP);
		memcpy(d->dcd_key, probe.dcd_key,
		    sizeof (d->dcd_key));
		mutex_enter(&dcl->dcl_lock);
	}
	mutex_exit(&dcl->dcl_lock);
	if (d != NULL)
		kmem_free(d, sizeof (*d));
	return (first);
}

/*
 * Check and finish, in tx, the pairs the verify kept that tx holds:
 * every one on the first round, and on the second those whose lock
 * the first found taken.  Each pair takes its destination's range
 * lock on its own, as a writer, for just its checks and its clone, so
 * a reader of the block waits for one clone at most.  A lock somebody
 * holds is tried again a few times, see ZCD_LOCK_TRIES, and a pair
 * that still misses it waits for the second round, which comes once
 * tx has committed, and on the second round it is busy.  *nretryp
 * counts the pairs left for it, and every other pair the round
 * reaches is done.  A pair whose block a clone in a later txg
 * references counts as one whose lock was taken, see
 * dsl_clonedup_tx_late().  A pair whose block a clone references
 * under its old DVA is stale, see dsl_clonedup_old_cloned().
 * A dry run passes no tx, finishes every pair of the round and takes
 * the lock as a reader.  It skips dsl_clonedup_tx_late(), which needs
 * tx's txg, and looks for a clone under the old DVA in the BRT alone.
 * It makes every other check a real run makes here, counts what a
 * real run would finish, and writes nothing.
 */
static void
dsl_clonedup_batch_finish(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, uint_t n, dmu_tx_t *tx,
    boolean_t retry, uint_t *nretryp, dsl_clonedup_stats_t *st)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	uint_t naps = ZCD_LOCK_NAPS;
	boolean_t closed = B_FALSE;
	int lerr;
	/*
	 * The apply hands destinations that share a source to the
	 * batch together, so read and check that source once for the
	 * run of them instead of once per destination.  A writer
	 * that changes the source after the check does so in this
	 * txg or a later one, which the clone is safe from, see
	 * zfs_clonedup_src_validate().
	 */
	blkptr_t sval;
	zfs_clonedup_result_t sres = ZCR_ERROR;
	uint64_t sobj = 0;
	uint64_t sblkid = 0;
	boolean_t shave = B_FALSE;
	boolean_t room;
	dsl_clonedup_qtake_t qt;
	boolean_t dbooked;
	uint64_t prev_snap;
	boolean_t unchanged;
	int err = 0;

	/*
	 * Whether a snapshot holds a destination's old block, decided
	 * as dsl_dataset_block_kill() will decide it, from the
	 * dataset's last snapshot as it is now.  The walk's answer
	 * misses a snapshot taken since, and keeps one destroyed
	 * since.  A run has waited for every snapshot that has passed
	 * its check before its txg, see dsl_clonedup_batch_flush(),
	 * and a dry run takes the answer as it stands.
	 */
	*nretryp = 0;
	prev_snap = dsl_dataset_phys(
	    dmu_objset_ds(b->dcb_os))->ds_prev_snap_txg;
	/*
	 * The walk keeps a head out of the destinations when nothing
	 * was written to it since its latest snapshot, see
	 * dsl_clonedup_unchanged().  A snapshot taken since the walk,
	 * with nothing written after it, leaves a head so too, and
	 * each of its pairs counts as a policy skip.  A run decides
	 * it after the same wait as the test above, and a dry run
	 * takes the answer as it stands.
	 */
	dsl_pool_config_enter(dcl->dcl_dp, FTAG);
	unchanged = dsl_clonedup_unchanged(dmu_objset_ds(b->dcb_os));
	dsl_pool_config_exit(dcl->dcl_dp, FTAG);
	for (uint_t i = 0; i < n; i++) {
		dsl_clonedup_pend_t *pd = &b->dcb_pend[i];
		zfs_clonedup_result_t res;
		boolean_t held;
		void *lock;

		if (pd->dcp_drop || (retry && !pd->dcp_retry) ||
		    (tx != NULL && !pd->dcp_held))
			continue;
		res = ZCR_ERROR;
		memset(&qt, 0, sizeof (qt));
		dbooked = B_FALSE;
		if (dsl_clonedup_stale(dcl, w))
			break;
		lerr = zfs_clonedup_dst_lock_tries(pd->dcp_dst,
		    pd->dcp_blkid, pd->dcp_blksz, tx != NULL, &naps,
		    &lock);
		if (lerr == 0)
			dsl_clonedup_dst_remap(pd);
		if (lerr == 0 && tx != NULL && lock != NULL &&
		    dsl_clonedup_tx_late(tx, &pd->dcp_dbp, &closed)) {
			zfs_clonedup_dst_unlock(lock);
			lerr = SET_ERROR(EAGAIN);
		}
		if (lerr != 0) {
			if (retry) {
				pd->dcp_drop = B_TRUE;
				pd->dcp_src_punch = B_FALSE;
				st->s_busy++;
			} else {
				pd->dcp_retry = B_TRUE;
				(*nretryp)++;
			}
			continue;
		}
		pd->dcp_drop = B_TRUE;
		if (dsl_clonedup_old_cloned(tx, pd)) {
			st->s_stale++;
			goto next;
		}
		if (unchanged) {
			st->s_policy++;
			goto next;
		}
		held = BP_GET_BIRTH(&pd->dcp_dbp) <= prev_snap;
		if (!pd->dcp_punch && (!shave ||
		    pd->dcp_sobject != sobj ||
		    pd->dcp_sblkid != sblkid)) {
			err = zfs_clonedup_src_validate(b->dcb_sos,
			    pd->dcp_sobject, pd->dcp_sblkid,
			    &pd->dcp_sbp, &sval, &sres);
			if (err != 0)
				sres = ZCR_ERROR;
			sobj = pd->dcp_sobject;
			sblkid = pd->dcp_sblkid;
			shave = B_TRUE;
		}
		if (!pd->dcp_punch && sres == ZCR_APPLIED && held) {
			if (tx != NULL) {
				room = dsl_clonedup_quota_take(dcl,
				    b->dcb_os, &sval, tx, &qt);
			} else {
				room = dsl_clonedup_dry_take(dcl, w,
				    b->dcb_os, &sval);
				dbooked = room;
			}
			if (!room) {
				st->s_policy++;
				goto next;
			}
		}
		if (!pd->dcp_punch && sres != ZCR_APPLIED) {
			res = sres;
		} else {
			err = zfs_clonedup_dst_finish(pd->dcp_dst,
			    pd->dcp_blkid, &pd->dcp_dbp, b->dcb_sos,
			    pd->dcp_sobject, pd->dcp_sblkid,
			    &pd->dcp_sbp,
			    pd->dcp_punch ? NULL : &sval,
			    pd->dcp_punch, tx, &res);
			if (err == EPERM || err == EROFS) {
				st->s_policy++;
				goto next;
			}
		}
		switch (res) {
		case ZCR_APPLIED:
			st->s_applied++;
			if (held)
				st->s_saved_snapheld +=
				    pd->dcp_dasize;
			else
				st->s_saved += pd->dcp_dasize;
			if (tx != NULL)
				DCL_BUMP(dcl, pd->dcp_punch ?
				    DCK_PUNCHED : DCK_CLONES, 1);
			/* once a block: a repeat has no dasize */
			if (tx != NULL && !held &&
			    pd->dcp_dasize != 0)
				st->s_freed += pd->dcp_fsize;
			break;
		case ZCR_SRC_STALE:
		case ZCR_DST_STALE:
			st->s_stale++;
			break;
		case ZCR_SRC_DIRTY:
		case ZCR_DST_DIRTY:
			st->s_dirty++;
			break;
		default:
			ASSERT3U(res, ==, ZCR_ERROR);
			st->s_other++;
			break;
		}
		if (res != ZCR_APPLIED) {
			dsl_clonedup_loc_t sl = { b->dcb_srcobj,
			    pd->dcp_sobject, pd->dcp_sblkid };

			dsl_clonedup_dbg(dcl, "apply", b->dcb_dsobj,
			    pd->dcp_dobject, pd->dcp_blkid, &sl, err,
			    res);
		}
next:
		if (tx != NULL) {
			dsl_clonedup_quota_done(dcl, b->dcb_os,
			    &qt, res, tx);
		} else if (dbooked && res != ZCR_APPLIED) {
			dsl_clonedup_dry_give(dcl, b->dcb_os, &sval);
		}
		if (res != ZCR_APPLIED || !pd->dcp_punch)
			pd->dcp_src_punch = B_FALSE;
		else if (tx == NULL && pd->dcp_src_punch)
			pd->dcp_src_punch =
			    dsl_clonedup_dry_first(dcl, w, pd);
		zfs_clonedup_dst_unlock(lock);
	}
}

/*
 * What f gains from each live pair of a real batch, see
 * dsl_clonedup_freed(), before the batch's first tx is assigned and
 * before it takes a range lock, so a BRT lookup that reads from disk
 * holds neither.  A pair a snapshot holds already adds nothing, and
 * the apply adds the rest once it takes the pointer away.
 */
static void
dsl_clonedup_batch_fsize(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, uint_t n, dsl_clonedup_stats_t *st)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	uint64_t prev = dsl_dataset_phys(
	    dmu_objset_ds(b->dcb_os))->ds_prev_snap_txg;

	for (uint_t i = 0; i < n; i++) {
		dsl_clonedup_pend_t *pd = &b->dcb_pend[i];

		pd->dcp_fsize = 0;
		if (!pd->dcp_drop && pd->dcp_dasize != 0 &&
		    BP_GET_BIRTH(&pd->dcp_dbp) > prev) {
			pd->dcp_fsize = dsl_clonedup_freed(dcl,
			    &pd->dcp_dbp, st);
		}
	}
}

/*
 * Hold in tx what the live pairs of the batch write.  The pairs
 * that share a destination object and an indirect block get one
 * hold, over the blocks from the lowest pair's to the highest's.
 * A hold counts its indirect block and the dnode at the pool's
 * inflation, and the root keeps that reserved from the assign to
 * the commit, so a hold for each pair would reserve them once per
 * pair.  The first hold always goes in, and a further one only
 * while the holds, with it, count no more than 131752 bytes of
 * memory for each clone the batch may take, see
 * dsl_clonedup_batch_max().  Returns B_TRUE when that leaves a live
 * pair without a hold.
 */
static boolean_t
dsl_clonedup_batch_hold(dsl_clonedup_batch_t *b, uint_t n,
    boolean_t retry, dmu_tx_t *tx)
{
	uint64_t max = b->dcb_max * (DNODE_MIN_SIZE +
	    (1ULL << DN_MAX_INDBLKSHIFT) + sizeof (brt_entry_t));
	uint64_t mem = 0;

	for (uint_t i = 0; i < n; i++)
		b->dcb_pend[i].dcp_held = B_FALSE;
	for (uint_t i = 0; i < n; i++) {
		dsl_clonedup_pend_t *pd = &b->dcb_pend[i];
		uint64_t lo = pd->dcp_blkid;
		uint64_t hi = lo;
		uint64_t cnt = 0;
		uint64_t m;
		uint_t shift;

		if (pd->dcp_held || pd->dcp_drop ||
		    pd->dcp_retry != retry)
			continue;
		shift = zfs_clonedup_dst_epbs(pd->dcp_dst);
		for (uint_t j = i; j < n; j++) {
			dsl_clonedup_pend_t *q = &b->dcb_pend[j];

			if (q->dcp_held || q->dcp_drop ||
			    q->dcp_retry != retry ||
			    q->dcp_dst != pd->dcp_dst ||
			    q->dcp_punch != pd->dcp_punch ||
			    q->dcp_blksz != pd->dcp_blksz ||
			    (q->dcp_blkid >> shift) !=
			    (pd->dcp_blkid >> shift))
				continue;
			lo = MIN(lo, q->dcp_blkid);
			hi = MAX(hi, q->dcp_blkid);
		}
		m = dsl_clonedup_hold_mem(shift, lo, hi);
		if (mem != 0 && mem + m > max)
			return (B_TRUE);
		for (uint_t j = i; j < n; j++) {
			dsl_clonedup_pend_t *q = &b->dcb_pend[j];

			if (q->dcp_held || q->dcp_drop ||
			    q->dcp_retry != retry ||
			    q->dcp_dst != pd->dcp_dst ||
			    q->dcp_punch != pd->dcp_punch ||
			    q->dcp_blksz != pd->dcp_blksz ||
			    (q->dcp_blkid >> shift) !=
			    (pd->dcp_blkid >> shift))
				continue;
			q->dcp_held = B_TRUE;
			cnt++;
		}
		zfs_clonedup_dst_tx_hold(tx, pd->dcp_dst, lo,
		    hi - lo + 1, cnt, pd->dcp_blksz, pd->dcp_punch);
		mem += m;
	}
	return (B_FALSE);
}

/*
 * Send every queued clone out in one transaction, or in more when
 * their holds count more memory than one may take, see
 * dsl_clonedup_batch_hold().  The wait for the previous txg, which
 * keeps a writer that still holds it from freeing a source under us,
 * is paid once per transaction, before the transaction
 * takes any range lock.  A source no writer can reach skips it,
 * unless the destination is an open volume, see
 * zfs_clonedup_zvol_recheck(), or a snapshot of it may still sync
 * first, see dsl_clonedup_batch_finish().  A snapshot passes its
 * check in a transaction, which can hold the previous txg open after
 * ours has opened.  So the skip also needs that txg to have begun to
 * sync.  The pairs whose lock was taken get a second transaction
 * after the worker has waited for each holder with nothing held, for
 * DCL_PASS_MS at most, see dsl_clonedup_lock_wait().
 * Anything that has moved is dropped; the next run finds the block
 * again.  A worker asked to let go while it waits for a txg leaves
 * the pairs it has not cloned as busy, see dsl_clonedup_wait_open().
 */
static void
dsl_clonedup_batch_flush(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	dsl_clonedup_stats_t st = { 0 };
	dsl_pool_t *dp = dcl->dcl_dp;
	boolean_t cloned = B_FALSE;
	uint_t n = b->dcb_count;
	uint_t live = 0;
	uint64_t applied;
	uint64_t txg = 0;
	uint64_t wait;
	dmu_tx_t *tx;
	int err;

	if (n == 0)
		return;
	ASSERT3P(b->dcb_sos, ==, w->dcw_src_os);
	if (dsl_clonedup_stale(dcl, w))
		goto release;

	dsl_clonedup_batch_verify(dcl, w, &st);
	n = b->dcb_count;
	if (!b->dcb_dryrun)
		dsl_clonedup_batch_fsize(dcl, w, n, &st);
	for (int round = 0; n != 0 && round < 2; round++) {
		boolean_t retry = round != 0;
		uint_t nretry = 0;
		boolean_t more = B_FALSE;
		uint_t nr;

		if (dsl_clonedup_stale(dcl, w))
			goto release;
		if (retry && !dsl_clonedup_retry_wait(dcl, w, n,
		    &nretry, &st)) {
			st.s_busy += nretry;
			goto release;
		}
		if (retry && nretry == 0)
			break;
		if (b->dcb_dryrun) {
			if (!retry &&
			    dsl_clonedup_dry_full(dcl, b->dcb_os)) {
				(void) dsl_clonedup_batch_refuse(w,
				    &st);
			}
			dsl_clonedup_batch_finish(dcl, w, n, NULL,
			    retry, &nretry, &st);
			cloned = B_TRUE;
			if (nretry == 0)
				break;
			continue;
		}
again:
		for (;;) {
			boolean_t frees = B_TRUE;
			uint_t nheld = 0;

			live = 0;
			tx = dmu_tx_create(b->dcb_os);
			more = dsl_clonedup_batch_hold(b, n, retry,
			    tx);
			for (uint_t i = 0; i < n; i++) {
				dsl_clonedup_pend_t *pd =
				    &b->dcb_pend[i];

				if (pd->dcp_drop)
					continue;
				live++;
				if (!pd->dcp_held)
					continue;
				if (!pd->dcp_punch)
					frees = B_FALSE;
				nheld++;
			}
			/* as dmu_free_long_range() marks its frees */
			if (frees)
				dmu_tx_mark_netfree(tx);
			err = dmu_tx_assign(tx, DMU_TX_WAIT);
			if (err == 0) {
				if (dsl_clonedup_pace(tx, nheld,
				    &wait))
					break;
				if (wait == 0 ||
				    dsl_clonedup_wait_open(dcl, w,
				    wait))
					continue;
				st.s_busy += live;
				goto release;
			}
			dmu_tx_abort(tx);
			if (err != EDQUOT && err != ENOSPC) {
				st.s_other += live;
				goto release;
			}
			if (frees) {
				st.s_policy += live;
				goto release;
			}
			if (dsl_clonedup_batch_refuse(w, &st) == 0)
				goto release;
		}
		txg = dmu_tx_get_txg(tx);
		err = 0;
		if (!b->dcb_src_stable ||
		    spa_syncing_txg(dp->dp_spa) < txg - 1 ||
		    dsl_clonedup_snap_pending(b->dcb_os, txg) ||
		    zfs_clonedup_dst_kind(b->dcb_pend[0].dcp_dst) ==
		    DCK_DST_ZVOL) {
			if (!dsl_clonedup_wait_synced(dcl, w,
			    txg - 1)) {
				dmu_tx_commit(tx);
				st.s_busy += live;
				goto release;
			}
			err = txg_wait_synced_flags(dp, txg - 1,
			    TXG_WAIT_SUSPEND);
		}
		if (err != 0) {
			dmu_tx_commit(tx);
			st.s_other += live;
			goto release;
		}
		if (dsl_clonedup_stale(dcl, w)) {
			dmu_tx_commit(tx);
			goto release;
		}
		applied = st.s_applied;
		dsl_clonedup_batch_finish(dcl, w, n, tx, retry,
		    &nr, &st);
		dmu_tx_commit(tx);
		cloned = B_TRUE;
		if (st.s_applied != applied)
			DCL_BUMP(dcl, DCK_BATCHES, 1);
		nretry += nr;
		if (more && !dsl_clonedup_stale(dcl, w))
			goto again;
		if (nretry == 0)
			break;
	}
release:
	for (uint_t i = 0; i < n; i++) {
		dsl_clonedup_pend_t *pd = &b->dcb_pend[i];

		/* only a pair made a hole punches its source */
		if (!pd->dcp_drop)
			pd->dcp_src_punch = B_FALSE;
		zfs_clonedup_src_rele(pd->dcp_sref);
	}
	dsl_clonedup_src_unpin(w);
	for (uint_t i = 0; i < b->dcb_ndst; i++)
		zfs_clonedup_dst_close(b->dcb_dsts[i]);
	if (b->dcb_ndst != 0) {
		memset(b->dcb_dsthash, 0,
		    sizeof (*b->dcb_dsthash) * (b->dcb_dstmask + 1));
	}
	b->dcb_ndst = 0;
	b->dcb_count = 0;
	dsl_clonedup_read_end(dcl, w);
	if (cloned)
		dsl_clonedup_batch_punch_src(dcl, w, n, &st);
	dsl_clonedup_stats_fold(dcl, w, &st);
}

/*
 * Whether a clone of sbp over dbp keeps every copy of dbp's data.
 * The group key holds the DVA count, and the DVAs of a gang block are
 * those of its gang header, which can have one copy more than the
 * data.  A block that is not a gang block holds its data in every
 * DVA, so it has as many copies as any block of its group.  A gang
 * block may have fewer, so it serves only a block with one copy of
 * its data: one with a single DVA, or a gang block whose DVA[1] holds
 * a gang header alone, which its asize shows.
 */
boolean_t
dsl_clonedup_copies_kept(dsl_clonedup_t *dcl, const blkptr_t *sbp,
    const blkptr_t *dbp)
{
	spa_t *spa = dcl->dcl_dp->dp_spa;
	const dva_t *dva = &dbp->blk_dva[1];
	boolean_t one;
	vdev_t *vd;

	if (!BP_IS_GANG(sbp) || BP_GET_NDVAS(dbp) == 1)
		return (B_TRUE);
	if (!BP_IS_GANG(dbp))
		return (B_FALSE);
	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	vd = vdev_lookup_top(spa, DVA_GET_VDEV(dva));
	one = vd != NULL &&
	    DVA_GET_ASIZE(dva) == vdev_gang_header_asize(vd);
	spa_config_exit(spa, SCL_VDEV, FTAG);
	return (one);
}

/*
 * Queue the block.  This takes no range lock: the verify pass and the
 * clone each lock a pair for themselves, see
 * dsl_clonedup_batch_verify() and dsl_clonedup_batch_finish(), so a
 * batch that fills keeps nobody off its blocks.  The checks made here
 * leave out early the pairs that would not get that far.
 */
static int
dsl_clonedup_batch_add(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    zfs_clonedup_dst_t *dst, uint64_t dsobj, uint64_t srcobj,
    objset_t *sos, boolean_t stable, uint64_t object, uint64_t blkid,
    uint64_t blksz, const blkptr_t *dexp, const blkptr_t *sexp,
    uint64_t sobject, uint64_t sblkid, uint64_t dasize,
    boolean_t trusted, boolean_t src_punch, boolean_t dryrun,
    const dva_t *odva, zfs_clonedup_result_t *resp)
{
	dsl_clonedup_batch_t *b = &w->dcw_batch;
	dsl_clonedup_pend_t *pd;
	boolean_t window = B_FALSE;
	void *sref = NULL;
	int cerr;
	int err;

again:
	if (b->dcb_count == 0 && w->dcw_spin == NULL) {
		err = zfs_clonedup_src_pin(sos, dst, &w->dcw_spin);
		if (err != 0 && ((err != EBUSY && err != EALREADY) ||
		    !trusted))
			return (err);
	}
	/*
	 * A pair that holds zeros becomes a hole, which needs neither
	 * matching properties, room under a quota nor a source with
	 * as many copies.  The verify tells which pairs hold zeros,
	 * so a pair whose checksum is that of zeros keeps its refusal
	 * until then.  A refused pair is never queued.
	 */
	cerr = zfs_clonedup_dst_clone_check(dst, sos);
	if (cerr == 0 && !dsl_clonedup_copies_kept(dcl, sexp, dexp))
		cerr = SET_ERROR(EXDEV);
	if (cerr != 0 && !dsl_clonedup_bp_zero_cksum(dcl, w, dexp))
		return (cerr);
	err = zfs_clonedup_dst_check(dst, blkid, dexp, B_FALSE, resp);
	if (err != 0 || *resp != ZCR_QUEUED)
		return (err);
	if (!trusted) {
		err = zfs_clonedup_src_ref(w->dcw_spin, dst, sos,
		    sobject, sblkid, sexp, &sref, &window, resp);
		/*
		 * The batch began with no pin on its source, and the
		 * source has been mounted or opened since.  The pin
		 * that locks such a source is taken for a whole
		 * batch, so send this one and start another.
		 */
		if (err == EBUSY && b->dcb_count > 0 &&
		    w->dcw_spin == NULL) {
			dsl_clonedup_batch_flush(dcl, w);
			goto again;
		}
		if (err != 0 || *resp != ZCR_QUEUED)
			return (err);
		if (window && w->dcw_queued_src != srcobj &&
		    !dsl_clonedup_read_begin(dcl, w, srcobj))
			return (SET_ERROR(EALREADY));
	}

	if (b->dcb_count == 0) {
		b->dcb_dsobj = dsobj;
		b->dcb_srcobj = srcobj;
		b->dcb_os = zfs_clonedup_dst_objset(dst);
		b->dcb_sos = sos;
		b->dcb_src_stable = stable;
		b->dcb_dryrun = dryrun;
		b->dcb_window = B_FALSE;
	}
	b->dcb_window |= window;
	pd = &b->dcb_pend[b->dcb_count++];
	pd->dcp_dst = dst;
	pd->dcp_lock = NULL;
	pd->dcp_sref = sref;
	pd->dcp_blkid = blkid;
	pd->dcp_blksz = blksz;
	pd->dcp_dobject = object;
	pd->dcp_dbp = *dexp;
	if (odva != NULL)
		pd->dcp_odva = *odva;
	else
		memset(&pd->dcp_odva, 0, sizeof (pd->dcp_odva));
	pd->dcp_sobject = sobject;
	pd->dcp_sblkid = sblkid;
	pd->dcp_sbp = *sexp;
	pd->dcp_dasize = dasize;
	pd->dcp_trusted = trusted;
	pd->dcp_src_punch = src_punch;
	pd->dcp_fsize = 0;
	pd->dcp_punch = B_FALSE;
	pd->dcp_drop = B_FALSE;
	pd->dcp_locked = B_FALSE;
	pd->dcp_retry = B_FALSE;
	pd->dcp_waits = 0;
	pd->dcp_cerr = cerr;
	pd->dcp_sabd = pd->dcp_dabd = NULL;
	*resp = ZCR_QUEUED;

	if (b->dcb_count >= b->dcb_max)
		dsl_clonedup_batch_flush(dcl, w);
	return (0);
}

/*
 * The scan saw this block, but the object may have been truncated or
 * rewritten smaller since.  dmu_read_l0_bps() does not tolerate an
 * offset past the end of an object: it reaches zfs_panic_recover(),
 * which panics on a default system.  Bound every read by what the
 * object holds now, sources and destinations alike: a file rewritten
 * smaller keeps a length the destination checks pass, while its one
 * block is no longer the size the scan recorded.  A volume's size in
 * its ZAP shrinks before zvol_update_volsize() frees the blocks past
 * it, so a block past that size is stale too.  A verify pass that
 * locks such a block then lets go of it at once, and the shrink waits
 * for no pass that started after it wrote the size.
 */
int
dsl_clonedup_src_in_range(objset_t *os, uint64_t object,
    uint64_t blkid, uint64_t blksz)
{
	dmu_object_info_t doi;
	uint64_t volsize;
	int err;

	err = dmu_object_info(os, object, &doi);
	if (err != 0)
		return (err);
	if (doi.doi_data_block_size != blksz ||
	    (blkid + 1) * blksz > doi.doi_max_offset)
		return (SET_ERROR(ESTALE));
	if (dmu_objset_type(os) == DMU_OST_ZVOL &&
	    object == ZVOL_OBJ &&
	    zap_lookup(os, ZVOL_ZAP_OBJ, "size", 8, 1,
	    &volsize) == 0 && (blkid + 1) * blksz > volsize)
		return (SET_ERROR(ESTALE));
	return (0);
}

/*
 * Whether a reference other than src names src's block: an entry of
 * g from start on or, with index set, the next entry in the index,
 * since a block's references sort together.  That reference keeps
 * the block, so a punch of src would free nothing.  The next entry
 * can be src itself, which dsl_clonedup_group_live_src() takes from
 * further on in the index, and that function checks the entries
 * next to src.  src and the worker's cached source keep the answer
 * for the takes that follow.  Only the order pass sets index.  It
 * empties the index before the apply starts, and the apply finds its
 * answer in the entry's src.
 */
static boolean_t
dsl_clonedup_src_kept(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    const dsl_clonedup_group_t *g, uint_t start,
    dsl_clonedup_src_t *src, boolean_t index)
{
	dsl_clonedup_src_t *c = &w->dcw_group_src;
	dsl_clonedup_entry_t *e;
	boolean_t kept = (src->dcs_flags & DCE_F_KEPT) != 0;

	for (uint_t i = start; i < g->g_count && !kept; i++) {
		e = g->g_entries[i];
		kept = e != NULL &&
		    DVA_EQUAL(&e->dce_dva, &src->dcs_dva) &&
		    e->dce_birth == src->dcs_birth &&
		    (e->dce_objset != src->dcs_objset ||
		    e->dce_object != src->dcs_object ||
		    e->dce_blkid != src->dcs_blkid);
	}
	if (!kept && index) {
		mutex_enter(&dcl->dcl_lock);
		e = dcl->dcl_index_active ?
		    avl_first(&dcl->dcl_index) : NULL;
		kept = e != NULL &&
		    DVA_EQUAL(&e->dce_dva, &src->dcs_dva) &&
		    e->dce_birth == src->dcs_birth &&
		    (e->dce_objset != src->dcs_objset ||
		    e->dce_object != src->dcs_object ||
		    e->dce_blkid != src->dcs_blkid);
		mutex_exit(&dcl->dcl_lock);
	}
	if (kept) {
		src->dcs_flags |= DCE_F_KEPT;
		if (w->dcw_group_src_valid &&
		    DVA_EQUAL(&c->dcs_dva, &src->dcs_dva) &&
		    c->dcs_birth == src->dcs_birth)
			c->dcs_flags |= DCE_F_KEPT;
	}
	return (kept);
}

/* Whether a worker other than w holds dsobj as a destination. */
static boolean_t
dsl_clonedup_sibling_dst(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, uint64_t dsobj)
{
	boolean_t held = B_FALSE;

	mutex_enter(&dcl->dcl_yield_lock);
	for (uint_t i = 0; i < dcl->dcl_nworkers; i++) {
		dsl_clonedup_worker_t *o = dcl->dcl_workers[i];

		if (o != NULL && o != w && o->dcw_held_dst == dsobj)
			held = B_TRUE;
	}
	mutex_exit(&dcl->dcl_yield_lock);
	return (held);
}

/*
 * Wait until no other worker holds dsobj as a destination, a nap at
 * a time, or until the worker must let go or the run stops.
 */
static void
dsl_clonedup_sibling_wait(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, uint64_t dsobj)
{
	while (dsl_clonedup_sibling_dst(dcl, w, dsobj) &&
	    !dsl_clonedup_let_go(dcl, w) &&
	    !dsl_clonedup_stop(dcl, dcl->dcl_zthr))
		delay(MAX(1, MSEC_TO_TICK(DCL_BUDGET_NAP_MS)));
}

/*
 * The sleep of zfs_clonedup_apply_txg_delay, in naps of
 * DCL_BUDGET_NAP_MS to DCL_DELAY_NAP_MS, so that a test that lowers
 * the tunable lets the worker go within a nap.
 */
#define	DCL_DELAY_NAP_MS	100

static void
dsl_clonedup_txg_delay(void)
{
	hrtime_t start = gethrtime();
	hrtime_t want = MSEC2NSEC(zfs_clonedup_apply_txg_delay);
	hrtime_t left;

	for (;;) {
		uint_t ms = zfs_clonedup_apply_txg_delay;

		want = MIN(want, MSEC2NSEC(ms));
		left = want - (gethrtime() - start);
		if (left <= 0)
			break;
		left = MIN(MAX(left, MSEC2NSEC(DCL_BUDGET_NAP_MS)),
		    MSEC2NSEC(DCL_DELAY_NAP_MS));
		delay(MAX(1, MSEC_TO_TICK(NSEC2MSEC(left))));
	}
}

/* Count a source that failed, under the reason it failed for. */
static void
dsl_clonedup_count_lost(dsl_clonedup_stats_t *st, int err)
{
	if (err == EAGAIN)
		st->s_dirty++;
	else if (err == EINTR || err == EBUSY)
		st->s_busy++;
	else if (dsl_clonedup_err_moved(err))
		st->s_stale++;
	else
		st->s_other++;
}

static void
dsl_clonedup_group_process(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, dsl_clonedup_group_t *g,
    boolean_t dryrun, dsl_clonedup_stats_t *acc, zthr_t *zthr)
{
	dsl_clonedup_stats_t st = { 0 };
	dsl_clonedup_src_t src;
	objset_t *sos;
	blkptr_t sbp;
	blkptr_t dbp;
	uint64_t sblksz;
	dsl_clonedup_dsinfo_t sdi;
	boolean_t src_stable = B_FALSE;
	boolean_t counted = g->g_counted;
	boolean_t trusted;
	boolean_t moved = B_FALSE;
	boolean_t src_punch;
	uint_t start = 0;
	int tier = 0;
	int used;
	size_t nb;
	int lost = 0;
	int err;

again:
	if (start >= g->g_count)
		goto out;
	used = dsl_clonedup_group_choose_src(w, g, start, tier, &src);
	sblksz = (uint64_t)src.dcs_blkszsec << SPA_MINBLOCKSHIFT;
	src_punch =
	    !(src.dcs_flags & (DCE_F_SNAPHELD | DCE_F_SRCONLY)) &&
	    !dsl_clonedup_src_kept(dcl, w, g, start, &src, B_FALSE);

	if (w->dcw_batch.dcb_count > 0 &&
	    w->dcw_batch.dcb_srcobj != src.dcs_objset)
		dsl_clonedup_batch_flush(dcl, w);
	err = dsl_clonedup_src_hold(dcl, w, src.dcs_objset, &sos);
	if (err == ERESTART) {
		dsl_clonedup_yield_release(dcl, w);
		goto again;
	}
	if (err == 0)
		err = dsl_clonedup_src_in_range(sos, src.dcs_object,
		    src.dcs_blkid, sblksz);
	if (err == 0) {
		nb = 1;
		err = dmu_read_l0_bps(sos, src.dcs_object,
		    src.dcs_blkid * sblksz, sblksz, &sbp, &nb);
		if (err == EINVAL)
			err = SET_ERROR(ESTALE);
		if (err == 0 && (nb != 1 ||
		    !dsl_clonedup_bp_matches(&sbp, &src.dcs_dva,
		    src.dcs_birth)))
			err = SET_ERROR(ESTALE);
	}
	if (err != 0) {
		/* try the next tier, then the next entry */
		w->dcw_group_src_valid = B_FALSE;
		if (used < 3) {
			lost = err;
			tier = used + 1;
			goto again;
		}
		dsl_clonedup_group_drop_src(g, start, &src);
		dsl_clonedup_count_lost(&st, err);
		if (++start < g->g_count)
			goto again;
		goto out;
	}
	src_stable = dsl_clonedup_ds_info(dcl, w, src.dcs_objset,
	    &sdi) == 0 && sdi.di_snapshot;

	for (uint_t i = start; i < g->g_count &&
	    !dsl_clonedup_stale(dcl, w);
	    i++) {
		dsl_clonedup_entry_t *e = g->g_entries[i];
		uint64_t dasize = 0;
		uint64_t dblksz =
		    (uint64_t)e->dce_blkszsec << SPA_MINBLOCKSHIFT;
		uint64_t dsobj = e->dce_objset;
		/*
		 * Mapped from a snapshot to its head.  A head that no
		 * longer holds the snapshot's block has nothing to
		 * redirect, so the pair is no candidate and the apply
		 * does not count it as stale.
		 */
		boolean_t insnap = B_FALSE;
		dsl_clonedup_dsinfo_t di;
		zfs_clonedup_dst_t *dst;
		zfs_clonedup_result_t res;

redo:
		/* count what a stop leaves as skipped */
		if (dsl_clonedup_stop(dcl, zthr)) {
			if (e->dce_flags & DCE_F_SRCONLY)
				continue;
			if (!DVA_EQUAL(&e->dce_dva, &src.dcs_dva) ||
			    e->dce_birth != src.dcs_birth)
				st.s_busy++;
			else if (lost != 0)
				g->g_lost = lost;
			continue;
		}
		if (dsl_clonedup_let_go(dcl, w) ||
		    w->dcw_src_ds == NULL) {
			dsl_clonedup_batch_flush(dcl, w);
			dsl_clonedup_yield_release(dcl, w);
			err = dsl_clonedup_src_hold(dcl, w,
			    src.dcs_objset, &sos);
			if (err == ERESTART) {
				dsl_clonedup_yield_release(dcl, w);
				goto redo;
			}
			if (err != 0) {
				/* source dataset gone: re-pick */
				w->dcw_group_src_valid = B_FALSE;
				lost = err;
				start = i;
				tier = 2;
				goto again;
			}
		}
		if (e->dce_flags & DCE_F_SRCONLY)
			continue;
		if (DVA_EQUAL(&e->dce_dva, &src.dcs_dva) &&
		    e->dce_birth == src.dcs_birth) {
			if (lost != 0)
				g->g_lost = lost;
			continue;
		}
		/*
		 * The order pass keeps such a copy out of the apply
		 * tree.  So src replaced a stale source, and e counts
		 * as a copy whose source failed.
		 */
		if (dsl_clonedup_src_keeps(&src, e)) {
			g->g_lost = SET_ERROR(ESTALE);
			continue;
		}
		if (dsl_clonedup_ds_info(dcl, w, dsobj, &di) != 0) {
			st.s_stale++;
			continue;
		}
		if (e->dce_flags & DCE_F_SNAPHELD) {
			if (di.di_snapshot) {
				dsobj = di.di_head;
				insnap = B_TRUE;
				if (dsl_clonedup_ds_info(dcl, w,
				    dsobj, &di) != 0) {
					st.s_stale++;
					continue;
				}
			}
		}
		if (di.di_snapshot || di.di_mode != ZFS_CLONEDUP_ON ||
		    (di.di_inconsistent &&
		    dsobj != dcl->dcl_recv_dsobj)) {
			st.s_policy++;
			continue;
		}

		err = dsl_clonedup_dst_hold(dcl, w, dsobj,
		    e->dce_object, &dst);
		if (err == ERESTART) {
			dsl_clonedup_yield_release(dcl, w);
			goto redo;
		}
		/* EINTR is a stop, counted as busy as at redo */
		if (err == EBUSY || err == EINTR || err == EAGAIN ||
		    err == EDEADLK) {
			st.s_busy++;
			continue;
		}
		if (err == EROFS || err == EPERM) {
			st.s_policy++;
			continue;
		}
		if (err != 0 && !dsl_clonedup_err_moved(err)) {
			st.s_other++;
			continue;
		}
		if (err != 0) {
			if (!insnap)
				st.s_stale++;
			continue;
		}
		if (!zfs_clonedup_dst_exclusive(dst)) {
			mutex_enter(&dcl->dcl_lock);
			w->dcw_claim_dst = 0;
			mutex_exit(&dcl->dcl_lock);
		}
		if (w->dcw_src_ds == NULL) {
			err = dsl_clonedup_src_hold(dcl, w,
			    src.dcs_objset, &sos);
			if (err == ERESTART) {
				dsl_clonedup_yield_release(dcl, w);
				goto redo;
			}
			if (err != 0) {
				w->dcw_group_src_valid = B_FALSE;
				lost = err;
				start = i;
				tier = 2;
				goto again;
			}
		}

		nb = 1;
		err = dsl_clonedup_src_in_range(
		    zfs_clonedup_dst_objset(dst), e->dce_object,
		    e->dce_blkid, dblksz);
		if (err != 0) {
			if (!dsl_clonedup_err_moved(err))
				st.s_other++;
			else if (!insnap)
				st.s_stale++;
			continue;
		}
		err = dmu_read_l0_bps(zfs_clonedup_dst_objset(dst),
		    e->dce_object, e->dce_blkid * dblksz, dblksz,
		    &dbp, &nb);
		if (err == EINVAL)
			err = SET_ERROR(ESTALE);
		if (err == EAGAIN) {
			st.s_dirty++;
			continue;
		}
		if (err != 0 && !dsl_clonedup_err_moved(err)) {
			st.s_other++;
			continue;
		}
		if (err != 0 || nb != 1 ||
		    !dsl_clonedup_dst_is(dcl, e, &dbp, &moved)) {
			if (!insnap)
				st.s_stale++;
			continue;
		}
		if (zfs_dedupe_bp_same_block(&dbp, &sbp))
			continue;
		/* the first destination with work counts the group */
		g->g_live = B_TRUE;
		if (!counted) {
			st.s_groups++;
			counted = B_TRUE;
		}
		/*
		 * The clone installs the source bp whole.  Both
		 * pointers are the blocks the walk saw, and the group
		 * key holds their DVA count, so the counts match.
		 */
		ASSERT3U(BP_GET_NDVAS(&sbp), ==, BP_GET_NDVAS(&dbp));
		/*
		 * A redirect frees what the destination block
		 * occupies on disk across all its copies, not the
		 * record size it presents.  On a compressed dataset
		 * the two differ by the compression ratio.  A block
		 * that several references share counts once, at the
		 * first of them.
		 */
		if (!(e->dce_flags & DCE_F_REPEAT))
			dasize = BP_GET_ASIZE(&dbp);
		trusted = zfs_dedupe_bp_provably_equal(&sbp, &dbp);

		if (zfs_clonedup_apply_txg_delay != 0)
			dsl_clonedup_txg_delay();

		err = dsl_clonedup_batch_add(dcl, w, dst, dsobj,
		    src.dcs_objset, sos, src_stable, e->dce_object,
		    e->dce_blkid, dblksz,
		    &dbp, &sbp, src.dcs_object, src.dcs_blkid, dasize,
		    trusted, src_punch, dryrun,
		    moved ? &e->dce_dva : NULL, &res);
		if (err == EDEADLK) {
			dsl_clonedup_dst_rele(dcl, w);
			err = zfs_clonedup_src_pin(sos, NULL,
			    &w->dcw_spin);
			if (err == 0) {
				w->dcw_spin_for = dsobj;
				goto redo;
			}
			if (err != EALREADY) {
				st.s_busy++;
				continue;
			}
		}
		/*
		 * A source that another worker owns as a destination,
		 * or that a batch would read with no owner while
		 * another worker takes it, answers EALREADY.  That
		 * worker is no outside operation, so wait for it to
		 * let go of the source, and take the pair again.  Two
		 * workers can each want the other's destination, so a
		 * worker keeps its own during the wait only when the
		 * source's dataset has the higher object number, and
		 * lets go of it first otherwise.  A wait that keeps a
		 * destination waits for a higher number, so such
		 * waits form no cycle.
		 */
		if (err == EALREADY) {
			dsl_clonedup_batch_flush(dcl, w);
			if (src.dcs_objset <= dsobj)
				dsl_clonedup_dst_rele(dcl, w);
			DCL_BUMP(dcl, DCK_SIBLING_WAITS, 1);
			dsl_clonedup_sibling_wait(dcl, w,
			    src.dcs_objset);
			goto redo;
		}
		if (err == EBUSY) {
			st.s_busy++;
			continue;
		}
		if (err == EPERM || err == EROFS || err == EDQUOT ||
		    err == EXDEV) {
			st.s_policy++;
			continue;
		}
		if (err != 0) {
			st.s_other++;
			continue;
		}
		switch (res) {
		case ZCR_QUEUED:
			break;
		case ZCR_SRC_STALE:
		case ZCR_DST_STALE:
			st.s_stale++;
			break;
		case ZCR_SRC_DIRTY:
		case ZCR_DST_DIRTY:
			st.s_dirty++;
			break;
		default:
			ASSERT(0);
			st.s_other++;
			break;
		}
		if (res != ZCR_QUEUED) {
			dsl_clonedup_loc_t sl = { src.dcs_objset,
			    src.dcs_object, src.dcs_blkid };

			dsl_clonedup_dbg(dcl, "apply", dsobj,
			    e->dce_object, e->dce_blkid, &sl, err,
			    res);
		}
	}

out:
	if (w->dcw_batch.dcb_count == 0) {
		dsl_clonedup_dst_rele(dcl, w);
		dsl_clonedup_src_unpin(w);
	}
	dsl_clonedup_stats_sum(acc, &st);
}

/* Does a neighbor of e in the apply tree have e's locator? */
static boolean_t
dsl_clonedup_loc_shared(avl_tree_t *t, dsl_clonedup_entry_t *e)
{
	dsl_clonedup_entry_t *n;

	for (int i = 0; i < 2; i++) {
		n = i == 0 ? AVL_PREV(t, e) : AVL_NEXT(t, e);
		if (n != NULL && n->dce_objset == e->dce_objset &&
		    n->dce_object == e->dce_object &&
		    n->dce_blkid == e->dce_blkid)
			return (B_TRUE);
	}
	return (B_FALSE);
}

#define	DCL_KIND_GANG		0x01
#define	DCL_KIND_SPECIAL	0x02
#define	DCL_KIND_REMOVED	0x04
#define	DCL_KIND_SEEN		0x08

/*
 * Note the best copy of g after src, across the takes of one group.
 * The apply tries it for a copy whose source failed, before the copy
 * itself, see dsl_clonedup_group_choose_src().
 */
static void
dsl_clonedup_group_next(dsl_clonedup_worker_t *w,
    const dsl_clonedup_group_t *g, const dsl_clonedup_src_t *src)
{
	dsl_clonedup_src_t *next = &w->dcw_group_next;
	dsl_clonedup_src_t cand;

	for (uint_t i = 0; i < g->g_count; i++) {
		const dsl_clonedup_entry_t *e = g->g_entries[i];

		if (DVA_EQUAL(&e->dce_dva, &src->dcs_dva) &&
		    e->dce_birth == src->dcs_birth)
			continue;
		dsl_clonedup_entry_to_src(e, &cand);
		if (next->dcs_birth == 0 ||
		    dsl_clonedup_src_better(&cand, next))
			*next = cand;
	}
}

/*
 * Note the kind of a copy that goes into the apply tree.  Copies of
 * one kind serve each other, unless they are on a removing or
 * indirect vdev.
 */
static void
dsl_clonedup_group_kind(dsl_clonedup_worker_t *w,
    const dsl_clonedup_entry_t *e)
{
	uint8_t kind = DCL_KIND_SEEN;

	if (DVA_GET_GANG(&e->dce_dva))
		kind |= DCL_KIND_GANG;
	if (e->dce_flags & DCE_F_SPECIAL)
		kind |= DCL_KIND_SPECIAL;
	if (e->dce_flags & DCE_F_REMOVED)
		kind |= DCL_KIND_REMOVED;
	if (w->dcw_group_kind != 0 && (w->dcw_group_kind != kind ||
	    (kind & DCL_KIND_REMOVED)))
		w->dcw_group_mixed = B_TRUE;
	w->dcw_group_kind = kind;
}

/*
 * Whether the source of g's takes is still an entry in the index, as
 * one that dsl_clonedup_group_live_src() picks is until its own take.
 */
static boolean_t
dsl_clonedup_src_indexed(dsl_clonedup_t *dcl,
    const dsl_clonedup_worker_t *w, const dsl_clonedup_group_t *g)
{
	const dsl_clonedup_src_t *s = &w->dcw_group_src;
	dsl_clonedup_entry_t probe;
	boolean_t in;

	memset(&probe, 0, sizeof (probe));
	probe.dce_key = g->g_key;
	probe.dce_prop = g->g_prop;
	probe.dce_dva = s->dcs_dva;
	probe.dce_birth = s->dcs_birth;
	probe.dce_objset = s->dcs_objset;
	probe.dce_object = s->dcs_object;
	probe.dce_blkid = s->dcs_blkid;
	mutex_enter(&dcl->dcl_lock);
	in = dcl->dcl_index_active &&
	    avl_find(&dcl->dcl_index, &probe, NULL) != NULL;
	mutex_exit(&dcl->dcl_lock);
	return (in);
}

/*
 * A copy whose source fails serves fewer copies than that source did
 * when it is off the special class, a gang block or on a removing or
 * indirect vdev.  If such a copy came first and became the source,
 * the copies it cannot serve would keep blocks of their own.  So for
 * a group whose copies in the apply tree differ so, keep the best
 * copy after the decided source in the group's record.
 */
static void
dsl_clonedup_group_keep_next(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, const dsl_clonedup_group_t *g)
{
	dsl_clonedup_gsrc_t *ngs;
	dsl_clonedup_src_t *nn;
	dsl_clonedup_gsrc_t probe;
	dsl_clonedup_gsrc_t *gs;
	avl_index_t where;

	if (!w->dcw_group_mixed || w->dcw_group_next.dcs_birth == 0)
		return;
	if (dsl_clonedup_src_indexed(dcl, w, g))
		return;
	ngs = kmem_zalloc(sizeof (*ngs), KM_SLEEP);
	ngs->dcg_key = g->g_key;
	ngs->dcg_prop = g->g_prop;
	nn = kmem_alloc(sizeof (*nn), KM_SLEEP);
	probe.dcg_key = g->g_key;
	probe.dcg_prop = g->g_prop;
	mutex_enter(&dcl->dcl_lock);
	if (w->dcw_gen == dcl->dcl_gen) {
		gs = avl_find(&dcl->dcl_gsrc, &probe, &where);
		if (gs == NULL) {
			avl_insert(&dcl->dcl_gsrc, ngs, where);
			dcl->dcl_mem_used += sizeof (*ngs);
			gs = ngs;
			ngs = NULL;
		}
		if (gs->dcg_next == NULL) {
			gs->dcg_next = nn;
			dcl->dcl_mem_used += sizeof (*nn);
			nn = NULL;
		}
		*gs->dcg_next = w->dcw_group_next;
		dsl_clonedup_mem_note(dcl);
	}
	mutex_exit(&dcl->dcl_lock);
	if (ngs != NULL)
		kmem_free(ngs, sizeof (*ngs));
	if (nn != NULL)
		kmem_free(nn, sizeof (*nn));
}

/*
 * Every copy in a take is on a removing or indirect vdev, and no
 * older block serves the take.  The index sorts a group by vdev, so
 * the takes still to come can hold a live copy.  Make the best one
 * the source, as tier 3 would if it shared this take.  The takes
 * after this one find it cached.  B_FALSE says that the group has no
 * such copy left, and the worker keeps that for its later takes.
 */
static boolean_t
dsl_clonedup_group_live_src(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, const dsl_clonedup_group_t *g,
    dsl_clonedup_src_t *src)
{
	dsl_clonedup_entry_t *e;
	dsl_clonedup_entry_t *best = NULL;
	dsl_clonedup_src_t cand;
	dsl_clonedup_src_t live;

	if (w->dcw_group_nolive)
		return (B_FALSE);
	memset(&live, 0, sizeof (live));
	mutex_enter(&dcl->dcl_lock);
	e = dcl->dcl_index_active && w->dcw_gen == dcl->dcl_gen ?
	    avl_first(&dcl->dcl_index) : NULL;
	for (; e != NULL && e->dce_key == g->g_key &&
	    e->dce_prop == g->g_prop;
	    e = AVL_NEXT(&dcl->dcl_index, e)) {
		if (e->dce_flags & DCE_F_REMOVED)
			continue;
		dsl_clonedup_entry_to_src(e, &cand);
		if (best == NULL ||
		    dsl_clonedup_src_better(&cand, &live)) {
			best = e;
			live = cand;
		}
	}
	/* a block's other references sort next to it */
	for (int i = 0; best != NULL && i < 2; i++) {
		e = i == 0 ? AVL_PREV(&dcl->dcl_index, best) :
		    AVL_NEXT(&dcl->dcl_index, best);
		if (e != NULL &&
		    DVA_EQUAL(&e->dce_dva, &best->dce_dva) &&
		    e->dce_birth == best->dce_birth)
			live.dcs_flags |= DCE_F_KEPT;
	}
	mutex_exit(&dcl->dcl_lock);
	if (best == NULL) {
		w->dcw_group_nolive = B_TRUE;
		return (B_FALSE);
	}
	*src = live;
	w->dcw_group_src = live;
	return (B_TRUE);
}

/*
 * Note s in w->dcw_group_spec if it is a live copy on the special
 * class that outranks the one noted, see dsl_clonedup_group_spec().
 * DCE_F_KEPT there says that removed copies went onto it.
 */
static void
dsl_clonedup_spec_note(dsl_clonedup_worker_t *w,
    const dsl_clonedup_src_t *s)
{
	dsl_clonedup_src_t *c = &w->dcw_group_spec;

	if ((s->dcs_flags & (DCE_F_SPECIAL | DCE_F_REMOVED)) !=
	    DCE_F_SPECIAL)
		return;
	if (c->dcs_birth == 0 || dsl_clonedup_src_better(s, c)) {
		*c = *s;
		c->dcs_flags &= ~DCE_F_KEPT;
	}
}

/*
 * A copy on a removing or indirect vdev never survives, and
 * dsl_clonedup_src_keeps() leaves one on the special class out of a
 * take whose src is off that class.  It goes instead onto the best
 * live copy of the group on the special class that survives: one an
 * earlier take kept or took as src, one this take keeps, or one
 * still in the index, which dsl_clonedup_group_decide() then leaves
 * in place.  The index is walked once a group.  That copy keeps its
 * own block, so DCE_F_KEPT keeps the apply from punching it, and a
 * later take goes onto it too, see dsl_clonedup_group_choose_src().
 * B_FALSE says that the group has no such copy.
 */
static boolean_t
dsl_clonedup_group_spec(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    const dsl_clonedup_group_t *g)
{
	dsl_clonedup_entry_t *e;
	dsl_clonedup_src_t s;

	if (!w->dcw_group_spec_walked) {
		w->dcw_group_spec_walked = B_TRUE;
		mutex_enter(&dcl->dcl_lock);
		e = dcl->dcl_index_active &&
		    w->dcw_gen == dcl->dcl_gen ?
		    avl_first(&dcl->dcl_index) : NULL;
		for (; e != NULL && e->dce_key == g->g_key &&
		    e->dce_prop == g->g_prop;
		    e = AVL_NEXT(&dcl->dcl_index, e)) {
			dsl_clonedup_entry_to_src(e, &s);
			dsl_clonedup_spec_note(w, &s);
		}
		mutex_exit(&dcl->dcl_lock);
	}
	if (w->dcw_group_spec.dcs_birth == 0)
		return (B_FALSE);
	w->dcw_group_spec.dcs_flags |= DCE_F_KEPT;
	return (B_TRUE);
}

/*
 * Decide one group's source and move its destinations into the apply
 * tree.  The choice costs no I/O: the older block from phase two if
 * the group has one and dsl_clonedup_src_serves() accepts it,
 * otherwise the best of the group's own copies.  A copy that
 * dsl_clonedup_src_keeps() names stays out of the apply tree.
 * It is not validated here.  The apply reads its bp, and a group
 * whose source has gone stale falls back to a live copy of its own,
 * see dsl_clonedup_apply_one().
 */
static void
dsl_clonedup_group_decide(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, dsl_clonedup_group_t *g)
{
	dsl_clonedup_src_t src;
	const dsl_clonedup_src_t *es;
	boolean_t more = w->dcw_group_src_valid &&
	    w->dcw_group_key == g->g_key &&
	    w->dcw_group_prop == g->g_prop;

	if (!more) {
		memset(&w->dcw_group_next, 0,
		    sizeof (w->dcw_group_next));
		w->dcw_group_kind = 0;
		w->dcw_group_mixed = B_FALSE;
		w->dcw_group_nolive = B_FALSE;
		memset(&w->dcw_group_spec, 0,
		    sizeof (w->dcw_group_spec));
		w->dcw_group_spec_walked = B_FALSE;
	}
	/*
	 * A group larger than one take arrives once per take, and
	 * every take must reach the same source or each keeps a
	 * survivor of its own.  dsl_clonedup_group_choose_src()
	 * caches the last source by key and prop for that.  The cache
	 * is dropped at the end of the pass, not here.
	 */
	(void) dsl_clonedup_group_choose_src(w, g, 0, 0, &src);
	if ((src.dcs_flags & DCE_F_REMOVED) &&
	    !dsl_clonedup_group_live_src(dcl, w, g, &src))
		return;
	dsl_clonedup_group_next(w, g, &src);
	dsl_clonedup_spec_note(w, &src);
	for (uint_t i = 0; i < g->g_count; i++) {
		dsl_clonedup_src_t s;

		if (!dsl_clonedup_src_keeps(&src, g->g_entries[i]))
			continue;
		dsl_clonedup_entry_to_src(g->g_entries[i], &s);
		dsl_clonedup_spec_note(w, &s);
	}
	(void) dsl_clonedup_src_kept(dcl, w, g, 0, &src, B_TRUE);
	/* a known duplicate, whatever the apply makes of it */
	if (g->g_count >= 2 || g->g_src != NULL)
		dsl_clonedup_table_group(dcl, w->dcw_gen, g->g_key,
		    g->g_prop, &src);
	else if (!more)
		dsl_clonedup_table_single(dcl, w->dcw_gen,
		    g->g_entries[0]);

	for (uint_t i = 0; i < g->g_count; i++) {
		dsl_clonedup_entry_t *e = g->g_entries[i];

		if (e->dce_flags & DCE_F_SRCONLY)
			continue;
		if (DVA_EQUAL(&e->dce_dva, &src.dcs_dva) &&
		    e->dce_birth == src.dcs_birth)
			continue;
		if (DVA_EQUAL(&e->dce_dva,
		    &w->dcw_group_spec.dcs_dva) &&
		    e->dce_birth == w->dcw_group_spec.dcs_birth)
			continue;
		es = &src;
		if (dsl_clonedup_src_keeps(&src, e)) {
			if (!(e->dce_flags & DCE_F_REMOVED) ||
			    !dsl_clonedup_group_spec(dcl, w, g))
				continue;
			es = &w->dcw_group_spec;
		}
		dsl_clonedup_group_kind(w, e);
		e->dce_src = kmem_alloc(sizeof (src), KM_SLEEP);
		*e->dce_src = *es;
		mutex_enter(&dcl->dcl_lock);
		if (w->dcw_gen != dcl->dcl_gen) {
			mutex_exit(&dcl->dcl_lock);
			kmem_free(e->dce_src, sizeof (src));
			e->dce_src = NULL;
			break;
		}
		avl_add(&dcl->dcl_apply, e);
		if (dsl_clonedup_loc_shared(&dcl->dcl_apply, e))
			dcl->dcl_apply_shared++;
		dcl->dcl_nentries++;
		dcl->dcl_nsrc++;
		dcl->dcl_mem_used += sizeof (*e) + sizeof (src);
		dsl_clonedup_mem_note(dcl);
		mutex_exit(&dcl->dcl_lock);
		g->g_entries[i] = NULL;
	}
	dsl_clonedup_group_keep_next(dcl, w, g);
}

/*
 * Empty the checksum-ordered index into the apply tree.  Runs once,
 * before the first clone of the partition, and issues no I/O.
 */
static void
dsl_clonedup_order_index(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, zthr_t *zthr)
{
	dsl_clonedup_group_t g;
	dsl_clonedup_entry_t **buf;
	uint_t bufmax = dsl_clonedup_group_max();

	/*
	 * One array serves every group this pass takes, instead of an
	 * 8 KiB allocation per group across the whole index.  Nothing
	 * here outlives the iteration.
	 */
	buf = kmem_alloc(bufmax * sizeof (*buf), KM_SLEEP);
	/* set when done, but a receive's pass keeps the last run's */
	mutex_enter(&dcl->dcl_lock);
	if (w->dcw_gen == dcl->dcl_gen && dcl->dcl_recv_os == NULL)
		dcl->dcl_apply_total = 0;
	mutex_exit(&dcl->dcl_lock);
	while (!dsl_clonedup_stop(dcl, zthr) &&
	    dsl_clonedup_group_take(dcl, w, &g, buf, bufmax)) {
		dsl_clonedup_group_decide(dcl, w, &g);
		dsl_clonedup_group_free(&g);
		mutex_enter(&dcl->dcl_lock);
		if (dcl->dcl_apply_busy > 0)
			dcl->dcl_apply_busy--;
		if (w->dcw_gen != dcl->dcl_gen) {
			mutex_exit(&dcl->dcl_lock);
			break;
		}
		mutex_exit(&dcl->dcl_lock);
	}
	/*
	 * A cancelled pass leaves the rest of the index where it is,
	 * and the next run of the thread resumes it.  Marking it done
	 * would strand every entry it has not reached.
	 */
	mutex_enter(&dcl->dcl_lock);
	if (w->dcw_gen == dcl->dcl_gen) {
		dcl->dcl_apply_ready = dcl->dcl_index_active &&
		    avl_numnodes(&dcl->dcl_index) == 0;
		/* only destinations are left, and none has applied */
		if (dcl->dcl_apply_ready && dcl->dcl_recv_os == NULL)
			dcl->dcl_apply_total = dcl->dcl_nentries;
		if (dcl->dcl_apply_ready &&
		    dcl->dcl_apply_shared != 0) {
			zfs_dbgmsg("clonedup: %s: %llu apply "
			    "entries share a locator with another",
			    spa_name(dcl->dcl_dp->dp_spa),
			    (u_longlong_t)dcl->dcl_apply_shared);
		}
	}
	mutex_exit(&dcl->dcl_lock);
	w->dcw_group_src_valid = B_FALSE;
	memset(&w->dcw_group_spec, 0, sizeof (w->dcw_group_spec));
	w->dcw_group_spec_walked = B_FALSE;
	kmem_free(buf, bufmax * sizeof (*buf));
}

static boolean_t
dsl_clonedup_src_is(const dsl_clonedup_src_t *s, const dva_t *dva,
    uint64_t birth)
{
	return (s->dcs_birth == birth && DVA_EQUAL(&s->dcs_dva, dva));
}

/*
 * When the apply found e's source stale for an earlier copy of e's
 * group, hand w the live copy that took its place, as the group
 * source w tries first.  *tried gets that copy too, or a birth of 0.
 * *next gets the group's dcg_next, or a birth of 0.
 */
static void
dsl_clonedup_gsrc_get(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    const dsl_clonedup_entry_t *e, dsl_clonedup_src_t *tried,
    dsl_clonedup_src_t *next)
{
	const dsl_clonedup_src_t *s = e->dce_src;
	dsl_clonedup_gsrc_t probe;
	dsl_clonedup_gsrc_t *gs;
	dsl_clonedup_lost_t *lx;

	memset(tried, 0, sizeof (*tried));
	memset(next, 0, sizeof (*next));
	w->dcw_group_src_valid = B_FALSE;
	probe.dcg_key = e->dce_key;
	probe.dcg_prop = e->dce_prop;
	mutex_enter(&dcl->dcl_lock);
	gs = w->dcw_gen == dcl->dcl_gen ?
	    avl_find(&dcl->dcl_gsrc, &probe, NULL) : NULL;
	if (gs != NULL && gs->dcg_next != NULL)
		*next = *gs->dcg_next;
	if (gs != NULL && (lx = gs->dcg_lost) != NULL &&
	    dsl_clonedup_src_is(s, &lx->dcx_dva, lx->dcx_birth)) {
		*tried = lx->dcx_src;
		w->dcw_group_src = lx->dcx_src;
		w->dcw_group_key = e->dce_key;
		w->dcw_group_prop = e->dce_prop;
		w->dcw_group_src_valid = B_TRUE;
	}
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Record what one apply of e showed about its group, and say whether
 * to apply e again.  The first destination with work counts the
 * group.  A source other than the decided one means the decided one
 * was stale, and the copy the apply took instead serves the rest of
 * the group.  That copy is the one dsl_clonedup_gsrc_get() handed
 * out, the group's dcg_next, or e itself when no other copy worked.
 * If another worker has since recorded a copy e did not try, e goes
 * again, once.  So the group still ends up on one block, unless
 * dcg_next has gone stale too and a copy that fell back to itself
 * serves fewer copies than the decided source did.  An e on a
 * removing or indirect vdev serves no other copy, so it is not
 * recorded.  A record stays until the index goes, and the gen
 * changes with it.
 */
static boolean_t
dsl_clonedup_gsrc_put(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    const dsl_clonedup_entry_t *e, boolean_t live,
    const dsl_clonedup_src_t *tried, boolean_t last)
{
	const dsl_clonedup_src_t *s = e->dce_src;
	const dsl_clonedup_src_t *c = &w->dcw_group_src;
	dsl_clonedup_gsrc_t probe;
	dsl_clonedup_gsrc_t *gs;
	dsl_clonedup_gsrc_t *ngs = NULL;
	dsl_clonedup_lost_t *lx;
	dsl_clonedup_lost_t *nlx = NULL;
	avl_index_t where;
	boolean_t lost;
	boolean_t self;
	boolean_t newer;
	boolean_t again = B_FALSE;

	lost = w->dcw_group_src_valid &&
	    !dsl_clonedup_src_is(c, &s->dcs_dva, s->dcs_birth);
	if (!lost && !live)
		return (B_FALSE);
	self = lost &&
	    dsl_clonedup_src_is(c, &e->dce_dva, e->dce_birth);
	if (lost)
		nlx = kmem_zalloc(sizeof (*nlx), KM_SLEEP);

	probe.dcg_key = e->dce_key;
	probe.dcg_prop = e->dce_prop;
	mutex_enter(&dcl->dcl_lock);
	if (w->dcw_gen == dcl->dcl_gen &&
	    avl_find(&dcl->dcl_gsrc, &probe, NULL) == NULL) {
		mutex_exit(&dcl->dcl_lock);
		ngs = kmem_zalloc(sizeof (*ngs), KM_SLEEP);
		ngs->dcg_key = e->dce_key;
		ngs->dcg_prop = e->dce_prop;
		mutex_enter(&dcl->dcl_lock);
	}
	if (w->dcw_gen == dcl->dcl_gen) {
		gs = avl_find(&dcl->dcl_gsrc, &probe, &where);
		if (gs == NULL) {
			ASSERT3P(ngs, !=, NULL);
			avl_insert(&dcl->dcl_gsrc, ngs, where);
			dcl->dcl_mem_used += sizeof (*ngs);
			gs = ngs;
			ngs = NULL;
		}
		if (live && !gs->dcg_counted) {
			gs->dcg_counted = B_TRUE;
			dcl->dcl_phys.dclp_groups++;
		}
		lx = gs->dcg_lost;
		newer = lx != NULL && dsl_clonedup_src_is(s,
		    &lx->dcx_dva, lx->dcx_birth) &&
		    !dsl_clonedup_src_is(&lx->dcx_src,
		    &e->dce_dva, e->dce_birth) &&
		    !dsl_clonedup_src_is(&lx->dcx_src,
		    &tried->dcs_dva, tried->dcs_birth);
		if (self && newer && !last) {
			again = B_TRUE;
		} else if (lost && !(c->dcs_flags & DCE_F_REMOVED)) {
			if (lx == NULL) {
				lx = gs->dcg_lost = nlx;
				nlx = NULL;
				dcl->dcl_mem_used += sizeof (*lx);
			}
			lx->dcx_dva = s->dcs_dva;
			lx->dcx_birth = s->dcs_birth;
			lx->dcx_src = *c;
		}
		dsl_clonedup_mem_note(dcl);
	}
	mutex_exit(&dcl->dcl_lock);
	if (ngs != NULL)
		kmem_free(ngs, sizeof (*ngs));
	if (nlx != NULL)
		kmem_free(nlx, sizeof (*nlx));
	return (again);
}

/*
 * The copy the apply took for a group whose decided source, at dva
 * and birth, turned out stale.  The table names that copy instead.
 */
boolean_t
dsl_clonedup_table_lost(dsl_clonedup_t *dcl, uint64_t key,
    uint64_t prop, const dva_t *dva, uint64_t birth,
    dsl_clonedup_src_t *src)
{
	dsl_clonedup_gsrc_t probe;
	dsl_clonedup_gsrc_t *gs;
	boolean_t found = B_FALSE;

	probe.dcg_key = key;
	probe.dcg_prop = prop;
	mutex_enter(&dcl->dcl_lock);
	if (dcl->dcl_index_active && (gs = avl_find(&dcl->dcl_gsrc,
	    &probe, NULL)) != NULL && gs->dcg_lost != NULL &&
	    gs->dcg_lost->dcx_birth == birth &&
	    DVA_EQUAL(&gs->dcg_lost->dcx_dva, dva) &&
	    !dsl_clonedup_src_is(&gs->dcg_lost->dcx_src, dva,
	    birth)) {
		*src = gs->dcg_lost->dcx_src;
		found = B_TRUE;
	}
	mutex_exit(&dcl->dcl_lock);
	return (found);
}

/*
 * Apply one decided candidate.  It goes through the unordered path
 * as a group of one whose source is already chosen, so the yield
 * handshake, the batching and every per-destination check are the
 * same code in both orders.  What the candidate needs from the rest
 * of its group comes from dsl_clonedup_gsrc_get(), and what it
 * learns goes back through dsl_clonedup_gsrc_put().  A candidate
 * whose source failed, and that became its own source, has no pair
 * left.  It counts once, after its last pass, under the reason its
 * source failed for, or as stale when another copy took it in its
 * source's place.
 */
static void
dsl_clonedup_apply_one(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    dsl_clonedup_entry_t *e, boolean_t dryrun,
    dsl_clonedup_stats_t *acc, zthr_t *zthr)
{
	dsl_clonedup_entry_t *ep = e;
	dsl_clonedup_group_t g;
	dsl_clonedup_src_t tried;
	dsl_clonedup_src_t next;

	for (int pass = 0; ; pass++) {
		memset(&g, 0, sizeof (g));
		g.g_entries = &ep;
		g.g_count = 1;
		g.g_max = 1;
		g.g_key = e->dce_key;
		g.g_prop = e->dce_prop;
		g.g_src = e->dce_src;
		g.g_counted = B_TRUE;

		dsl_clonedup_gsrc_get(dcl, w, e, &tried, &next);
		if (next.dcs_birth != 0)
			g.g_next = &next;
		if (tried.dcs_birth != 0 &&
		    tried.dcs_objset == e->dce_objset &&
		    tried.dcs_object == e->dce_object &&
		    tried.dcs_blkid == e->dce_blkid) {
			g.g_lost = SET_ERROR(ESTALE);
			break;
		}
		dsl_clonedup_group_process(dcl, w, &g, dryrun, acc,
		    zthr);
		if (!dsl_clonedup_gsrc_put(dcl, w, e, g.g_live,
		    &tried, pass > 0))
			break;
	}
	w->dcw_group_src_valid = B_FALSE;
	if (g.g_lost != 0)
		dsl_clonedup_count_lost(acc, g.g_lost);

	kmem_free(e->dce_src, sizeof (*e->dce_src));
	kmem_cache_free(dsl_clonedup_entry_cache, e);
}

/*
 * Does another worker hold this dataset?  An unmounted destination is
 * taken with dmu_objset_own(), which is exclusive, so two workers on
 * one dataset would collide.  The apply tree sorts on the destination
 * dataset first, so skipping a claimed one lands the worker on the
 * next dataset rather than interleaving.
 */
static boolean_t
dsl_clonedup_ds_taken(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *me,
    uint64_t dsobj)
{
	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	for (uint_t i = 0; i < dcl->dcl_nworkers; i++) {
		dsl_clonedup_worker_t *o = dcl->dcl_workers[i];

		if (o == NULL || o == me)
			continue;
		if (o->dcw_claim_dst == dsobj)
			return (B_TRUE);
	}
	return (B_FALSE);
}

/*
 * The first entry of the dataset after dsobj.  The tree sorts on the
 * destination dataset, so one descent skips every entry of a dataset
 * another worker holds.  Stepping them one at a time is quadratic in
 * the candidate count and runs under dcl_lock.
 */
static dsl_clonedup_entry_t *
dsl_clonedup_apply_next_ds(dsl_clonedup_t *dcl, uint64_t dsobj)
{
	dsl_clonedup_entry_t probe;
	dsl_clonedup_src_t psrc;
	avl_index_t where;
	dsl_clonedup_entry_t *e;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dsobj == UINT64_MAX)
		return (NULL);
	memset(&probe, 0, sizeof (probe));
	memset(&psrc, 0, sizeof (psrc));
	probe.dce_src = &psrc;
	probe.dce_objset = dsobj + 1;
	e = avl_find(&dcl->dcl_apply, &probe, &where);
	if (e == NULL)
		e = avl_nearest(&dcl->dcl_apply, where, AVL_AFTER);
	return (e);
}

static dsl_clonedup_entry_t *
dsl_clonedup_apply_pop(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    boolean_t *taken)
{
	dsl_clonedup_entry_t *e;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	*taken = B_FALSE;
	e = avl_first(&dcl->dcl_apply);
	while (e != NULL) {
		if (!dsl_clonedup_ds_taken(dcl, w, e->dce_objset)) {
			avl_remove(&dcl->dcl_apply, e);
			dcl->dcl_nentries--;
			dcl->dcl_nsrc--;
			dcl->dcl_mem_used -= sizeof (*e) +
			    sizeof (*e->dce_src);
			w->dcw_claim_dst = e->dce_objset;
			return (e);
		}
		*taken = B_TRUE;
		e = dsl_clonedup_apply_next_ds(dcl, e->dce_objset);
	}
	w->dcw_claim_dst = 0;
	return (NULL);
}

/*
 * Fold in what the worker counted and drop its busy mark under one
 * hold of dcl_lock, so a partition cannot end with counts left out.
 */
static void
dsl_clonedup_apply_idle(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    boolean_t *busyp, dsl_clonedup_stats_t *st)
{
	if (!*busyp)
		return;
	mutex_enter(&dcl->dcl_lock);
	dsl_clonedup_stats_add(dcl, w, st);
	if (dcl->dcl_apply_busy > 0)
		dcl->dcl_apply_busy--;
	mutex_exit(&dcl->dcl_lock);
	memset(st, 0, sizeof (*st));
	*busyp = B_FALSE;
}

static void
dsl_clonedup_apply_ordered(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, zthr_t *zthr)
{
	dsl_pool_t *dp = dcl->dcl_dp;
	spa_t *spa = dp->dp_spa;
	dsl_clonedup_stats_t st = { 0 };
	dsl_clonedup_entry_t *e;
	boolean_t busy = B_FALSE;
	boolean_t dryrun;
	boolean_t last;
	boolean_t taken;

	/* dcl_w outlives an apply, so forget its busy dataset */
	w->dcw_busy_dst = 0;
	while (!dsl_clonedup_stop(dcl, zthr)) {
		/* a pause is the run's; a receive's pass has none */
		if ((dcl->dcl_recv_os == NULL &&
		    dsl_scan_is_paused_scrub(dp->dp_scan)) ||
		    !zfs_clonedup_apply_enabled ||
		    !zfs_clonedup_bclone_enabled())
			break;
		dsl_clonedup_yield_release(dcl, w);
		mutex_enter(&dcl->dcl_lock);
		e = NULL;
		taken = B_FALSE;
		if (dcl->dcl_index_active &&
		    w->dcw_gen == dcl->dcl_gen)
			e = dsl_clonedup_apply_pop(dcl, w, &taken);
		if (e == NULL) {
			mutex_exit(&dcl->dcl_lock);
			if (!taken)
				break;
			/*
			 * Only datasets another worker owns are left.
			 * Give up what this one holds so it is not
			 * the one they wait on, and look again.
			 */
			dsl_clonedup_batch_flush(dcl, w);
			dsl_clonedup_apply_idle(dcl, w, &busy, &st);
			dsl_clonedup_dst_rele(dcl, w);
			dsl_clonedup_src_rele(dcl, w);
			delay(1);
			continue;
		}
		if (!busy)
			dcl->dcl_apply_busy++;
		busy = B_TRUE;
		/*
		 * Both stay true for the gen.  The flags are the
		 * run's, and only the order pass adds to the tree.
		 */
		dryrun = (dcl->dcl_phys.dclp_flags &
		    DSF_CLONEDUP_DRYRUN) != 0;
		last = avl_numnodes(&dcl->dcl_apply) == 0;
		mutex_exit(&dcl->dcl_lock);

		dsl_clonedup_apply_one(dcl, w, e, dryrun, &st, zthr);

		if (last || dsl_clonedup_stale(dcl, w) ||
		    vdev_queue_pool_busy(spa))
			dsl_clonedup_batch_flush(dcl, w);
		if (w->dcw_batch.dcb_count == 0)
			dsl_clonedup_apply_idle(dcl, w, &busy, &st);
	}
	dsl_clonedup_batch_flush(dcl, w);
	dsl_clonedup_apply_idle(dcl, w, &busy, &st);
	mutex_enter(&dcl->dcl_lock);
	w->dcw_claim_dst = 0;
	mutex_exit(&dcl->dcl_lock);
}

boolean_t
dsl_clonedup_apply_check(void *arg, zthr_t *zthr)
{
	(void) zthr;
	spa_t *spa = arg;
	dsl_pool_t *dp = spa_get_dsl(spa);
	dsl_clonedup_t *dcl;
	boolean_t work;

	if (dp == NULL || (dcl = dp->dp_clonedup) == NULL)
		return (B_FALSE);
	if (!spa_writeable(spa) || spa_shutting_down(spa) ||
	    spa_load_state(spa) != SPA_LOAD_NONE)
		return (B_FALSE);
	/* a log to merge or a base to rewrite, with no run's work */
	mutex_enter(&dcl->dcl_lock);
	work = dsl_clonedup_table_bg_work(dcl);
	mutex_exit(&dcl->dcl_lock);
	if (work)
		return (B_TRUE);
	if (dsl_scan_is_paused_scrub(dp->dp_scan))
		return (B_FALSE);

	/* the table clones nothing, so the switches leave it be */
	mutex_enter(&dcl->dcl_lock);
	work = dcl->dcl_recv_os == NULL &&
	    dcl->dcl_phys.dclp_state == DSS_SCANNING &&
	    dsl_clonedup_table_work(dcl);
	mutex_exit(&dcl->dcl_lock);
	if (work)
		return (B_TRUE);
	if (!zfs_clonedup_apply_enabled ||
	    !zfs_clonedup_bclone_enabled())
		return (B_FALSE);

	mutex_enter(&dcl->dcl_lock);
	/*
	 * A receive drives the apply itself, on the same worker, so
	 * the thread must stay out of it until dcl_recv_os is clear.
	 */
	work = dcl->dcl_recv_os == NULL &&
	    dcl->dcl_phys.dclp_state == DSS_SCANNING &&
	    dcl->dcl_phys.dclp_phase == POOL_CLONEDUP_APPLY &&
	    dcl->dcl_index_active && (dcl->dcl_nentries > 0 ||
	    !avl_is_empty(&dcl->dcl_punch));
	mutex_exit(&dcl->dcl_lock);
	return (work);
}

typedef struct dsl_clonedup_wtask {
	dsl_clonedup_t		*wt_dcl;
	dsl_clonedup_worker_t	*wt_w;
	zthr_t			*wt_zthr;
} dsl_clonedup_wtask_t;

static uint_t
dsl_clonedup_worker_count(void)
{
	uint_t n = zfs_clonedup_apply_threads;

	if (n == 0)
		n = MAX(1, (max_ncpus + 3) / 4);
	return (MIN(MAX(1, n), DCL_MAX_WORKERS));
}

static void
dsl_clonedup_worker_run(void *arg)
{
	dsl_clonedup_wtask_t *wt = arg;
	dsl_clonedup_t *dcl = wt->wt_dcl;
	dsl_clonedup_worker_t *w = wt->wt_w;

	dsl_clonedup_batch_init(dcl, w);
	dsl_clonedup_dscache_init(w);
	dsl_clonedup_apply_ordered(dcl, w, wt->wt_zthr);
	dsl_clonedup_batch_flush(dcl, w);
	dsl_clonedup_dscache_fini(w);
	dsl_clonedup_batch_fini(w);
	dsl_clonedup_dst_rele(dcl, w);
	dsl_clonedup_src_rele(dcl, w);
	mutex_enter(&dcl->dcl_lock);
	dcl->dcl_apply_running--;
	cv_broadcast(&dcl->dcl_apply_cv);
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Run the apply on several workers.  The caller's worker is one of
 * them and runs here, so a single worker costs no taskq at all.
 */
static void
dsl_clonedup_apply_parallel(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, zthr_t *zthr)
{
	uint_t n = dsl_clonedup_worker_count();
	uint_t i;
	dsl_clonedup_wtask_t *wt = NULL;
	taskq_t *tq = NULL;

	for (i = 1; i < n; i++) {
		dcl->dcl_workers[i] = kmem_zalloc(sizeof (*w),
		    KM_SLEEP);
		dcl->dcl_workers[i]->dcw_gen = w->dcw_gen;
	}
	/* no yield reads a slot the count does not cover yet */
	mutex_enter(&dcl->dcl_yield_lock);
	dcl->dcl_workers[0] = w;
	dcl->dcl_nworkers = n;
	mutex_exit(&dcl->dcl_yield_lock);

	if (n > 1) {
		tq = taskq_create("clonedup_apply", n - 1,
		    minclsyspri, n - 1, n - 1, TASKQ_PREPOPULATE);
		wt = kmem_zalloc((n - 1) * sizeof (*wt), KM_SLEEP);
		mutex_enter(&dcl->dcl_lock);
		dcl->dcl_apply_running = n - 1;
		mutex_exit(&dcl->dcl_lock);
		for (i = 1; i < n; i++) {
			wt[i - 1].wt_dcl = dcl;
			wt[i - 1].wt_w = dcl->dcl_workers[i];
			wt[i - 1].wt_zthr = zthr;
			VERIFY(taskq_dispatch(tq,
			    dsl_clonedup_worker_run, &wt[i - 1],
			    TQ_SLEEP) != TASKQID_INVALID);
		}
	}

	dsl_clonedup_apply_ordered(dcl, w, zthr);

	if (tq != NULL) {
		/*
		 * A worker still running may be waiting for the
		 * dataset this thread holds, and nothing would
		 * release it until after the wait.
		 */
		dsl_clonedup_batch_flush(dcl, w);
		dsl_clonedup_dst_rele(dcl, w);
		dsl_clonedup_src_rele(dcl, w);
		for (;;) {
			(void) dsl_clonedup_stop(dcl, zthr);
			mutex_enter(&dcl->dcl_lock);
			if (dcl->dcl_apply_running == 0) {
				mutex_exit(&dcl->dcl_lock);
				break;
			}
			(void) cv_timedwait(&dcl->dcl_apply_cv,
			    &dcl->dcl_lock,
			    ddi_get_lbolt() + MSEC_TO_TICK(100));
			mutex_exit(&dcl->dcl_lock);
		}
		taskq_wait(tq);
		taskq_destroy(tq);
		kmem_free(wt, (n - 1) * sizeof (*wt));
	}
	/*
	 * A yield walks this array under dcl_yield_lock.  Shrink the
	 * count under it, so no walk still holds a pointer to a
	 * worker when the loop below frees it.
	 */
	mutex_enter(&dcl->dcl_yield_lock);
	dcl->dcl_nworkers = 1;
	mutex_exit(&dcl->dcl_yield_lock);
	for (i = 1; i < n; i++) {
		dsl_clonedup_worker_t *o = dcl->dcl_workers[i];

		dcl->dcl_workers[i] = NULL;
		kmem_free(o, sizeof (*w));
	}
}

static void
dsl_clonedup_apply_groups(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, zthr_t *zthr)
{
	/* see dsl_clonedup_yield_idle() */
	if (zthr != NULL) {
		atomic_inc_64(&dsl_clonedup_appliers);
		membar_sync();
	}
	dsl_clonedup_batch_init(dcl, w);
	dsl_clonedup_dscache_init(w);
	if (!dcl->dcl_apply_ready)
		dsl_clonedup_order_index(dcl, w, zthr);
	dsl_clonedup_apply_parallel(dcl, w, zthr);
	dsl_clonedup_batch_flush(dcl, w);
	dsl_clonedup_punch_srcs(dcl, w, zthr);
	dsl_clonedup_dscache_fini(w);
	dsl_clonedup_batch_fini(w);
	dsl_clonedup_dst_rele(dcl, w);
	dsl_clonedup_src_rele(dcl, w);
	if (zthr != NULL)
		atomic_dec_64(&dsl_clonedup_appliers);
}

void
dsl_clonedup_apply_thread(void *arg, zthr_t *zthr)
{
	spa_t *spa = arg;
	dsl_pool_t *dp = spa_get_dsl(spa);
	dsl_clonedup_t *dcl = dp->dp_clonedup;

	mutex_enter(&dcl->dcl_lock);
	/* first, as a paused run's work waits */
	if (dsl_clonedup_table_bg_work(dcl)) {
		mutex_exit(&dcl->dcl_lock);
		dsl_clonedup_table_bg_clean(dcl);
		dsl_clonedup_table_log_merge(dcl, zthr);
		dsl_clonedup_table_rewrite(dcl, zthr);
		return;
	}
	if (dcl->dcl_recv_os == NULL &&
	    dsl_clonedup_table_work(dcl)) {
		dcl->dcl_zthr = zthr;
		atomic_store_32(&dcl->dcl_apply_stop, B_FALSE);
		mutex_exit(&dcl->dcl_lock);
		dsl_clonedup_table_zthr(dcl, zthr);
		mutex_enter(&dcl->dcl_lock);
		dcl->dcl_zthr = NULL;
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	if (dcl->dcl_recv_os != NULL || !dcl->dcl_index_active ||
	    dcl->dcl_phys.dclp_phase != POOL_CLONEDUP_APPLY) {
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	dcl->dcl_w.dcw_gen = dcl->dcl_gen;
	dcl->dcl_w.dcw_group_src_valid = B_FALSE;
	dcl->dcl_zthr = zthr;
	atomic_store_32(&dcl->dcl_apply_stop, B_FALSE);
	mutex_exit(&dcl->dcl_lock);
	dsl_clonedup_apply_groups(dcl, &dcl->dcl_w, zthr);
	mutex_enter(&dcl->dcl_lock);
	dcl->dcl_zthr = NULL;
	mutex_exit(&dcl->dcl_lock);
}

/*
 * The pass a receive runs between its last record and its snapshot.
 * Only the blocks the receive wrote are indexed, and they are cloned
 * onto each other.  The receive owns the dataset, so no handle
 * is opened for it, and the pass holds no other: it does not count
 * as an applier and waits for no other operation's pause, see
 * dsl_clonedup_yield_pending().  The pass runs before its receive
 * asks the apply to yield.  The index walk reads the dataset's
 * on-disk tree, which names the received blocks only once they have
 * synced.  Nothing here reaches the disk but the clones and the
 * holes of all-zero blocks: the pool-wide record is saved and put
 * back, and status reports the saved copy until then.
 */
typedef struct dsl_clonedup_recv_arg {
	dsl_clonedup_t		*ra_dcl;
} dsl_clonedup_recv_arg_t;

/*
 * dsl_clonedup_bp_eligible() for the receive walks, which run in open
 * context with no config lock held.
 */
static boolean_t
dsl_clonedup_recv_eligible(spa_t *spa, const blkptr_t *bp,
    const dnode_phys_t *dnp, const zbookmark_phys_t *zb,
    uint8_t *flagsp)
{
	boolean_t ok;

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	ok = dsl_clonedup_bp_eligible(spa, bp, dnp, zb, flagsp);
	spa_config_exit(spa, SCL_VDEV, FTAG);
	return (ok);
}

/*
 * dsl_clonedup_wanted() for the receive walks, asked before the
 * config lock and the BRT lookup.  The index walk visits only blocks
 * born inside the window, so the partition is the one test left.
 * Only the pass's own thread changes it.
 */
static boolean_t
dsl_clonedup_recv_wanted(dsl_clonedup_t *dcl, const blkptr_t *bp)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;

	return (dsl_clonedup_partition_of(dsl_clonedup_bp_key(bp),
	    p->dclp_partition_shift) == p->dclp_partition);
}

static int
dsl_clonedup_recv_index_cb(spa_t *spa, zilog_t *zilog,
    const blkptr_t *bp, const zbookmark_phys_t *zb,
    const dnode_phys_t *dnp, void *arg)
{
	(void) zilog;
	dsl_clonedup_recv_arg_t *ra = arg;
	uint8_t flags = 0;

	if (issig())
		return (SET_ERROR(EINTR));
	if (bp == NULL || !dsl_clonedup_recv_wanted(ra->ra_dcl, bp) ||
	    !dsl_clonedup_recv_eligible(spa, bp, dnp, zb, &flags))
		return (0);
	if (brt_maybe_exists(spa, bp))
		flags |= DCE_F_MAYBE_SHARED;
	dsl_clonedup_visit(ra->ra_dcl, bp, zb, dnp, flags);
	return (0);
}

/* In syncing context, so a scan's setup cannot come in between. */
static int
dsl_clonedup_recv_claim_check(void *arg, dmu_tx_t *tx)
{
	(void) arg;
	dsl_pool_t *dp = dmu_tx_pool(tx);
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	int err = 0;

	if (dsl_scan_clonedup_scanning(dp))
		return (SET_ERROR(EBUSY));
	mutex_enter(&dcl->dcl_lock);
	if (dcl->dcl_index_active || dcl->dcl_recv_os != NULL ||
	    dcl->dcl_zthr != NULL)
		err = SET_ERROR(EBUSY);
	mutex_exit(&dcl->dcl_lock);
	return (err);
}

static void
dsl_clonedup_recv_claim_sync(void *arg, dmu_tx_t *tx)
{
	objset_t *os = arg;
	dsl_clonedup_t *dcl = dmu_tx_pool(tx)->dp_clonedup;

	mutex_enter(&dcl->dcl_lock);
	dcl->dcl_recv_os = os;
	dcl->dcl_recv_dsobj = dmu_objset_id(os);
	mutex_exit(&dcl->dcl_lock);
}

boolean_t
dsl_clonedup_recv_active(dsl_pool_t *dp)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	boolean_t active;

	if (dcl == NULL)
		return (B_FALSE);
	mutex_enter(&dcl->dcl_lock);
	active = dcl->dcl_recv_os != NULL;
	mutex_exit(&dcl->dcl_lock);
	return (active);
}

/* Why the pass cannot run, or ZFS_CLONEDUP_SKIP_NONE. */
static uint64_t
dsl_clonedup_recv_skip(dsl_pool_t *dp, objset_t *os,
    const dsl_clonedup_dsinfo_t *di)
{
	if (!spa_feature_is_enabled(dp->dp_spa,
	    SPA_FEATURE_BLOCK_CLONING))
		return (ZFS_CLONEDUP_SKIP_FEATURE);
	if (!zfs_clonedup_bclone_enabled())
		return (ZFS_CLONEDUP_SKIP_BCLONE);
	if (!zfs_clonedup_apply_enabled)
		return (ZFS_CLONEDUP_SKIP_APPLY);
	if (os->os_encrypted)
		return (ZFS_CLONEDUP_SKIP_ENCRYPTED);
	if (di->di_mode == ZFS_CLONEDUP_OFF)
		return (ZFS_CLONEDUP_SKIP_OFF);
	/* the apply refuses every destination under source */
	if (di->di_mode == ZFS_CLONEDUP_SOURCE)
		return (ZFS_CLONEDUP_SKIP_SOURCE);
	return (ZFS_CLONEDUP_SKIP_NONE);
}

/*
 * *skipp says why the pass did not start, and is
 * ZFS_CLONEDUP_SKIP_NONE once it has.  An error after that ended the
 * pass early, and the counts are what it reached.  rc holds the
 * stream's hints and, under -K, asks for the table's matches.  Each
 * partition clones what those name before its apply, and what the
 * pass learns goes into rc for the table.  fromobj is the from-
 * snapshot, whose blocks the receive holds.
 */
int
dsl_clonedup_recv(dsl_pool_t *dp, dsl_dataset_t *ds,
    dsl_clonedup_rctx_t *rc, uint64_t fromobj, uint64_t *clonedp,
    uint64_t *savedp, uint64_t *skipp)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	spa_t *spa = dp->dp_spa;
	dsl_clonedup_phys_t *saved;
	dsl_clonedup_phys_t *p;
	dsl_clonedup_recv_arg_t ra;
	dsl_clonedup_dsinfo_t di;
	dsl_clonedup_next_t next;
	objset_t *os;
	uint64_t min_txg;
	uint64_t unused;
	uint64_t part;
	uint64_t txg;
	uint64_t ftxg;
	int err;

	*clonedp = 0;
	*savedp = 0;
	*skipp = ZFS_CLONEDUP_SKIP_ERROR;
	if (dcl == NULL)
		return (SET_ERROR(ENOTSUP));
	dsl_pool_config_enter(dp, FTAG);
	err = dmu_objset_from_ds(ds, &os);
	dsl_pool_config_exit(dp, FTAG);
	if (err == 0)
		err = dsl_clonedup_ds_info_read(dp, ds->ds_object,
		    &di);
	if (err != 0)
		return (err);
	*skipp = dsl_clonedup_recv_skip(dp, os, &di);
	if (*skipp != ZFS_CLONEDUP_SKIP_NONE)
		return (SET_ERROR(ENOTSUP));
	err = dsl_sync_task(spa_name(spa),
	    dsl_clonedup_recv_claim_check,
	    dsl_clonedup_recv_claim_sync, os, 0,
	    ZFS_SPACE_CHECK_NONE);
	if (err != 0) {
		*skipp = err == EBUSY ? ZFS_CLONEDUP_SKIP_BUSY :
		    ZFS_CLONEDUP_SKIP_ERROR;
		return (err);
	}
	*skipp = ZFS_CLONEDUP_SKIP_NONE;

	saved = kmem_alloc(sizeof (*saved), KM_SLEEP);
	mutex_enter(&dcl->dcl_lock);
	p = &dcl->dcl_phys;
	*saved = *p;
	dcl->dcl_recv_saved = saved;
	min_txg = dsl_dataset_phys(ds)->ds_creation_txg - 1;
	memset(p, 0, sizeof (*p));
	p->dclp_version = DSL_CLONEDUP_PHYS_VERSION;
	p->dclp_last_txg = saved->dclp_last_txg;
	p->dclp_state = DSS_SCANNING;
	p->dclp_phase = POOL_CLONEDUP_INDEX;
	p->dclp_min_txg = min_txg;
	p->dclp_max_txg = spa_last_synced_txg(spa);
	p->dclp_start_time = gethrestime_sec();
	dcl->dcl_w.dcw_group_src_valid = B_FALSE;
	dcl->dcl_dbg_left = 16;
	DCL_BUMP(dcl, DCK_INDEX_WALKS, 1);
	dsl_clonedup_index_create(dcl);
	if (rc != NULL)
		dsl_clonedup_rctx_start(rc, ds, fromobj);
	dcl->dcl_recv_cd = rc;
	mutex_exit(&dcl->dcl_lock);
	DCL_BUMP(dcl, DCK_RECV_RUNS, 1);

	memset(&ra, 0, sizeof (ra));
	ra.ra_dcl = dcl;
	for (;;) {
		/* as dsl_scan_visitds() holds it to visit a root */
		rrw_enter(&ds->ds_bp_rwlock, RW_READER, FTAG);
		err = traverse_dataset(ds, min_txg,
		    TRAVERSE_PRE | TRAVERSE_PREFETCH_METADATA,
		    dsl_clonedup_recv_index_cb, &ra);
		rrw_exit(&ds->ds_bp_rwlock, FTAG);
		if (err != 0)
			break;
		ftxg = dsl_clonedup_recv_foreign(dcl, os);
		mutex_enter(&dcl->dcl_lock);
		if (dcl->dcl_nentries == 0) {
			next = dsl_clonedup_partition_done_locked(dcl,
			    &unused);
			mutex_exit(&dcl->dcl_lock);
			if (next != DCLN_WALK)
				break;
			/* as below, for the foreign clones */
			if (ftxg != 0 &&
			    (err = txg_wait_synced_flags(dp,
			    ftxg, TXG_WAIT_SIGNAL)) != 0)
				break;
			continue;
		}
		p->dclp_phase = POOL_CLONEDUP_APPLY;
		dcl->dcl_w.dcw_gen = dcl->dcl_gen;
		atomic_store_32(&dcl->dcl_apply_stop, B_FALSE);
		mutex_exit(&dcl->dcl_lock);
		dsl_clonedup_apply_groups(dcl, &dcl->dcl_w, NULL);
		if (atomic_load_32(&dcl->dcl_apply_stop)) {
			err = SET_ERROR(EINTR);
			break;
		}

		mutex_enter(&dcl->dcl_lock);
		/* switched off before it was done */
		if (dcl->dcl_nentries != 0 ||
		    !avl_is_empty(&dcl->dcl_punch)) {
			mutex_exit(&dcl->dcl_lock);
			err = SET_ERROR(ECANCELED);
			break;
		}
		next = dsl_clonedup_partition_done_locked(dcl,
		    &unused);
		part = p->dclp_partition;
		txg = MAX(dcl->dcl_apply_txg, ftxg);
		mutex_exit(&dcl->dcl_lock);
		if (next != DCLN_WALK)
			break;
		/*
		 * The next walk reads the dataset's tree from disk.
		 * The clones rewrote part of it, and their txg frees
		 * the blocks they replaced when it syncs.  A walk
		 * that starts first can reach those blocks after
		 * other writes have reused them, so wait for that
		 * txg.
		 */
		err = txg_wait_synced_flags(dp, txg, TXG_WAIT_SIGNAL);
		if (err != 0)
			break;
		zfs_dbgmsg("clonedup: partition %llu of the receive "
		    "into %llu on %s walks at synced txg %llu, "
		    "clones in txg %llu", (u_longlong_t)part,
		    (u_longlong_t)ds->ds_object, spa_name(spa),
		    (u_longlong_t)spa_last_synced_txg(spa),
		    (u_longlong_t)txg);
	}

	mutex_enter(&dcl->dcl_lock);
	*clonedp = p->dclp_applied;
	*savedp = p->dclp_bytes_saved + p->dclp_bytes_saved_snapheld;
	zfs_dbgmsg("clonedup: receive into %llu on %s: %llu blocks "
	    "indexed, %llu candidates, %llu cloned, %llu bytes, "
	    "err %d",
	    (u_longlong_t)ds->ds_object, spa_name(spa),
	    (u_longlong_t)p->dclp_blocks_indexed,
	    (u_longlong_t)p->dclp_candidates, (u_longlong_t)*clonedp,
	    (u_longlong_t)*savedp, err);
	dsl_clonedup_index_destroy(dcl);
	*p = *saved;
	dcl->dcl_recv_saved = NULL;
	mutex_exit(&dcl->dcl_lock);
	dsl_clonedup_recv_end(dcl);
	mutex_enter(&dcl->dcl_lock);
	dcl->dcl_recv_cd = NULL;
	dcl->dcl_recv_os = NULL;
	dcl->dcl_recv_dsobj = 0;
	mutex_exit(&dcl->dcl_lock);
	kmem_free(saved, sizeof (*saved));
	return (err);
}

void
dsl_clonedup_apply_wakeup(spa_t *spa)
{
	if (spa->spa_clonedup_apply_zthr != NULL)
		zthr_wakeup(spa->spa_clonedup_apply_zthr);
}

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, scan_mem_max, U64,
	ZMOD_RW,
	"Bytes the clonedup index may use (0 = RAM / lim_fact)");

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, index_filter, UINT,
	ZMOD_RW, "Clonedup counting pre-pass: 0 off, 1 on, 2 auto");

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, index_filter_shift,
	UINT, ZMOD_RW, "Clonedup filter slots as a power of two");

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, apply_enabled, INT,
	ZMOD_RW, "Run the clonedup apply thread");

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, apply_threads, UINT,
	ZMOD_RW, "Apply workers, 0 for one per four cores");

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, apply_blocks_per_txg,
	UINT, ZMOD_RW,
	"Most blocks the apply workers put in one txg");

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, apply_txg_delay, UINT,
	ZMOD_RW, "Debug: ms to sleep before queueing each block");

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, apply_verify_delay,
	UINT, ZMOD_RW, "Debug: ms to sleep under a verify's locks");

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, yield_timeout_ms, UINT,
	ZMOD_RW, "ms an admin operation waits for the apply thread");
