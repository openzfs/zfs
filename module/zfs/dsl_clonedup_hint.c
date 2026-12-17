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
 * Clone hints, and receive -K.
 *
 * A send looks each block the BRT may share up in the clonedup table.
 * An entry that names a snapshot holding the very same block gives a
 * hint in the block's DRR_WRITE record: the snapshot's guid, the
 * object and the offset.  A receive under -k or -K clones the block
 * it wrote from the place a hint names, and under -K it looks its
 * own table up for every block it wrote.
 *
 * Neither keeps a place past one read, so a destroy waits at most for
 * the reads in progress.  A place is read in three steps.  Step one
 * holds the snapshot under the config lock, as zfs list does, checks
 * its guid, and copies its root block pointer and creation txg.  Step
 * two takes the config lock again, holds the place once more and
 * checks it against what step one saw, then reads its tree down to
 * the block with ds_bp_rwlock held as reader.  No sync task runs
 * while the config lock is held, so no destroy, rollback or receive
 * can free the tree during the read.  A head frees the blocks its
 * writes replace in the txg that rewrites its root, and that txg
 * cannot finish while ds_bp_rwlock is held.  Last, the reader
 * compares the block pointer it found with the one it expects.
 *
 * A receive clones from such a place in batches, and a batch's holds
 * take as many transactions as the cap on their memory needs, see
 * dch_batch().  Each assigns txg T and, with the transaction still
 * held, waits until T - 1 has synced.
 * Then, under the config lock, it requires each source snapshot to
 * have the guid and creation txg it read before.  A destroy that ran
 * in T - 1 or before fails that check.  One that runs later runs
 * after spa_sync() has added T's clones to the BRT, so it frees the
 * block through the BRT and the clone keeps it.  Blocks of the
 * dataset received into and of its from-snapshot, which the receive
 * holds, skip the wait and the check.  A batch clones no source on
 * a removing or indirect vdev, see zfs_clonedup_dst_finish().
 */

#include <sys/dsl_clonedup_hint.h>
#include <sys/dsl_pool.h>
#include <sys/dsl_dataset.h>
#include <sys/dsl_dir.h>
#include <sys/dsl_prop.h>
#include <sys/dmu_objset.h>
#include <sys/dmu_tx.h>
#include <sys/dnode.h>
#include <sys/arc.h>
#include <sys/zio.h>
#include <sys/zio_checksum.h>
#include <sys/zap.h>
#include <sys/zfeature.h>
#include <sys/blkptr.h>
#include <sys/brt.h>
#include <sys/brt_impl.h>
#include <sys/btree.h>
#include <sys/txg.h>
#include <sys/spa_impl.h>
#include <sys/vdev_impl.h>
#include <zfs_prop.h>
#include <cityhash.h>

/* Test only: ms a clone batch sleeps before it assigns its txg. */
static uint_t zfs_clonedup_recv_assign_delay_ms = 0;

/* Snapshots a chain steps under one config lock hold. */
#define	DCH_STEP		64
/* Blocks one clone batch takes. */
#define	DCH_BATCH		1024
/* Members of one group the receive takes. */
#define	DCH_GROUP_MAX		1024
/* Lookups a reader makes before it reads its view again. */
#define	DCH_RELOOK		1000
/* How long a reader trusts a snapshot it held, in ns. */
#define	DCH_S1_TTL		SEC2NSEC(1)
/* Bits of filter per entry, and hashes, for a send's tier 4. */
#define	DCH_FBITS		10
#define	DCH_FHASH		4

#define	DCH_BLKSZ(dnp)	((uint64_t)(dnp)->dn_datablkszsec << \
	SPA_MINBLOCKSHIFT)

/* A test delay, read each nap, so setting it to 0 ends the sleep. */
static void
dch_sleep(volatile uint_t *msp)
{
	for (uint_t t = 0; t < *msp && !issig(); t += 10)
		delay(MAX(1, MSEC_TO_TICK(10)));
}

/*
 * A head's chain of snapshots, newest first, each as its creation
 * txg, object and guid.  It is read DCH_STEP snapshots under one
 * config lock hold, and goes into origins.
 */
typedef struct dch_snap {
	uint64_t	sn_txg;
	uint64_t	sn_obj;
	uint64_t	sn_guid;
} dch_snap_t;

typedef struct dch_chain {
	avl_node_t	ch_node;
	uint64_t	ch_head;
	uint64_t	ch_guid;	/* 0 takes any */
	boolean_t	ch_started;
	boolean_t	ch_done;
	boolean_t	ch_dead;	/* the head is gone */
	int		ch_err;		/* a hold failed otherwise */
	uint64_t	ch_next;
	dch_snap_t	*ch_snaps;
	uint64_t	ch_n;
	uint64_t	ch_cap;
} dch_chain_t;

static int
dch_chain_compare(const void *a, const void *b)
{
	const dch_chain_t *x = a;
	const dch_chain_t *y = b;
	int c = TREE_CMP(x->ch_head, y->ch_head);

	return (c != 0 ? c : TREE_CMP(x->ch_guid, y->ch_guid));
}

static void
dch_chain_push(dch_chain_t *ch, uint64_t txg, uint64_t obj,
    uint64_t guid)
{
	if (ch->ch_n == ch->ch_cap) {
		uint64_t ncap = MAX(64, ch->ch_cap * 2);
		dch_snap_t *n = vmem_alloc(ncap * sizeof (*n),
		    KM_SLEEP);

		if (ch->ch_snaps != NULL) {
			memcpy(n, ch->ch_snaps,
			    ch->ch_n * sizeof (*n));
			vmem_free(ch->ch_snaps,
			    ch->ch_cap * sizeof (*n));
		}
		ch->ch_snaps = n;
		ch->ch_cap = ncap;
	}
	ch->ch_snaps[ch->ch_n].sn_txg = txg;
	ch->ch_snaps[ch->ch_n].sn_obj = obj;
	ch->ch_snaps[ch->ch_n].sn_guid = guid;
	ch->ch_n++;
}

/*
 * The next snapshot to push, read again from the last one pushed: a
 * destroy since the last step may have freed the one ch_next names,
 * and its number may name another dataset's by now.  A chain whose
 * last snapshot is gone starts again from its head.  The config lock
 * is held.
 */
static void
dch_chain_resume(dsl_pool_t *dp, dch_chain_t *ch)
{
	dch_snap_t *last;
	dsl_dataset_t *ds;
	int err;

	if (!ch->ch_started || ch->ch_n == 0)
		return;
	last = &ch->ch_snaps[ch->ch_n - 1];
	err = dsl_dataset_hold_obj(dp, last->sn_obj, FTAG, &ds);
	if (err == 0) {
		if (ds->ds_is_snapshot &&
		    dsl_dataset_phys(ds)->ds_guid == last->sn_guid) {
			ch->ch_next =
			    dsl_dataset_phys(ds)->ds_prev_snap_obj;
			dsl_dataset_rele(ds, FTAG);
			return;
		}
		dsl_dataset_rele(ds, FTAG);
	} else if (err != ENOENT && err != EINVAL) {
		ch->ch_err = err;
		ch->ch_next = 0;
		return;
	}
	ch->ch_n = 0;
	ch->ch_next = 0;
	ch->ch_started = B_FALSE;
}

static void
dch_chain_step(dsl_pool_t *dp, dch_chain_t *ch)
{
	uint64_t origin = 0;
	dsl_dataset_t *ds;
	int err;
	int i = 0;

	if (ch->ch_done)
		return;
	dsl_pool_config_enter(dp, FTAG);
	if (dp->dp_origin_snap != NULL)
		origin = dp->dp_origin_snap->ds_object;
	dch_chain_resume(dp, ch);
	if (!ch->ch_started) {
		ch->ch_started = B_TRUE;
		if ((err = dsl_dataset_hold_obj(dp, ch->ch_head, FTAG,
		    &ds)) != 0) {
			ch->ch_dead = ch->ch_done = B_TRUE;
			if (err != ENOENT && err != EINVAL)
				ch->ch_err = err;
			goto out;
		}
		if (ds->ds_is_snapshot || (ch->ch_guid != 0 &&
		    dsl_dataset_phys(ds)->ds_guid != ch->ch_guid)) {
			dsl_dataset_rele(ds, FTAG);
			ch->ch_dead = ch->ch_done = B_TRUE;
			goto out;
		}
		ch->ch_next = dsl_dataset_phys(ds)->ds_prev_snap_obj;
		dsl_dataset_rele(ds, FTAG);
	}
	for (i = 0; i < DCH_STEP && ch->ch_next != 0 &&
	    ch->ch_next != origin; i++) {
		if ((err = dsl_dataset_hold_obj(dp, ch->ch_next, FTAG,
		    &ds)) != 0) {
			if (err != ENOENT)
				ch->ch_err = err;
			break;
		}
		if (!ds->ds_is_snapshot) {
			dsl_dataset_rele(ds, FTAG);
			break;
		}
		dch_chain_push(ch,
		    dsl_dataset_phys(ds)->ds_creation_txg,
		    ds->ds_object, dsl_dataset_phys(ds)->ds_guid);
		ch->ch_next = dsl_dataset_phys(ds)->ds_prev_snap_obj;
		dsl_dataset_rele(ds, FTAG);
	}
	if (i < DCH_STEP || ch->ch_next == 0 || ch->ch_next == origin)
		ch->ch_done = B_TRUE;
out:
	dsl_pool_config_exit(dp, FTAG);
}

/*
 * The oldest snapshot of the chain made at or after txg.  ENOENT
 * means there is none, and EIO that a hold failed on the way.
 */
static int
dch_chain_find(dsl_pool_t *dp, dch_chain_t *ch, uint64_t txg,
    dch_snap_t *sn)
{
	uint64_t lo = 0;
	uint64_t hi;

	while (!ch->ch_done && (ch->ch_n == 0 ||
	    ch->ch_snaps[ch->ch_n - 1].sn_txg >= txg))
		dch_chain_step(dp, ch);
	hi = ch->ch_n;
	/* the first snapshot older than txg */
	while (lo < hi) {
		uint64_t mid = lo + (hi - lo) / 2;

		if (ch->ch_snaps[mid].sn_txg >= txg)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (ch->ch_err != 0 && lo == ch->ch_n)
		return (SET_ERROR(EIO));
	if (lo == 0)
		return (ch->ch_err != 0 ? SET_ERROR(EIO) :
		    SET_ERROR(ENOENT));
	*sn = ch->ch_snaps[lo - 1];
	return (0);
}

static dch_chain_t *
dch_chain_get(avl_tree_t *t, uint64_t head, uint64_t guid)
{
	dch_chain_t probe;
	dch_chain_t *ch;
	avl_index_t where;

	probe.ch_head = head;
	probe.ch_guid = guid;
	if ((ch = avl_find(t, &probe, &where)) != NULL)
		return (ch);
	ch = kmem_zalloc(sizeof (*ch), KM_SLEEP);
	ch->ch_head = head;
	ch->ch_guid = guid;
	avl_insert(t, ch, where);
	return (ch);
}

static void
dch_chain_free(dch_chain_t *ch)
{
	if (ch->ch_snaps != NULL)
		vmem_free(ch->ch_snaps,
		    ch->ch_cap * sizeof (dch_snap_t));
	kmem_free(ch, sizeof (*ch));
}

static void
dch_chains_init(avl_tree_t *t)
{
	avl_create(t, dch_chain_compare, sizeof (dch_chain_t),
	    offsetof(dch_chain_t, ch_node));
}

static void
dch_chains_fini(avl_tree_t *t)
{
	void *cookie = NULL;
	dch_chain_t *ch;

	while ((ch = avl_destroy_nodes(t, &cookie)) != NULL)
		dch_chain_free(ch);
	avl_destroy(t);
}

/*
 * Step one: hold the snapshot under the config lock, check it, and
 * copy what the read needs.  A source must be a snapshot, not
 * encrypted and not clonedup=off.  s1_err is ENOENT or ESRCH when
 * the snapshot is gone, ENOTSUP when it cannot serve, and the hold's
 * error otherwise.  A run's lookups also read a head this way, see
 * dch_step1_head().
 */
typedef struct dch_s1 {
	avl_node_t	s1_node;
	uint64_t	s1_obj;
	uint64_t	s1_guid;
	int		s1_err;
	hrtime_t	s1_time;
	uint64_t	s1_ctxg;
	uint64_t	s1_head;
	uint64_t	s1_hguid;
	boolean_t	s1_ishead;	/* s1_obj is the head */
	uint64_t	s1_synced;	/* synced txg, for a head */
	blkptr_t	s1_bp;
} dch_s1_t;

static int
dch_s1_compare(const void *a, const void *b)
{
	return (TREE_CMP(((const dch_s1_t *)a)->s1_obj,
	    ((const dch_s1_t *)b)->s1_obj));
}

static void
dch_step1_read(dsl_pool_t *dp, dch_s1_t *s1)
{
	dsl_dataset_t *ds;
	dsl_dataset_t *hds;
	uint64_t mode = ZFS_CLONEDUP_OFF;
	uint64_t head;

	s1->s1_time = gethrtime();
	dsl_pool_config_enter(dp, FTAG);
	s1->s1_err = dsl_dataset_hold_obj(dp, s1->s1_obj, FTAG, &ds);
	if (s1->s1_err != 0) {
		dsl_pool_config_exit(dp, FTAG);
		return;
	}
	(void) dsl_prop_get_int_ds(ds,
	    zfs_prop_to_name(ZFS_PROP_CLONEDUP), &mode);
	if (!ds->ds_is_snapshot ||
	    dsl_dataset_phys(ds)->ds_guid != s1->s1_guid) {
		s1->s1_err = SET_ERROR(ESRCH);
	} else if (ds->ds_dir->dd_crypto_obj != 0 ||
	    mode == ZFS_CLONEDUP_OFF) {
		s1->s1_err = SET_ERROR(ENOTSUP);
	} else {
		s1->s1_ctxg = dsl_dataset_phys(ds)->ds_creation_txg;
		s1->s1_bp = dsl_dataset_phys(ds)->ds_bp;
		head = dsl_dir_phys(ds->ds_dir)->dd_head_dataset_obj;
		s1->s1_head = head;
		s1->s1_hguid = 0;
		if (head != 0 && dsl_dataset_hold_obj(dp, head, FTAG,
		    &hds) == 0) {
			s1->s1_hguid = dsl_dataset_phys(hds)->ds_guid;
			dsl_dataset_rele(hds, FTAG);
		}
	}
	dsl_dataset_rele(ds, FTAG);
	dsl_pool_config_exit(dp, FTAG);
}

/* Step one, from a cache that trusts a result for DCH_S1_TTL. */
static const dch_s1_t *
dch_step1(dsl_pool_t *dp, avl_tree_t *t, uint64_t obj, uint64_t guid)
{
	dch_s1_t probe;
	dch_s1_t *s1;
	avl_index_t where;

	probe.s1_obj = obj;
	s1 = avl_find(t, &probe, &where);
	if (s1 == NULL) {
		s1 = kmem_zalloc(sizeof (*s1), KM_SLEEP);
		s1->s1_obj = obj;
		s1->s1_guid = guid;
		avl_insert(t, s1, where);
	} else if (s1->s1_guid == guid && !s1->s1_ishead &&
	    gethrtime() - s1->s1_time < DCH_S1_TTL) {
		return (s1);
	}
	s1->s1_guid = guid;
	s1->s1_ishead = B_FALSE;
	dch_step1_read(dp, s1);
	return (s1);
}

/*
 * Step one for a head place.  The head is refused when it is
 * encrypted, clonedup=off or inconsistent, as the matching walk
 * refuses it.  s1_err is ENOENT or ESRCH when the head is gone or
 * its guid differs, ENOTSUP when it is encrypted or clonedup=off,
 * and EBUSY when it is inconsistent.
 */
static void
dch_step1_head_read(dsl_pool_t *dp, dch_s1_t *s1)
{
	dsl_dataset_t *ds;
	uint64_t mode = ZFS_CLONEDUP_OFF;

	s1->s1_time = gethrtime();
	s1->s1_synced = spa_last_synced_txg(dp->dp_spa);
	dsl_pool_config_enter(dp, FTAG);
	s1->s1_err = dsl_dataset_hold_obj(dp, s1->s1_obj, FTAG, &ds);
	if (s1->s1_err != 0) {
		dsl_pool_config_exit(dp, FTAG);
		return;
	}
	(void) dsl_prop_get_int_ds(ds,
	    zfs_prop_to_name(ZFS_PROP_CLONEDUP), &mode);
	if (ds->ds_is_snapshot ||
	    dsl_dataset_phys(ds)->ds_guid != s1->s1_guid) {
		s1->s1_err = SET_ERROR(ESRCH);
	} else if (ds->ds_dir->dd_crypto_obj != 0 ||
	    mode == ZFS_CLONEDUP_OFF) {
		s1->s1_err = SET_ERROR(ENOTSUP);
	} else if (dsl_dataset_phys(ds)->ds_flags &
	    DS_FLAG_INCONSISTENT) {
		s1->s1_err = SET_ERROR(EBUSY);
	} else {
		s1->s1_ctxg = 0;
		s1->s1_head = s1->s1_obj;
		s1->s1_hguid = s1->s1_guid;
	}
	dsl_dataset_rele(ds, FTAG);
	dsl_pool_config_exit(dp, FTAG);
}

/*
 * Step one for a head, from the same cache.  A head can change every
 * txg, so its copy is trusted only while the last synced txg has not
 * moved, and fresh reads it again whatever the cache holds.
 */
static const dch_s1_t *
dch_step1_head(dsl_pool_t *dp, avl_tree_t *t, uint64_t obj,
    uint64_t guid, boolean_t fresh)
{
	dch_s1_t probe;
	dch_s1_t *s1;
	avl_index_t where;

	probe.s1_obj = obj;
	s1 = avl_find(t, &probe, &where);
	if (s1 == NULL) {
		s1 = kmem_zalloc(sizeof (*s1), KM_SLEEP);
		s1->s1_obj = obj;
		avl_insert(t, s1, where);
	} else if (!fresh && s1->s1_ishead && s1->s1_guid == guid &&
	    s1->s1_synced == spa_last_synced_txg(dp->dp_spa)) {
		return (s1);
	}
	s1->s1_guid = guid;
	s1->s1_ishead = B_TRUE;
	dch_step1_head_read(dp, s1);
	return (s1);
}

static void
dch_s1s_init(avl_tree_t *t)
{
	avl_create(t, dch_s1_compare, sizeof (dch_s1_t),
	    offsetof(dch_s1_t, s1_node));
}

static void
dch_s1s_fini(avl_tree_t *t)
{
	void *cookie = NULL;
	dch_s1_t *s1;

	while ((s1 = avl_destroy_nodes(t, &cookie)) != NULL)
		kmem_free(s1, sizeof (*s1));
	avl_destroy(t);
}

/*
 * Hold again the place s1 read, under the config lock the caller
 * holds.  ENOENT when it is gone, has another kind or guid, or is a
 * snapshot whose ds_bp moved.
 */
static int
dch_place_hold(dsl_pool_t *dp, const dch_s1_t *s1, const void *tag,
    dsl_dataset_t **dsp)
{
	dsl_dataset_t *ds;
	int err;

	err = dsl_dataset_hold_obj(dp, s1->s1_obj, tag, &ds);
	if (err == ENOENT || err == EINVAL)
		return (SET_ERROR(ENOENT));
	if (err != 0)
		return (err);
	if (ds->ds_is_snapshot == s1->s1_ishead ||
	    dsl_dataset_phys(ds)->ds_guid != s1->s1_guid ||
	    (!s1->s1_ishead && !BP_EQUAL(&dsl_dataset_phys(ds)->ds_bp,
	    &s1->s1_bp))) {
		dsl_dataset_rele(ds, tag);
		return (SET_ERROR(ENOENT));
	}
	*dsp = ds;
	return (0);
}

/*
 * Step two reads down a place's tree.  The caller holds the config
 * lock, the place and its ds_bp_rwlock, so nothing can reuse a block
 * the read is about to read.  A range that an indirect vdev no longer
 * maps fails its checksum and raises no report.
 */
static int
dch_read(spa_t *spa, const blkptr_t *bp, const zbookmark_phys_t *zb,
    arc_buf_t **abp)
{
	arc_flags_t af = ARC_FLAG_WAIT;
	int err;

	*abp = NULL;
	if (BP_IS_HOLE(bp) || BP_IS_EMBEDDED(bp) ||
	    BP_IS_REDACTED(bp))
		return (SET_ERROR(ENOENT));
	/* arc_buf_fill() swaps a block of the other byte order */
	if (BP_IS_PROTECTED(bp))
		return (SET_ERROR(ENOTSUP));
	err = arc_read(NULL, spa, bp, arc_getbuf_func, abp,
	    ZIO_PRIORITY_ASYNC_READ, ZIO_FLAG_CANFAIL |
	    ZIO_FLAG_SPECULATIVE, &af, zb);
	if (err == 0 && *abp == NULL)
		err = SET_ERROR(EIO);
	if (err != 0 && *abp != NULL)
		arc_buf_destroy(*abp, abp);
	return (err);
}

static uint64_t
dch_shr(uint64_t v, uint64_t sh)
{
	return (sh >= 64 ? 0 : v >> sh);
}

/* The level 0 block pointer of blkid under the dnode at dnp. */
static int
dch_l0(spa_t *spa, uint64_t dsobj, uint64_t object,
    const dnode_phys_t *dnp, uint64_t blkid, blkptr_t *out)
{
	int nlevels = dnp->dn_nlevels;
	int epbs = dnp->dn_indblkshift - SPA_BLKPTRSHIFT;
	uint64_t idx;
	blkptr_t bp;

	if (nlevels < 1 || nlevels > DN_MAX_LEVELS ||
	    dnp->dn_nblkptr < 1 || dnp->dn_nblkptr > DN_MAX_NBLKPTR ||
	    dnp->dn_indblkshift < DN_MIN_INDBLKSHIFT ||
	    dnp->dn_indblkshift > DN_MAX_INDBLKSHIFT)
		return (SET_ERROR(EINVAL));
	idx = dch_shr(blkid, (uint64_t)epbs * (nlevels - 1));
	if (idx >= dnp->dn_nblkptr)
		return (SET_ERROR(ENOENT));
	bp = dnp->dn_blkptr[idx];
	for (int lvl = nlevels - 1; lvl > 0; lvl--) {
		zbookmark_phys_t zb;
		arc_buf_t *ab;
		uint64_t i;
		int err;

		if (BP_IS_HOLE(&bp))
			return (SET_ERROR(ENOENT));
		if (BP_GET_LEVEL(&bp) != lvl)
			return (SET_ERROR(EINVAL));
		SET_BOOKMARK(&zb, dsobj, object, lvl,
		    dch_shr(blkid, (uint64_t)epbs * lvl));
		if ((err = dch_read(spa, &bp, &zb, &ab)) != 0)
			return (err);
		i = dch_shr(blkid, (uint64_t)epbs * (lvl - 1)) &
		    ((1ULL << epbs) - 1);
		if ((i + 1) * sizeof (blkptr_t) > arc_buf_size(ab)) {
			arc_buf_destroy(ab, &ab);
			return (SET_ERROR(EINVAL));
		}
		bp = ((blkptr_t *)ab->b_data)[i];
		arc_buf_destroy(ab, &ab);
	}
	if (BP_IS_HOLE(&bp))
		return (SET_ERROR(ENOENT));
	if (BP_GET_LEVEL(&bp) != 0)
		return (SET_ERROR(EINVAL));
	*out = bp;
	return (0);
}

/*
 * The dnode at slot idx of a block of nslots meta-dnode slots, which
 * must be the first slot of an allocated dnode.  The slots are walked
 * from the start, as dnode_hold_impl() does.  A slot inside a larger
 * dnode holds that dnode's bonus bytes, which a stream sets.
 */
static int
dch_dnode_slot(const dnode_phys_t *blk, uint64_t nslots, uint64_t idx,
    dnode_phys_t *dnp)
{
	uint64_t i = 0;

	while (i < nslots) {
		uint64_t n = 1;

		if (blk[i].dn_type != DMU_OT_NONE)
			n += blk[i].dn_extra_slots;
		if (i + n > nslots)
			return (SET_ERROR(EINVAL));
		if (idx < i + n) {
			if (idx != i || blk[i].dn_type == DMU_OT_NONE)
				return (SET_ERROR(ENOENT));
			memcpy(dnp, &blk[i], sizeof (*dnp));
			return (0);
		}
		i += n;
	}
	return (SET_ERROR(ENOENT));
}

/*
 * The block pointer of (object, blkid) in the tree under rootbp, and
 * the object's dnode.  Only file and volume data qualifies, and every
 * block pointer comes from a block of that tree.
 */
static int
dch_step2_read(spa_t *spa, uint64_t dsobj, const blkptr_t *rootbp,
    uint64_t object, uint64_t blkid, blkptr_t *bp, dnode_phys_t *dnp)
{
	zbookmark_phys_t zb;
	arc_buf_t *ab;
	uint64_t mblksz;
	uint64_t mblkid;
	uint64_t off;
	blkptr_t mbp;
	int err;

	if (object == 0 || object >= DN_MAX_OBJECT ||
	    BP_GET_TYPE(rootbp) != DMU_OT_OBJSET)
		return (SET_ERROR(EINVAL));
	SET_BOOKMARK(&zb, dsobj, ZB_ROOT_OBJECT, ZB_ROOT_LEVEL,
	    ZB_ROOT_BLKID);
	if ((err = dch_read(spa, rootbp, &zb, &ab)) != 0)
		return (err);
	if (arc_buf_size(ab) < sizeof (dnode_phys_t)) {
		arc_buf_destroy(ab, &ab);
		return (SET_ERROR(EINVAL));
	}
	/* the meta-dnode opens the objset */
	memcpy(dnp, ab->b_data, sizeof (dnode_phys_t));
	arc_buf_destroy(ab, &ab);
	mblksz = (uint64_t)dnp->dn_datablkszsec << SPA_MINBLOCKSHIFT;
	if (mblksz < DNODE_MIN_SIZE)
		return (SET_ERROR(EINVAL));
	mblkid = (object << DNODE_SHIFT) / mblksz;
	err = dch_l0(spa, dsobj, DMU_META_DNODE_OBJECT, dnp,
	    mblkid, &mbp);
	if (err != 0)
		return (err);
	if (BP_GET_TYPE(&mbp) != DMU_OT_DNODE)
		return (SET_ERROR(EINVAL));
	SET_BOOKMARK(&zb, dsobj, DMU_META_DNODE_OBJECT, 0,
	    mblkid);
	if ((err = dch_read(spa, &mbp, &zb, &ab)) != 0)
		return (err);
	off = (object << DNODE_SHIFT) % mblksz;
	err = dch_dnode_slot(ab->b_data,
	    arc_buf_size(ab) >> DNODE_SHIFT, off >> DNODE_SHIFT, dnp);
	arc_buf_destroy(ab, &ab);
	if (err != 0)
		return (err);
	if (dnp->dn_type != DMU_OT_PLAIN_FILE_CONTENTS &&
	    dnp->dn_type != DMU_OT_ZVOL)
		return (SET_ERROR(ENOENT));
	if ((err = dch_l0(spa, dsobj, object, dnp, blkid,
	    bp)) != 0)
		return (err);
	if (BP_GET_TYPE(bp) != dnp->dn_type)
		return (SET_ERROR(EINVAL));
	return (0);
}

/*
 * Step two.  ENOENT means the block is missing: a hole on the way
 * down, a free dnode slot, an object that is not file or volume
 * data, or an offset past the object's end.  ENOENT also means the
 * place is gone or has changed since step one.  EBUSY means the
 * place is a head whose root the syncing txg wrote.  Any other error
 * is a read error, a tree that does not parse or a protected block,
 * and is logged.
 */
static int
dch_step2(dsl_pool_t *dp, const dch_s1_t *s1, uint64_t object,
    uint64_t blkid, blkptr_t *bp, dnode_phys_t *dnp)
{
	dsl_dataset_t *ds;
	blkptr_t rbp;
	int err;

	dsl_pool_config_enter(dp, FTAG);
	err = dch_place_hold(dp, s1, FTAG, &ds);
	if (err == 0) {
		rrw_enter(&ds->ds_bp_rwlock, RW_READER, FTAG);
		rbp = dsl_dataset_phys(ds)->ds_bp;
		if (s1->s1_ishead && BP_GET_PHYSICAL_BIRTH(&rbp) >
		    spa_last_synced_txg(dp->dp_spa))
			err = SET_ERROR(EBUSY);
		else
			err = dch_step2_read(dp->dp_spa, s1->s1_obj,
			    &rbp, object, blkid, bp, dnp);
		rrw_exit(&ds->ds_bp_rwlock, FTAG);
		dsl_dataset_rele(ds, FTAG);
	}
	dsl_pool_config_exit(dp, FTAG);
	if (err != 0 && err != ENOENT && err != EBUSY) {
		zfs_dbgmsg("clonedup: reader of snapshot %llu fails "
		    "at object %llu, error %d",
		    (u_longlong_t)s1->s1_obj, (u_longlong_t)object,
		    err);
	}
	return (err);
}

/*
 * Whether bp can be a source: eligible and not on a removed vdev.
 * *movingp says that it failed only as its vdev is being removed and
 * is not indirect yet.
 */
static boolean_t
dch_source_ok(spa_t *spa, const blkptr_t *bp, const dnode_phys_t *dnp,
    uint64_t dsobj, uint64_t object, uint64_t blkid,
    boolean_t *movingp)
{
	zbookmark_phys_t zb;
	uint8_t flags = 0;
	boolean_t ok;

	SET_BOOKMARK(&zb, dsobj, object, 0, blkid);
	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	ok = dsl_clonedup_bp_eligible(spa, bp, dnp, &zb, &flags);
	*movingp = ok && (flags & DCE_F_REMOVED) &&
	    vdev_lookup_top(spa, DVA_GET_VDEV(&bp->blk_dva[0]))->
	    vdev_ops != &vdev_indirect_ops;
	ok = ok && !(flags & DCE_F_REMOVED);
	spa_config_exit(spa, SCL_VDEV, FTAG);
	return (ok);
}

static boolean_t
dch_same_content(const blkptr_t *a, const blkptr_t *b)
{
	return (ZIO_CHECKSUM_EQUAL(a->blk_cksum, b->blk_cksum) &&
	    dsl_clonedup_bp_prop(a) == dsl_clonedup_bp_prop(b));
}

static boolean_t
dch_scope_all(spa_t *spa)
{
	uint64_t p = spa->spa_clonedup_table;

	if (p == ZPOOL_CLONEDUP_TABLE_OFF)
		return (B_FALSE);
	return (((p - ZPOOL_CLONEDUP_TABLE_ON) &
	    ZPOOL_CLONEDUP_TABLE_ALL) != 0);
}

static boolean_t
dch_table_on(spa_t *spa)
{
	return (spa->spa_clonedup_table != ZPOOL_CLONEDUP_TABLE_OFF &&
	    spa_feature_is_enabled(spa, SPA_FEATURE_CLONEDUP));
}

/*
 * What sends and receives may still take: what their share of the
 * cap leaves, and never more than the cap leaves.
 */
static uint64_t
dch_mem_left(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_mem_left(dcl));
}

/*
 * Send.
 *
 * With S shared entries, T = 32S bytes, L blocks a point lookup reads
 * and C candidate blocks, the first tier that applies wins:
 * 1. share another send's in-core copy of the current generation;
 * 2. point lookups, when C * L * 16 KiB < T, or two copies exist;
 * 3. read the shared sub-table into a copy, when T fits what the
 *    share of sends and receives leaves, so a run keeps the rest;
 * 4. a filter of the keys outside the sending lineage, when S * 10
 *    bits fit that, then point lookups for the keys it passes;
 * 5. no hints.
 */
struct dsl_clonedup_send {
	dsl_clonedup_t	*cs_dcl;
	dsl_pool_t	*cs_dp;
	int		cs_tier;
	dsl_clonedup_tview_t *cs_v;
	dsl_clonedup_tlk_t *cs_lk;
	uint64_t	cs_nlook;
	dsl_clonedup_tcopy_t *cs_copy;
	uint8_t		*cs_filter;
	uint64_t	cs_fbits;
	uint64_t	cs_epoch;
	uint64_t	cs_dict;	/* for the copy's tiers */
	uint64_t	cs_nlin;
	dsl_clonedup_trs_t cs_rs;
	uint64_t	cs_lin;		/* the sending lineage */
	uint64_t	cs_head;	/* its head dataset */
	uint64_t	cs_txg;		/* the snapshot sent */
	avl_tree_t	cs_chains;
	avl_tree_t	cs_s1;
	uint64_t	cs_hints;
	uint64_t	cs_skips;
};

static uint64_t
dch_fpos(uint64_t key, int i, uint64_t bits)
{
	return (cityhash2(key, i) % bits);
}

static void
dch_filter_build(dsl_clonedup_send_t *cs)
{
	dsl_clonedup_titer_t *it;
	dsl_clonedup_tent_t e;

	it = dsl_clonedup_titer_open(cs->cs_dcl, &cs->cs_rs, cs->cs_v,
	    DCT_SHARED, 0, 0);
	while (dsl_clonedup_titer_next(it, &e)) {
		if (DCT_LINEAGE(&e) == cs->cs_lin ||
		    !(e.dte_w[2] & DCT_W2_SNAPHELD) ||
		    (e.dte_w[2] & DCT_W2_REHOME))
			continue;
		for (int i = 0; i < DCH_FHASH; i++) {
			uint64_t b = dch_fpos(DCT_KEY(&e), i,
			    cs->cs_fbits);

			cs->cs_filter[b >> 3] |= 1 << (b & 7);
		}
	}
	dsl_clonedup_titer_close(it);
}

static boolean_t
dch_filter_has(const dsl_clonedup_send_t *cs, uint64_t key)
{
	for (int i = 0; i < DCH_FHASH; i++) {
		uint64_t b = dch_fpos(key, i, cs->cs_fbits);

		if (!(cs->cs_filter[b >> 3] & (1 << (b & 7))))
			return (B_FALSE);
	}
	return (B_TRUE);
}

/* The bytes a send moves, from the space it covers. */
static uint64_t
dch_send_bytes(dsl_pool_t *dp, dsl_dataset_t *ds, uint64_t fromobj)
{
	dsl_dataset_t *fds;
	uint64_t used;
	uint64_t comp;
	uint64_t uncomp;
	uint64_t n = dsl_dataset_phys(ds)->ds_uncompressed_bytes;

	if (fromobj != 0 && dsl_dataset_hold_obj(dp, fromobj, FTAG,
	    &fds) == 0) {
		if (dsl_dataset_space_written(fds, ds, &used, &comp,
		    &uncomp) == 0)
			n = uncomp;
		dsl_dataset_rele(fds, FTAG);
	}
	return (n);
}

dsl_clonedup_send_t *
dsl_clonedup_send_start(dsl_pool_t *dp, dsl_dataset_t *ds,
    uint64_t fromobj)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	spa_t *spa = dp->dp_spa;
	dsl_clonedup_send_t *cs;
	dsl_dataset_t *hds;
	dmu_object_info_t doi;
	objset_t *os;
	uint64_t head;
	uint64_t hguid = 0;
	uint64_t blksz = SPA_OLD_MAXBLOCKSIZE;
	uint64_t bytes;
	uint64_t s;
	uint64_t t;
	uint64_t l;
	uint64_t c;
	uint64_t m;

	if (dcl == NULL || dcl->dcl_tbl == NULL || !dch_table_on(spa))
		return (NULL);
	cs = kmem_zalloc(sizeof (*cs), KM_SLEEP);
	cs->cs_dcl = dcl;
	cs->cs_dp = dp;
	cs->cs_rs.trs_ext = B_TRUE;
	cs->cs_lin = UINT64_MAX;
	dch_chains_init(&cs->cs_chains);
	dch_s1s_init(&cs->cs_s1);
	if (dsl_clonedup_tview_open(dcl, &cs->cs_v) != 0) {
		dsl_clonedup_send_end(cs);
		return (NULL);
	}

	dsl_pool_config_enter(dp, FTAG);
	cs->cs_txg = dsl_dataset_phys(ds)->ds_creation_txg;
	head = dsl_dir_phys(ds->ds_dir)->dd_head_dataset_obj;
	cs->cs_head = head;
	if (head != 0 && dsl_dataset_hold_obj(dp, head, FTAG,
	    &hds) == 0) {
		hguid = dsl_dataset_phys(hds)->ds_guid;
		dsl_dataset_rele(hds, FTAG);
	}
	/* a volume's block size is its data object's */
	if (dmu_objset_from_ds(ds, &os) == 0 &&
	    dmu_objset_type(os) == DMU_OST_ZVOL) {
		if (dmu_object_info(os, 1, &doi) == 0)
			blksz = doi.doi_data_block_size;
	} else {
		(void) dsl_prop_get_int_ds(ds,
		    zfs_prop_to_name(ZFS_PROP_RECORDSIZE), &blksz);
	}
	bytes = dch_send_bytes(dp, ds, fromobj);
	dsl_pool_config_exit(dp, FTAG);
	if (hguid != 0)
		(void) dsl_clonedup_tview_find_lineage(cs->cs_v, head,
		    hguid, &cs->cs_lin);

	s = dsl_clonedup_tview_entries(cs->cs_v, DCT_SHARED);
	t = s * sizeof (dsl_clonedup_tent_t);
	l = dsl_clonedup_tview_levels(cs->cs_v, DCT_SHARED);
	c = MAX(1, bytes / MAX(blksz, SPA_MINBLOCKSIZE));
	m = dch_mem_left(dcl);
	cs->cs_epoch = dsl_clonedup_tview_epoch(cs->cs_v);

	if ((cs->cs_copy = dsl_clonedup_tcopy_hold(dcl)) != NULL) {
		cs->cs_tier = 1;
	} else if (c * l * DCT_BLKSZ < t) {
		cs->cs_tier = 2;
	} else if (t <= m && dsl_clonedup_tcopy_count(dcl) >= 2) {
		cs->cs_tier = 2;
	} else if (t <= m &&
	    (cs->cs_copy = dsl_clonedup_tcopy_load(dcl,
	    &cs->cs_rs, m)) != NULL) {
		cs->cs_tier = 3;
		DCL_BUMP(dcl, DCK_TABLE_COPIES, 1);
	} else if (t <= m && dsl_clonedup_tcopy_count(dcl) >= 2) {
		cs->cs_tier = 2;
	} else if (howmany(s * DCH_FBITS, 8) <= m && s > 0) {
		cs->cs_tier = 4;
		cs->cs_fbits = MAX(64, s * DCH_FBITS);
		cs->cs_filter = vmem_zalloc(howmany(cs->cs_fbits, 8),
		    KM_SLEEP);
		dsl_clonedup_table_mem(dcl, howmany(cs->cs_fbits, 8));
		dch_filter_build(cs);
	} else {
		cs->cs_tier = 5;
		DCL_BUMP(dcl, DCK_SEND_NO_TABLE, 1);
	}
	if (cs->cs_tier == 1 || cs->cs_tier == 3) {
		/* a copy pins nothing once loaded */
		cs->cs_dict = dsl_clonedup_tview_dict(cs->cs_v,
		    &cs->cs_nlin);
		dsl_clonedup_tview_close(cs->cs_v);
		cs->cs_v = NULL;
	} else if (cs->cs_tier != 5) {
		/* a lookup pins the view, see dch_send_find() */
		cs->cs_lk = dsl_clonedup_tlk_create(dcl, &cs->cs_rs);
		dsl_clonedup_tview_unpin(cs->cs_v);
	} else {
		dsl_clonedup_tview_close(cs->cs_v);
		cs->cs_v = NULL;
	}
	zfs_dbgmsg("clonedup: %s: send of %llu takes tier %d: S %llu "
	    "L %llu C %llu M %llu", spa_name(spa),
	    (u_longlong_t)ds->ds_object, cs->cs_tier, (u_longlong_t)s,
	    (u_longlong_t)l, (u_longlong_t)c, (u_longlong_t)m);
	return (cs);
}

void
dsl_clonedup_send_end(dsl_clonedup_send_t *cs)
{
	dsl_clonedup_t *dcl;

	if (cs == NULL)
		return;
	dcl = cs->cs_dcl;
	dsl_clonedup_tlk_destroy(cs->cs_lk);
	dsl_clonedup_tview_close(cs->cs_v);
	dsl_clonedup_tcopy_rele(dcl, cs->cs_copy);
	if (cs->cs_filter != NULL) {
		vmem_free(cs->cs_filter, howmany(cs->cs_fbits, 8));
		dsl_clonedup_table_mem(dcl,
		    -(int64_t)howmany(cs->cs_fbits, 8));
	}
	DCL_BUMP(dcl, DCK_TABLE_SEND_BYTES, cs->cs_rs.trs_bytes);
	DCL_BUMP(dcl, DCK_SEND_HINTS, cs->cs_hints);
	DCL_BUMP(dcl, DCK_SEND_HINT_SKIPS, cs->cs_skips);
	dch_chains_fini(&cs->cs_chains);
	dch_s1s_fini(&cs->cs_s1);
	kmem_free(cs, sizeof (*cs));
}

/* A dictionary record for a tier that keeps no view. */
static int
dch_send_lineage(dsl_clonedup_send_t *cs, uint64_t lin,
    dsl_clonedup_tlin_phys_t *ph)
{
	objset_t *mos = cs->cs_dp->dp_meta_objset;

	if (cs->cs_v != NULL)
		return (dsl_clonedup_tview_lineage(cs->cs_v, lin,
		    ph));
	/* a discard retires the dictionary, and moves the epoch */
	if (cs->cs_dict == 0 || lin >= cs->cs_nlin ||
	    cs->cs_epoch != cs->cs_dcl->dcl_tbl->dtb_epoch)
		return (SET_ERROR(ENOENT));
	return (dmu_read(mos, cs->cs_dict, lin * sizeof (*ph),
	    sizeof (*ph), ph, DMU_READ_PREFETCH));
}

static int
dch_send_find(dsl_clonedup_send_t *cs, uint64_t key, uint64_t p16,
    dsl_clonedup_tent_t *e)
{
	switch (cs->cs_tier) {
	case 1:
	case 3:
		DCL_BUMP(cs->cs_dcl, DCK_TABLE_LOOKUPS, 1);
		if (!dsl_clonedup_tcopy_find(cs->cs_copy, key, p16,
		    e))
			return (SET_ERROR(ENOENT));
		return (0);
	case 4:
		if (!dch_filter_has(cs, key))
			return (SET_ERROR(ENOENT));
		break;
	case 2:
		break;
	default:
		return (SET_ERROR(ENOENT));
	}
	/* a view an install has passed is read again */
	if (++cs->cs_nlook >= DCH_RELOOK ||
	    dsl_clonedup_tview_stale(cs->cs_v) ||
	    !dsl_clonedup_tview_repin(cs->cs_v)) {
		dsl_clonedup_tview_close(cs->cs_v);
		cs->cs_v = NULL;
		cs->cs_nlook = 0;
		if (dsl_clonedup_tview_open(cs->cs_dcl,
		    &cs->cs_v) != 0) {
			cs->cs_tier = 5;
			return (SET_ERROR(ENOENT));
		}
	}
	return (dsl_clonedup_tlk_find(cs->cs_lk, cs->cs_v, DCT_SHARED,
	    key, p16, e));
}

/*
 * A hint for a block of the send: the snapshot guid, object and
 * offset of a place that holds the very same block.
 */
boolean_t
dsl_clonedup_send_hint(dsl_clonedup_send_t *cs, const blkptr_t *bp,
    uint64_t object, uint64_t blkid, uint32_t blksz, uint64_t *guidp,
    uint64_t *objp, uint64_t *offp)
{
	dsl_clonedup_tent_t e;
	dsl_clonedup_tlin_phys_t ph;
	const dch_s1_t *s1;
	dch_chain_t *ch;
	dch_snap_t sn;
	dnode_phys_t dnp;
	blkptr_t sbp;
	uint64_t lin = 0;
	int err;

	if (cs == NULL || cs->cs_tier == 5 || BP_GET_DEDUP(bp) ||
	    BP_IS_PROTECTED(bp) || BP_IS_EMBEDDED(bp))
		return (B_FALSE);
	memset(&e, 0, sizeof (e));
	memset(&ph, 0, sizeof (ph));
	err = dch_send_find(cs, dsl_clonedup_bp_key(bp),
	    dsl_clonedup_tprop16(dsl_clonedup_bp_prop(bp)), &e);
	if (err == 0) {
		lin = DCT_LINEAGE(&e);
		if ((e.dte_w[2] & DCT_W2_REHOME) ||
		    !(e.dte_w[2] & DCT_W2_SNAPHELD) ||
		    (lin == cs->cs_lin && DCT_OBJECT(&e) == object &&
		    DCT_BLKID(&e) == blkid) ||
		    dch_send_lineage(cs, lin, &ph) != 0 ||
		    (ph.dlp_flags & DLP_F_DEAD))
			err = SET_ERROR(ESRCH);
	}
	/* the rest reads no table, so a stalled send pins none */
	dsl_clonedup_tview_unpin(cs->cs_v);
	if (err == ENOENT)
		return (B_FALSE);
	if (err != 0)
		goto skip;
	ch = dch_chain_get(&cs->cs_chains, ph.dlp_head, ph.dlp_guid);
	if (dch_chain_find(cs->cs_dp, ch, DCT_LBIRTH(&e), &sn) != 0)
		goto skip;
	/* the receiver has no snapshot of the sent one or later */
	if (lin == cs->cs_lin && sn.sn_txg >= cs->cs_txg)
		goto skip;
	s1 = dch_step1(cs->cs_dp, &cs->cs_s1, sn.sn_obj, sn.sn_guid);
	if (s1->s1_err != 0)
		goto skip;
	/*
	 * Nor any of the sent dataset's, which a clone's chain
	 * reaches through its origin.
	 */
	if (s1->s1_head == cs->cs_head && s1->s1_ctxg >= cs->cs_txg)
		goto skip;
	if (dch_step2(cs->cs_dp, s1, DCT_OBJECT(&e), DCT_BLKID(&e),
	    &sbp, &dnp) != 0)
		goto skip;
	if (!dch_same_content(&sbp, bp) ||
	    !DVA_EQUAL(&sbp.blk_dva[0], &bp->blk_dva[0]) ||
	    BP_GET_PHYSICAL_BIRTH(&sbp) !=
	    BP_GET_PHYSICAL_BIRTH(bp) ||
	    DCH_BLKSZ(&dnp) != blksz)
		goto skip;
	*guidp = sn.sn_guid;
	*objp = DCT_OBJECT(&e);
	*offp = DCT_BLKID(&e) * blksz;
	return (B_TRUE);
skip:
	cs->cs_skips++;
	return (B_FALSE);
}

/* Count a hint once the send has written it. */
void
dsl_clonedup_send_hint_sent(dsl_clonedup_send_t *cs)
{
	cs->cs_hints++;
}

/*
 * Receive.
 */
typedef struct dch_hint {
	uint64_t	h_object;
	uint64_t	h_blkid;
	uint64_t	h_guid;
	uint64_t	h_refobj;
	uint64_t	h_refblkid;
} dch_hint_t;

static int
dch_hint_compare(const void *a, const void *b)
{
	const dch_hint_t *x = a;
	const dch_hint_t *y = b;
	int c = TREE_CMP(x->h_object, y->h_object);

	return (c != 0 ? c : TREE_CMP(x->h_blkid, y->h_blkid));
}

typedef struct dch_gmap {
	uint64_t	gm_guid;
	uint64_t	gm_obj;
} dch_gmap_t;

static int
dch_gmap_compare(const void *a, const void *b)
{
	return (TREE_CMP(((const dch_gmap_t *)a)->gm_guid,
	    ((const dch_gmap_t *)b)->gm_guid));
}

/* One block a clone batch takes. */
typedef struct dch_pair {
	dsl_clonedup_entry_t *p_e;	/* its index entry */
	uint64_t	p_obj;
	uint64_t	p_blkid;
	uint64_t	p_blksz;
	blkptr_t	p_sbp;
	uint64_t	p_sobj;		/* the source snapshot */
	uint64_t	p_sguid;
	uint64_t	p_sctxg;
	boolean_t	p_hint;
	boolean_t	p_learn;	/* p_te goes in once cloned */
	dsl_clonedup_tent_t p_te;
	int		p_res;
	uint64_t	p_dasize;	/* at a block's first pair */
} dch_pair_t;

#define	DCH_OK		0
#define	DCH_REJECTED	1
#define	DCH_WAIT	2
#define	DCH_TODO	3	/* in no transaction yet */
#define	DCH_HELD	4	/* in the one being filled */

struct dsl_clonedup_rctx {
	dsl_clonedup_t	*rc_dcl;
	boolean_t	rc_match;	/* -K */
	boolean_t	rc_all;		/* scope all */
	zfs_btree_t	rc_hints;
	uint64_t	rc_hint_max;
	uint64_t	rc_hint_bytes;
	uint64_t	rc_hint_lost;
	uint64_t	rc_hint_bad;
	dsl_clonedup_tapp_t rc_app;
	uint64_t	rc_dsobj;	/* the receive's dataset */
	uint64_t	rc_fromobj;	/* its from-snapshot, or 0 */
	/* the target's chain by guid, then the pool's snapshots */
	dch_gmap_t	*rc_tmap;
	uint64_t	rc_ntmap;
	boolean_t	rc_tmap_built;
	dch_gmap_t	*rc_pmap;
	uint64_t	rc_npmap;
	uint64_t	rc_pmap_cap;	/* entries allocated */
	boolean_t	rc_pmap_built;
	uint64_t	rc_map_bytes;
	avl_tree_t	rc_chains;
	avl_tree_t	rc_s1;
	dsl_clonedup_trs_t rc_rs;
	/* the clone batches being filled */
	dch_pair_t	*rc_own;
	uint_t		rc_nown;
	dch_pair_t	*rc_far;
	uint_t		rc_nfar;
	objset_t	*rc_os;
	uint64_t	rc_txg;		/* the last batch's */
	dsl_clonedup_tent_t rc_learnt;	/* the last place learnt */
	uint64_t	rc_counts[DCK_NUM];
};

#define	RC_BUMP(rc, id, n)	((rc)->rc_counts[id] += (n))

dsl_clonedup_rctx_t *
dsl_clonedup_rctx_create(dsl_pool_t *dp, boolean_t match)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	dsl_clonedup_rctx_t *rc;

	if (dcl == NULL || dcl->dcl_tbl == NULL)
		return (NULL);
	rc = kmem_zalloc(sizeof (*rc), KM_SLEEP);
	rc->rc_dcl = dcl;
	rc->rc_match = match;
	rc->rc_rs.trs_ext = B_TRUE;
	zfs_btree_create(&rc->rc_hints, dch_hint_compare, NULL,
	    sizeof (dch_hint_t));
	rc->rc_hint_max = dsl_clonedup_mem_max(dcl) / 4;
	dsl_clonedup_tapp_init(&rc->rc_app,
	    dsl_clonedup_mem_max(dcl) / 4);
	dch_chains_init(&rc->rc_chains);
	dch_s1s_init(&rc->rc_s1);
	return (rc);
}

void
dsl_clonedup_rctx_destroy(dsl_pool_t *dp, dsl_clonedup_rctx_t *rc)
{
	dsl_clonedup_t *dcl;

	if (rc == NULL)
		return;
	dcl = dp->dp_clonedup;
	/* counts no pass took, so none is lost */
	if (rc->rc_hint_bad != 0)
		DCL_BUMP(dcl, DCK_RECV_HINT_BAD, rc->rc_hint_bad);
	if (rc->rc_hint_lost != 0)
		DCL_BUMP(dcl, DCK_RECV_HINT_LOST, rc->rc_hint_lost);
	zfs_btree_clear(&rc->rc_hints);
	zfs_btree_destroy(&rc->rc_hints);
	if (rc->rc_hint_bytes != 0)
		dsl_clonedup_table_mem(dcl,
		    -(int64_t)rc->rc_hint_bytes);
	dsl_clonedup_tapp_fini(dcl, &rc->rc_app);
	if (rc->rc_tmap != NULL)
		vmem_free(rc->rc_tmap,
		    rc->rc_ntmap * sizeof (dch_gmap_t));
	if (rc->rc_pmap != NULL)
		vmem_free(rc->rc_pmap,
		    rc->rc_pmap_cap * sizeof (dch_gmap_t));
	if (rc->rc_map_bytes != 0)
		dsl_clonedup_table_mem(dcl,
		    -(int64_t)rc->rc_map_bytes);
	dch_chains_fini(&rc->rc_chains);
	dch_s1s_fini(&rc->rc_s1);
	ASSERT0(rc->rc_nown);
	ASSERT0(rc->rc_nfar);
	if (rc->rc_own != NULL)
		vmem_free(rc->rc_own,
		    DCH_BATCH * sizeof (dch_pair_t));
	if (rc->rc_far != NULL)
		vmem_free(rc->rc_far,
		    DCH_BATCH * sizeof (dch_pair_t));
	kmem_free(rc, sizeof (*rc));
}

/* A hint from a DRR_WRITE record, kept under the cap. */
void
dsl_clonedup_rctx_hint(dsl_clonedup_rctx_t *rc, uint64_t object,
    uint64_t blkid, uint64_t refguid, uint64_t refobject,
    uint64_t refblkid)
{
	dch_hint_t h;
	zfs_btree_index_t where;

	if (rc == NULL)
		return;
	h.h_object = object;
	h.h_blkid = blkid;
	h.h_guid = refguid;
	h.h_refobj = refobject;
	h.h_refblkid = refblkid;
	if (zfs_btree_find(&rc->rc_hints, &h, &where) != NULL)
		return;
	if (rc->rc_hint_bytes + sizeof (h) > rc->rc_hint_max ||
	    dch_mem_left(rc->rc_dcl) < sizeof (h)) {
		rc->rc_hint_lost++;
		return;
	}
	zfs_btree_add_idx(&rc->rc_hints, &h, &where);
	rc->rc_hint_bytes += sizeof (h);
	dsl_clonedup_table_mem(rc->rc_dcl, sizeof (h));
}

void
dsl_clonedup_rctx_hint_bad(dsl_clonedup_rctx_t *rc)
{
	if (rc != NULL)
		rc->rc_hint_bad++;
}

/* The pass begins: what it receives into, and from. */
void
dsl_clonedup_rctx_start(dsl_clonedup_rctx_t *rc, dsl_dataset_t *ds,
    uint64_t fromobj)
{
	rc->rc_dsobj = ds->ds_object;
	rc->rc_fromobj = fromobj;
	rc->rc_all = dch_scope_all(ds->ds_dir->dd_pool->dp_spa);
	if (rc->rc_hint_bad != 0) {
		DCL_BUMP(rc->rc_dcl, DCK_RECV_HINT_BAD,
		    rc->rc_hint_bad);
		rc->rc_hint_bad = 0;
	}
}

/* Dataset objects of every snapshot on the pool. */
typedef struct dsl_clonedup_snaps {
	uint64_t	*cs_objs;
	uint64_t	cs_count;
	uint64_t	cs_max;
} dsl_clonedup_snaps_t;

static void
dsl_clonedup_snaps_add(dsl_clonedup_snaps_t *cs, uint64_t obj)
{
	uint64_t *objs;
	uint64_t max;

	if (cs->cs_count == cs->cs_max) {
		max = MAX(cs->cs_max * 2, 64);
		objs = vmem_alloc(max * sizeof (*objs), KM_SLEEP);
		if (cs->cs_count > 0) {
			memcpy(objs, cs->cs_objs,
			    cs->cs_count * sizeof (*objs));
			vmem_free(cs->cs_objs,
			    cs->cs_max * sizeof (*objs));
		}
		cs->cs_objs = objs;
		cs->cs_max = max;
	}
	cs->cs_objs[cs->cs_count++] = obj;
}

static void
dsl_clonedup_snaps_free(dsl_clonedup_snaps_t *cs)
{
	if (cs->cs_objs != NULL)
		vmem_free(cs->cs_objs,
		    cs->cs_max * sizeof (*cs->cs_objs));
	memset(cs, 0, sizeof (*cs));
}

/*
 * List the pool's snapshots one head at a time, from a stack of head
 * dataset objects.  The config lock is taken for one head and its
 * child directories at a time, so a sync task waits for one step at
 * most rather than for the whole namespace.  A head destroyed before
 * its turn is passed over.
 */
static int
dsl_clonedup_snaps_list(dsl_pool_t *dp, dsl_clonedup_snaps_t *cs)
{
	objset_t *mos = dp->dp_meta_objset;
	zap_attribute_t *za = zap_attribute_alloc();
	dsl_clonedup_snaps_t heads;
	zap_cursor_t zc;
	dsl_dataset_t *ds;
	dsl_dir_t *dd;
	uint64_t obj;
	int err = 0;

	memset(&heads, 0, sizeof (heads));
	dsl_pool_config_enter(dp, FTAG);
	dsl_clonedup_snaps_add(&heads,
	    dsl_dir_phys(dp->dp_root_dir)->dd_head_dataset_obj);
	dsl_pool_config_exit(dp, FTAG);
	while (heads.cs_count > 0) {
		if (issig()) {
			err = SET_ERROR(EINTR);
			break;
		}
		obj = heads.cs_objs[--heads.cs_count];
		dsl_pool_config_enter(dp, FTAG);
		err = dsl_dataset_hold_obj(dp, obj, FTAG, &ds);
		if (err == 0 && ds->ds_is_snapshot) {
			dsl_dataset_rele(ds, FTAG);
			err = SET_ERROR(ENOENT);
		}
		if (err != 0) {
			dsl_pool_config_exit(dp, FTAG);
			if (err != ENOENT && err != EINVAL)
				break;
			err = 0;
			continue;
		}
		for (zap_cursor_init(&zc, mos,
		    dsl_dataset_phys(ds)->ds_snapnames_zapobj);
		    zap_cursor_retrieve(&zc, za) == 0;
		    (void) zap_cursor_advance(&zc))
			dsl_clonedup_snaps_add(cs,
			    za->za_first_integer);
		zap_cursor_fini(&zc);
		for (zap_cursor_init(&zc, mos,
		    dsl_dir_phys(ds->ds_dir)->dd_child_dir_zapobj);
		    zap_cursor_retrieve(&zc, za) == 0;
		    (void) zap_cursor_advance(&zc)) {
			/* $MOS, $FREE and $ORIGIN */
			if (za->za_name[0] == '$')
				continue;
			if (dsl_dir_hold_obj(dp, za->za_first_integer,
			    NULL, FTAG, &dd) != 0)
				continue;
			obj = dsl_dir_phys(dd)->dd_head_dataset_obj;
			dsl_dir_rele(dd, FTAG);
			if (obj != 0)
				dsl_clonedup_snaps_add(&heads, obj);
		}
		zap_cursor_fini(&zc);
		dsl_dataset_rele(ds, FTAG);
		dsl_pool_config_exit(dp, FTAG);
	}
	dsl_clonedup_snaps_free(&heads);
	zap_attribute_free(za);
	return (err);
}

/* Sort a guid map of n entries, and count the cap it has. */
static void
dch_gmap_done(dsl_clonedup_rctx_t *rc, dch_gmap_t *m, uint64_t n,
    uint64_t cap)
{
	if (n > 1)
		qsort(m, n, sizeof (*m), dch_gmap_compare);
	rc->rc_map_bytes += cap * sizeof (*m);
	dsl_clonedup_table_mem(rc->rc_dcl, cap * sizeof (*m));
}

/* The guids of the target's chain, origins included. */
static void
dch_tmap_build(dsl_pool_t *dp, dsl_clonedup_rctx_t *rc)
{
	dch_chain_t *ch;

	rc->rc_tmap_built = B_TRUE;
	ch = dch_chain_get(&rc->rc_chains, rc->rc_dsobj, 0);
	while (!ch->ch_done && !issig())
		dch_chain_step(dp, ch);
	if (ch->ch_n == 0)
		return;
	rc->rc_tmap = vmem_alloc(ch->ch_n * sizeof (dch_gmap_t),
	    KM_SLEEP);
	for (uint64_t i = 0; i < ch->ch_n; i++) {
		rc->rc_tmap[i].gm_guid = ch->ch_snaps[i].sn_guid;
		rc->rc_tmap[i].gm_obj = ch->ch_snaps[i].sn_obj;
	}
	rc->rc_ntmap = ch->ch_n;
	dch_gmap_done(rc, rc->rc_tmap, rc->rc_ntmap, rc->rc_ntmap);
}

/*
 * The guids of every snapshot on the pool, built once per receive,
 * and only for a guid outside the target's chain.  DCH_STEP
 * snapshots go under one config lock hold.
 */
static void
dch_pmap_build(dsl_pool_t *dp, dsl_clonedup_rctx_t *rc)
{
	dsl_clonedup_snaps_t cs;
	uint64_t n = 0;

	rc->rc_pmap_built = B_TRUE;
	memset(&cs, 0, sizeof (cs));
	if (dsl_clonedup_snaps_list(dp, &cs) != 0 ||
	    cs.cs_count == 0) {
		dsl_clonedup_snaps_free(&cs);
		return;
	}
	rc->rc_pmap = vmem_alloc(cs.cs_count * sizeof (dch_gmap_t),
	    KM_SLEEP);
	rc->rc_pmap_cap = cs.cs_count;
	for (uint64_t i = 0; i < cs.cs_count; i += DCH_STEP) {
		uint64_t end = MIN(cs.cs_count, i + DCH_STEP);

		dsl_pool_config_enter(dp, FTAG);
		for (uint64_t j = i; j < end; j++) {
			dsl_dataset_t *ds;

			if (dsl_dataset_hold_obj(dp, cs.cs_objs[j],
			    FTAG,
			    &ds) != 0)
				continue;
			if (ds->ds_is_snapshot) {
				rc->rc_pmap[n].gm_guid =
				    dsl_dataset_phys(ds)->ds_guid;
				rc->rc_pmap[n].gm_obj = ds->ds_object;
				n++;
			}
			dsl_dataset_rele(ds, FTAG);
		}
		dsl_pool_config_exit(dp, FTAG);
	}
	/* a snapshot destroyed since the list leaves n short of it */
	dsl_clonedup_snaps_free(&cs);
	dch_gmap_done(rc, rc->rc_pmap, n, rc->rc_pmap_cap);
	rc->rc_npmap = n;
}

static boolean_t
dch_gmap_find(const dch_gmap_t *m, uint64_t n, uint64_t guid,
    uint64_t *objp)
{
	uint64_t lo = 0;
	uint64_t hi = n;

	while (lo < hi) {
		uint64_t mid = lo + (hi - lo) / 2;

		if (m[mid].gm_guid < guid)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < n && m[lo].gm_guid == guid) {
		*objp = m[lo].gm_obj;
		return (B_TRUE);
	}
	return (B_FALSE);
}

/* The snapshot a hint's guid names. */
static boolean_t
dch_guid_find(dsl_pool_t *dp, dsl_clonedup_rctx_t *rc, uint64_t guid,
    uint64_t *objp)
{
	if (!rc->rc_tmap_built)
		dch_tmap_build(dp, rc);
	if (dch_gmap_find(rc->rc_tmap, rc->rc_ntmap, guid, objp))
		return (B_TRUE);
	if (!rc->rc_pmap_built)
		dch_pmap_build(dp, rc);
	return (dch_gmap_find(rc->rc_pmap, rc->rc_npmap, guid, objp));
}

/* The receive's own copy of a block, as an entry for head 0. */
static boolean_t
dch_own_entry(const dsl_clonedup_entry_t *e, dsl_clonedup_tent_t *t)
{
	int64_t lb = (int64_t)e->dce_birth + e->dce_lboff;

	if (e->dce_lboff == DCE_LBOFF_NONE || lb <= 0 ||
	    (uint64_t)lb > DCT_LBIRTH_MAX ||
	    e->dce_object > DCT_OBJ_MAX ||
	    e->dce_blkid > DCT_BLKID_MAX ||
	    (e->dce_flags & DCE_F_REMOVED))
		return (B_FALSE);
	t->dte_w[0] = e->dce_key;
	t->dte_w[1] = e->dce_object |
	    (dsl_clonedup_tprop16(e->dce_prop) << DCT_OBJ_BITS);
	/* the receive's snapshot holds it once it ends */
	t->dte_w[2] = e->dce_blkid | DCT_W2_SNAPHELD;
	t->dte_w[3] = (uint64_t)lb;
	return (B_TRUE);
}

static void
dch_tomb(dsl_clonedup_rctx_t *rc, int sub,
    const dsl_clonedup_tent_t *e)
{
	dsl_clonedup_tent_t t = *e;

	t.dte_w[1] &= ~DCT_OBJ_MAX;
	t.dte_w[2] = DCT_W2_TOMB;
	t.dte_w[3] = 0;
	dsl_clonedup_tapp_add(rc->rc_dcl, &rc->rc_app, sub, &t);
}

/*
 * B2's test of one source, under the config lock: the snapshot step
 * one read, by guid and creation txg.
 */
static boolean_t
dch_still(dsl_pool_t *dp, const dch_pair_t *pr)
{
	dsl_dataset_t *ds;
	boolean_t ok;

	if (dsl_dataset_hold_obj(dp, pr->p_sobj, FTAG, &ds) != 0)
		return (B_FALSE);
	ok = ds->ds_is_snapshot &&
	    dsl_dataset_phys(ds)->ds_guid == pr->p_sguid &&
	    dsl_dataset_phys(ds)->ds_creation_txg == pr->p_sctxg;
	dsl_dataset_rele(ds, FTAG);
	return (ok);
}

/*
 * Hold in tx the pairs that no transaction holds yet, while the
 * memory the holds count stays within max.  The first hold always
 * goes in.  As in dsl_clonedup_batch_hold(), the pairs that share an
 * object, a block size and a level-1 block get one hold, from the
 * lowest pair's block to the highest's, and the hold gives back
 * the sync reserve of its blocks that get no clone.  It rejects
 * the pairs of an object whose dnode is gone.  Returns the number
 * of holds.
 */
static uint_t
dch_batch_hold(objset_t *os, dch_pair_t *p, uint_t n, uint64_t max,
    dmu_tx_t *tx)
{
	uint64_t mem = 0;
	uint_t nh = 0;

	for (uint_t i = 0; i < n; i++) {
		uint64_t lo = p[i].p_blkid;
		uint64_t hi = lo;
		uint64_t cnt = 0;
		uint64_t m;
		dnode_t *dn;
		int shift;

		if (p[i].p_res != DCH_TODO)
			continue;
		if (dnode_hold(os, p[i].p_obj, FTAG, &dn) != 0) {
			for (uint_t j = i; j < n; j++) {
				if (p[j].p_res == DCH_TODO &&
				    p[j].p_obj == p[i].p_obj)
					p[j].p_res = DCH_REJECTED;
			}
			continue;
		}
		shift = dn->dn_indblkshift - SPA_BLKPTRSHIFT;
		for (uint_t j = i; j < n; j++) {
			if (p[j].p_res != DCH_TODO ||
			    p[j].p_obj != p[i].p_obj ||
			    p[j].p_blksz != p[i].p_blksz ||
			    (p[j].p_blkid >> shift) !=
			    (p[i].p_blkid >> shift))
				continue;
			lo = MIN(lo, p[j].p_blkid);
			hi = MAX(hi, p[j].p_blkid);
		}
		m = dsl_clonedup_hold_mem(shift, lo, hi);
		if (nh > 0 && mem + m > max) {
			dnode_rele(dn, FTAG);
			break;
		}
		for (uint_t j = i; j < n; j++) {
			if (p[j].p_res != DCH_TODO ||
			    p[j].p_obj != p[i].p_obj ||
			    p[j].p_blksz != p[i].p_blksz ||
			    (p[j].p_blkid >> shift) !=
			    (p[i].p_blkid >> shift))
				continue;
			p[j].p_res = DCH_HELD;
			cnt++;
		}
		dmu_tx_hold_clone_by_dnode(tx, dn, lo * p[i].p_blksz,
		    (hi - lo + 1) * p[i].p_blksz, p[i].p_blksz);
		if (tx->tx_err == 0) {
			tx->tx_sync_reserve -= (hi - lo + 1 - cnt) *
			    brt_sync_dirty_est(dmu_objset_spa(os));
		}
		dnode_rele(dn, FTAG);
		mem += m;
		nh++;
	}
	return (nh);
}

/* Give the pairs that are held or not yet held result res. */
static void
dch_batch_end(dch_pair_t *p, uint_t n, int res)
{
	for (uint_t i = 0; i < n; i++) {
		if (p[i].p_res == DCH_HELD || p[i].p_res == DCH_TODO)
			p[i].p_res = res;
	}
}

/*
 * Steps B1 to B3 for the pairs one transaction holds.  Returns
 * B_FALSE once no pair is left to hold, or when the batch has to
 * stop.
 */
static boolean_t
dch_batch_tx(dsl_clonedup_rctx_t *rc, dch_pair_t *p, uint_t n,
    uint64_t max, boolean_t foreign)
{
	dsl_clonedup_t *dcl = rc->rc_dcl;
	objset_t *os = rc->rc_os;
	dsl_pool_t *dp = dmu_objset_pool(os);
	spa_t *spa = dp->dp_spa;
	dmu_tx_t *tx;
	uint64_t txg;
	int err;

	tx = dmu_tx_create(os);
	if (dch_batch_hold(os, p, n, max, tx) == 0) {
		dmu_tx_abort(tx);
		return (B_FALSE);
	}
	if ((err = dmu_tx_assign(tx, DMU_TX_WAIT)) != 0) {
		dmu_tx_abort(tx);
		dch_batch_end(p, n, DCH_REJECTED);
		return (B_FALSE);
	}
	txg = dmu_tx_get_txg(tx);

	/* B1: T - 1 syncs while T stays held */
	if (foreign && spa_last_synced_txg(spa) < txg - 1) {
		DCL_BUMP(dcl, DCK_RECV_WAITS, 1);
		zfs_dbgmsg("clonedup: clone batch in txg %llu waits "
		    "for txg %llu, synced %llu", (u_longlong_t)txg,
		    (u_longlong_t)(txg - 1),
		    (u_longlong_t)spa_last_synced_txg(spa));
		err = txg_wait_synced_flags(dp, txg - 1,
		    TXG_WAIT_SIGNAL | TXG_WAIT_SUSPEND);
		if (err != 0) {
			dmu_tx_commit(tx);
			dch_batch_end(p, n, DCH_WAIT);
			return (B_FALSE);
		}
	}

	/* B2: each source is still the snapshot step one read */
	if (foreign) {
		uint64_t last = 0;
		boolean_t ok = B_FALSE;

		dsl_pool_config_enter(dp, FTAG);
		for (uint_t i = 0; i < n; i++) {
			if (p[i].p_res != DCH_HELD)
				continue;
			if (p[i].p_sobj != last) {
				last = p[i].p_sobj;
				ok = dch_still(dp, &p[i]);
			}
			if (!ok)
				p[i].p_res = DCH_REJECTED;
		}
		dsl_pool_config_exit(dp, FTAG);
	}

	/* B3 */
	for (uint_t i = 0; i < n; i++) {
		dmu_buf_t *db;

		if (p[i].p_res != DCH_HELD)
			continue;
		p[i].p_res = DCH_REJECTED;
		/* as zfs_clonedup_dst_finish() does */
		if (dsl_clonedup_bp_removing(spa, &p[i].p_sbp) ||
		    dmu_buf_hold_noread(os, p[i].p_obj, p[i].p_blkid *
		    p[i].p_blksz, FTAG, &db) != 0)
			continue;
		if (dmu_brt_clone(os, p[i].p_obj, p[i].p_blkid *
		    p[i].p_blksz, p[i].p_blksz, tx, &p[i].p_sbp,
		    1) == 0)
			p[i].p_res = DCH_OK;
		dmu_buf_rele(db, FTAG);
	}
	rc->rc_txg = MAX(rc->rc_txg, txg);
	dmu_tx_commit(tx);
	return (B_TRUE);
}

/*
 * Run one clone batch.  dmu_tx_assign() never assigns a transaction
 * that counts more memory than the ARC maximum, which zfs_arc_max
 * cannot set below DMU_MAX_ACCESS.  So a transaction takes holds as a
 * run's transaction does, see dsl_clonedup_batch_max().
 */
static void
dch_batch(dsl_clonedup_rctx_t *rc, dch_pair_t *p, uint_t n,
    boolean_t foreign)
{
	uint64_t max;

	if (n == 0)
		return;
	if (zfs_clonedup_recv_assign_delay_ms != 0) {
		zfs_dbgmsg("clonedup: clone batch of %u waits before "
		    "its txg", n);
		dch_sleep(&zfs_clonedup_recv_assign_delay_ms);
	}
	max = dsl_clonedup_batch_max(rc->rc_dcl) * (DNODE_MIN_SIZE +
	    (1ULL << DN_MAX_INDBLKSHIFT) + sizeof (brt_entry_t));
	for (uint_t i = 0; i < n; i++)
		p[i].p_res = DCH_TODO;
	while (dch_batch_tx(rc, p, n, max, foreign))
		continue;
}

static boolean_t
dch_same_ent(const dsl_clonedup_tent_t *a,
    const dsl_clonedup_tent_t *b)
{
	return (memcmp(a, b, sizeof (*a)) == 0);
}

static void
dch_learn(dsl_clonedup_rctx_t *rc, const dsl_clonedup_tent_t *e)
{
	dsl_clonedup_tapp_add(rc->rc_dcl, &rc->rc_app, DCT_SHARED, e);
	rc->rc_learnt = *e;
}

/* Count a batch's results and drop what it cloned from the index. */
static void
dch_batch_done(dsl_clonedup_rctx_t *rc, dch_pair_t *p, uint_t n)
{
	dsl_clonedup_t *dcl = rc->rc_dcl;
	uint64_t saved = 0;
	uint64_t cloned = 0;

	for (uint_t i = 0; i < n; i++) {
		switch (p[i].p_res) {
		case DCH_OK:
			RC_BUMP(rc, p[i].p_hint ?
			    DCK_RECV_HINT_CLONES :
			    DCK_RECV_TABLE_CLONES, 1);
			saved += p[i].p_dasize;
			cloned++;
			/* a hint's place, once a clone proved it */
			if (p[i].p_learn && !dch_same_ent(&p[i].p_te,
			    &rc->rc_learnt))
				dch_learn(rc, &p[i].p_te);
			break;
		case DCH_WAIT:
			RC_BUMP(rc, DCK_RECV_MISS_WAIT, 1);
			break;
		default:
			RC_BUMP(rc, DCK_RECV_MISS_REJECTED, 1);
			break;
		}
	}
	mutex_enter(&dcl->dcl_lock);
	for (uint_t i = 0; i < n; i++) {
		if (p[i].p_res == DCH_OK)
			dsl_clonedup_index_drop(dcl, p[i].p_e);
	}
	dcl->dcl_phys.dclp_applied += cloned;
	dcl->dcl_phys.dclp_bytes_saved += saved;
	mutex_exit(&dcl->dcl_lock);
}

static void
dch_flush(dsl_clonedup_rctx_t *rc)
{
	dch_batch(rc, rc->rc_own, rc->rc_nown, B_FALSE);
	dch_batch_done(rc, rc->rc_own, rc->rc_nown);
	rc->rc_nown = 0;
	dch_batch(rc, rc->rc_far, rc->rc_nfar, B_TRUE);
	dch_batch_done(rc, rc->rc_far, rc->rc_nfar);
	rc->rc_nfar = 0;
}

static void
dch_queue(dsl_clonedup_rctx_t *rc, const dch_pair_t *p, boolean_t own)
{
	dch_pair_t **list = own ? &rc->rc_own : &rc->rc_far;
	uint_t *np = own ? &rc->rc_nown : &rc->rc_nfar;

	if (*list == NULL)
		*list = vmem_alloc(DCH_BATCH * sizeof (dch_pair_t),
		    KM_SLEEP);
	(*list)[(*np)++] = *p;
	if (*np == DCH_BATCH)
		dch_flush(rc);
}

/*
 * Whether the source and the received block hold equal data, by
 * reading both.  The source read is speculative, and its buffer is
 * kept in *sabp for the group's other blocks.
 */
static boolean_t
dch_data_equal(dsl_pool_t *dp, const blkptr_t *sbp,
    const blkptr_t *dbp, const dch_s1_t *s1, uint64_t sobj,
    uint64_t sblkid, uint64_t dsobj, uint64_t obj, uint64_t blkid,
    arc_buf_t **sabp)
{
	arc_flags_t af = ARC_FLAG_WAIT;
	zbookmark_phys_t zb;
	arc_buf_t *dab = NULL;
	boolean_t eq;

	if (*sabp == NULL) {
		dsl_dataset_t *ds;
		int err;

		ASSERT(!s1->s1_ishead);
		SET_BOOKMARK(&zb, s1->s1_obj, sobj, 0, sblkid);
		dsl_pool_config_enter(dp, FTAG);
		err = dch_place_hold(dp, s1, FTAG, &ds);
		if (err == 0) {
			err = arc_read(NULL, dp->dp_spa, sbp,
			    arc_getbuf_func, sabp,
			    ZIO_PRIORITY_ASYNC_READ,
			    ZIO_FLAG_CANFAIL | ZIO_FLAG_SPECULATIVE,
			    &af, &zb);
			dsl_dataset_rele(ds, FTAG);
		}
		dsl_pool_config_exit(dp, FTAG);
		if (err != 0 || *sabp == NULL)
			return (B_FALSE);
	}
	SET_BOOKMARK(&zb, dsobj, obj, 0, blkid);
	af = ARC_FLAG_WAIT;
	if (arc_read(NULL, dp->dp_spa, dbp, arc_getbuf_func, &dab,
	    ZIO_PRIORITY_ASYNC_READ, ZIO_FLAG_CANFAIL, &af,
	    &zb) != 0 ||
	    dab == NULL)
		return (B_FALSE);
	eq = arc_buf_size(dab) == arc_buf_size(*sabp) &&
	    memcmp(dab->b_data, (*sabp)->b_data,
	    arc_buf_size(dab)) == 0;
	arc_buf_destroy(dab, &dab);
	return (eq);
}

/*
 * A source for a group from a hint on one of its blocks.  ENOENT
 * means no block of the group has a hint.
 */
static int
dch_hint_source(dsl_clonedup_rctx_t *rc, dsl_clonedup_entry_t **mem,
    uint_t n, const dch_s1_t **s1p, blkptr_t *sbp, dnode_phys_t *dnp,
    dch_hint_t *hp)
{
	dsl_pool_t *dp = rc->rc_dcl->dcl_dp;
	int err = SET_ERROR(ENOENT);

	for (uint_t i = 0; i < n; i++) {
		dch_hint_t probe;
		dch_hint_t *h;
		uint64_t obj;

		probe.h_object = mem[i]->dce_object;
		probe.h_blkid = mem[i]->dce_blkid;
		h = zfs_btree_find(&rc->rc_hints, &probe, NULL);
		if (h == NULL)
			continue;
		*hp = *h;
		if (!dch_guid_find(dp, rc, h->h_guid, &obj)) {
			err = SET_ERROR(ESRCH);
			continue;
		}
		*s1p = dch_step1(dp, &rc->rc_s1, obj, h->h_guid);
		if ((*s1p)->s1_err != 0 || dch_step2(dp, *s1p,
		    h->h_refobj, h->h_refblkid, sbp, dnp) != 0) {
			err = SET_ERROR(EIO);
			continue;
		}
		return (0);
	}
	return (err);
}

/*
 * Steps one and two for entry e of lineage ph.  The place is the
 * oldest snapshot of the lineage's chain made at or after the
 * entry's logical birth.  With heads and no such snapshot it is the
 * head, and step two reads ds_bp again and retries once after any
 * error but ENOENT.
 * ENOENT means the place is gone, has another guid or lacks the
 * block, ENOTSUP that it refuses for good, EBUSY that it refuses
 * while busy, and any other error that a hold or a read failed.
 */
static int
dch_entry_bp(dsl_pool_t *dp, avl_tree_t *chains, avl_tree_t *s1s,
    const dsl_clonedup_tlin_phys_t *ph, const dsl_clonedup_tent_t *e,
    boolean_t heads, const dch_s1_t **s1p, blkptr_t *sbp,
    dnode_phys_t *dnp)
{
	dch_chain_t *ch;
	dch_snap_t sn;
	int err;

	ch = dch_chain_get(chains, ph->dlp_head, ph->dlp_guid);
	err = dch_chain_find(dp, ch, DCT_LBIRTH(e), &sn);
	if (err == ENOENT && heads && !ch->ch_dead) {
		for (int i = 0; i < 2; i++) {
			*s1p = dch_step1_head(dp, s1s, ph->dlp_head,
			    ph->dlp_guid, i > 0);
			if ((err = (*s1p)->s1_err) != 0)
				break;
			err = dch_step2(dp, *s1p,
			    DCT_OBJECT(e), DCT_BLKID(e), sbp, dnp);
			if (err == 0 || err == ENOENT)
				break;
		}
		return (err == ESRCH || (*s1p)->s1_err == EINVAL ?
		    SET_ERROR(ENOENT) : err);
	}
	if (err != 0)
		return (err);
	*s1p = dch_step1(dp, s1s, sn.sn_obj, sn.sn_guid);
	if ((err = (*s1p)->s1_err) != 0)
		return (err == ESRCH || err == EINVAL ?
		    SET_ERROR(ENOENT) : err);
	return (dch_step2(dp, *s1p, DCT_OBJECT(e),
	    DCT_BLKID(e), sbp, dnp));
}

/*
 * -K: a source for a group from the table.  The kstat id says why
 * there is none, and *deadp whether the entry should go.
 */
static int
dch_table_source(dsl_clonedup_rctx_t *rc,
    const dsl_clonedup_tent_t *e,
    const dch_s1_t **s1p, blkptr_t *sbp, dnode_phys_t *dnp,
    dsl_clonedup_tview_t *v, boolean_t *deadp)
{
	dsl_pool_t *dp = rc->rc_dcl->dcl_dp;
	dsl_clonedup_tlin_phys_t ph;
	int err;

	*deadp = B_FALSE;
	if (e->dte_w[2] & DCT_W2_REHOME)
		return (DCK_RECV_MISS_DEAD);
	if (!(e->dte_w[2] & DCT_W2_SNAPHELD))
		return (DCK_RECV_MISS_HEADONLY);
	/* a tombstone only for a place shown gone, not for EIO */
	err = dsl_clonedup_tview_lineage(v, DCT_LINEAGE(e), &ph);
	if (err != 0 || (ph.dlp_flags & DLP_F_DEAD)) {
		*deadp = err == 0 || err == ENOENT;
		return (DCK_RECV_MISS_DEAD);
	}
	if ((err = dch_entry_bp(dp, &rc->rc_chains, &rc->rc_s1, &ph,
	    e, B_FALSE, s1p, sbp, dnp)) != 0) {
		*deadp = err == ENOENT;
		return (DCK_RECV_MISS_DEAD);
	}
	return (DCK_NUM);
}

/*
 * A run's LOOKUP resolves entries with -K's steps, head places
 * allowed.  The chain cache and the step-one cache live for the
 * run's LOOKUP, and tr_bytes is what they hold.  dnode_phys_t is of
 * variable size, so tr_dnp goes last.
 */
struct dsl_clonedup_tres {
	dsl_pool_t	*tr_dp;
	avl_tree_t	tr_chains;
	avl_tree_t	tr_s1;
	uint64_t	tr_bytes;
	blkptr_t	tr_bp;
	dnode_phys_t	tr_dnp;
};

dsl_clonedup_tres_t *
dsl_clonedup_tres_create(dsl_pool_t *dp)
{
	dsl_clonedup_tres_t *tr = kmem_zalloc(sizeof (*tr), KM_SLEEP);

	tr->tr_dp = dp;
	dch_chains_init(&tr->tr_chains);
	dch_s1s_init(&tr->tr_s1);
	return (tr);
}

void
dsl_clonedup_tres_destroy(dsl_clonedup_tres_t *tr)
{
	dch_chains_fini(&tr->tr_chains);
	dch_s1s_fini(&tr->tr_s1);
	kmem_free(tr, sizeof (*tr));
}

/* The bytes the caches hold. */
uint64_t
dsl_clonedup_tres_bytes(const dsl_clonedup_tres_t *tr)
{
	return (tr->tr_bytes);
}

/*
 * From entry e of lineage ph to a source for the group of key
 * DCT_KEY(e) and prop, with cut the cut of e's lineage.  The entry
 * is stale when its lineage is dead, its place is gone or lacks the
 * block, or the block pointer there gives another key or prop, is
 * not eligible, or was born above cut.  It is stale too when the
 * place refuses for good: the dataset is encrypted or clonedup=off,
 * or the block is on an indirect vdev.  A refusal that passes, an
 * inconsistent or busy head or a vdev being removed, and a read
 * error give no answer.  A source is filled as the matching walk
 * fills one.
 */
int
dsl_clonedup_tres_find(dsl_clonedup_tres_t *tr,
    const dsl_clonedup_tlin_phys_t *ph, const dsl_clonedup_tent_t *e,
    uint64_t prop, uint64_t cut, dsl_clonedup_src_t *src)
{
	spa_t *spa = tr->tr_dp->dp_spa;
	const dch_s1_t *s1 = NULL;
	const blkptr_t *bp = &tr->tr_bp;
	const dnode_phys_t *dnp = &tr->tr_dnp;
	zbookmark_phys_t zb;
	uint64_t nchains = avl_numnodes(&tr->tr_chains);
	uint64_t ns1 = avl_numnodes(&tr->tr_s1);
	uint64_t snaps = 0;
	uint8_t flags = 0;
	dch_chain_t *ch;
	boolean_t ok;
	boolean_t gone = B_FALSE;
	int err;

	if (ph->dlp_flags & DLP_F_DEAD)
		return (DCH_RES_STALE);
	ch = dch_chain_get(&tr->tr_chains, ph->dlp_head,
	    ph->dlp_guid);
	snaps = ch->ch_cap;
	err = dch_entry_bp(tr->tr_dp, &tr->tr_chains, &tr->tr_s1, ph,
	    e, B_TRUE, &s1, &tr->tr_bp, &tr->tr_dnp);
	tr->tr_bytes += (avl_numnodes(&tr->tr_chains) - nchains) *
	    sizeof (dch_chain_t) + (ch->ch_cap - snaps) *
	    sizeof (dch_snap_t) + (avl_numnodes(&tr->tr_s1) - ns1) *
	    sizeof (dch_s1_t);
	if (err == ENOENT || err == ENOTSUP)
		return (DCH_RES_STALE);
	if (err != 0)
		return (DCH_RES_NONE);
	if (dsl_clonedup_bp_key(bp) != DCT_KEY(e) ||
	    dsl_clonedup_bp_prop(bp) != prop ||
	    BP_GET_PHYSICAL_BIRTH(bp) > cut)
		return (DCH_RES_STALE);
	SET_BOOKMARK(&zb, s1->s1_obj, DCT_OBJECT(e), 0, DCT_BLKID(e));
	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	ok = dsl_clonedup_bp_eligible(spa, bp, dnp, &zb, &flags);
	if (ok && (flags & DCE_F_REMOVED)) {
		gone = vdev_lookup_top(spa,
		    DVA_GET_VDEV(&bp->blk_dva[0]))->vdev_ops ==
		    &vdev_indirect_ops;
	}
	spa_config_exit(spa, SCL_VDEV, FTAG);
	if (!ok || gone)
		return (DCH_RES_STALE);
	if (flags & DCE_F_REMOVED)
		return (DCH_RES_NONE);
	if (!s1->s1_ishead)
		flags |= DCE_F_SNAPHELD;
	if (brt_maybe_exists(spa, bp))
		flags |= DCE_F_MAYBE_SHARED;
	if (dnp->dn_type == DMU_OT_ZVOL)
		flags |= DCE_F_ZVOL;
	memset(src, 0, sizeof (*src));
	src->dcs_dva = bp->blk_dva[0];
	src->dcs_birth = BP_GET_PHYSICAL_BIRTH(bp);
	src->dcs_objset = s1->s1_obj;
	src->dcs_object = DCT_OBJECT(e);
	src->dcs_blkid = DCT_BLKID(e);
	src->dcs_blkszsec = dnp->dn_datablkszsec;
	src->dcs_dntype = dnp->dn_type;
	src->dcs_flags = flags;
	src->dcs_lboff = dsl_clonedup_bp_lboff(bp);
	return (DCH_RES_SOURCE);
}

/*
 * Whether a source a dups run's spill walk recorded still holds its
 * block.  The source has no guid, so its dataset is held by object
 * number.  A snapshot made at or before txg, the txg the spill walk
 * ended in, kept the block.  At a head, step two must find the same
 * DVA and birth at the source's object and blkid, and a head is
 * refused as LOOKUP refuses one.  DCH_RES_SOURCE when the source
 * holds, DCH_RES_NONE when the head is busy, and DCH_RES_STALE for
 * any other outcome.
 */
int
dsl_clonedup_tres_check(dsl_clonedup_tres_t *tr,
    const dsl_clonedup_src_t *src, uint64_t txg)
{
	dsl_pool_t *dp = tr->tr_dp;
	const dch_s1_t *s1;
	dsl_dataset_t *ds;
	uint64_t ns1 = avl_numnodes(&tr->tr_s1);
	uint64_t guid = 0;
	uint64_t ctxg = 0;
	boolean_t snap = B_FALSE;
	int err;

	dsl_pool_config_enter(dp, FTAG);
	err = dsl_dataset_hold_obj(dp, src->dcs_objset, FTAG, &ds);
	if (err == 0) {
		snap = ds->ds_is_snapshot;
		guid = dsl_dataset_phys(ds)->ds_guid;
		ctxg = dsl_dataset_phys(ds)->ds_creation_txg;
		dsl_dataset_rele(ds, FTAG);
	}
	dsl_pool_config_exit(dp, FTAG);
	if (err != 0)
		return (DCH_RES_STALE);
	if (snap)
		return (ctxg <= txg ? DCH_RES_SOURCE : DCH_RES_STALE);
	for (int i = 0; i < 2; i++) {
		s1 = dch_step1_head(dp, &tr->tr_s1, src->dcs_objset,
		    guid, i > 0);
		if ((err = s1->s1_err) != 0)
			break;
		err = dch_step2(dp, s1, src->dcs_object,
		    src->dcs_blkid, &tr->tr_bp, &tr->tr_dnp);
		if (err == 0 || err == ENOENT)
			break;
	}
	tr->tr_bytes += (avl_numnodes(&tr->tr_s1) - ns1) *
	    sizeof (dch_s1_t);
	if (err == EBUSY)
		return (DCH_RES_NONE);
	if (err != 0 ||
	    !DVA_EQUAL(&tr->tr_bp.blk_dva[0], &src->dcs_dva) ||
	    BP_GET_PHYSICAL_BIRTH(&tr->tr_bp) != src->dcs_birth)
		return (DCH_RES_STALE);
	return (DCH_RES_SOURCE);
}

/*
 * The -K lookups of one partition: point lookups, or a walk of the
 * partition's keys in both sub-tables beside the index.
 */
typedef struct dch_kq {
	dsl_clonedup_tview_t *kq_v;
	dsl_clonedup_tlk_t *kq_lk;
	dsl_clonedup_tcopy_t *kq_copy;
	boolean_t	kq_merge;
	dsl_clonedup_titer_t *kq_it[DCT_NSUB];
	boolean_t	kq_have[DCT_NSUB];
	boolean_t	kq_end[DCT_NSUB];
	dsl_clonedup_tent_t kq_head[DCT_NSUB];
	uint64_t	kq_nlook;
} dch_kq_t;

static int
dch_kq_find(dsl_clonedup_rctx_t *rc, dch_kq_t *kq, int s,
    uint64_t key, uint64_t p16, dsl_clonedup_tent_t *e)
{
	if (s == DCT_SHARED && kq->kq_copy != NULL) {
		DCL_BUMP(rc->rc_dcl, DCK_TABLE_LOOKUPS, 1);
		if (!dsl_clonedup_tcopy_find(kq->kq_copy, key, p16,
		    e))
			return (SET_ERROR(ENOENT));
		return (0);
	}
	if (!kq->kq_merge) {
		return (dsl_clonedup_tlk_find(kq->kq_lk, kq->kq_v, s,
		    key, p16, e));
	}
	for (;;) {
		const dsl_clonedup_tent_t *h = &kq->kq_head[s];

		if (!kq->kq_have[s]) {
			if (kq->kq_end[s])
				return (SET_ERROR(ENOENT));
			kq->kq_have[s] = dsl_clonedup_titer_next(
			    kq->kq_it[s], &kq->kq_head[s]);
			kq->kq_end[s] = !kq->kq_have[s];
			continue;
		}
		if (DCT_KEY(h) < key || (DCT_KEY(h) == key &&
		    DCT_PROP16(h) < p16)) {
			kq->kq_have[s] = B_FALSE;
			continue;
		}
		if (DCT_KEY(h) == key && DCT_PROP16(h) == p16) {
			*e = *h;
			return (0);
		}
		return (SET_ERROR(ENOENT));
	}
}

/* dnode_phys_t is of variable size, so gb_dnp goes last. */
typedef struct dch_gbuf {
	blkptr_t	gb_sbp;
	blkptr_t	gb_dbp;
	dch_pair_t	gb_pr;
	dnode_phys_t	gb_dnp;
} dch_gbuf_t;

/* One group of the index: its blocks share key and prop. */
static void
dch_group(dsl_clonedup_rctx_t *rc, dch_kq_t *kq, dch_gbuf_t *gb,
    dsl_clonedup_entry_t **mem, uint_t n)
{
	dsl_clonedup_t *dcl = rc->rc_dcl;
	dsl_pool_t *dp = dcl->dcl_dp;
	spa_t *spa = dp->dp_spa;
	uint64_t key = mem[0]->dce_key;
	uint64_t p16 = dsl_clonedup_tprop16(mem[0]->dce_prop);
	const dch_s1_t *s1 = NULL;
	dsl_clonedup_tent_t te;
	dsl_clonedup_tent_t lte;
	dsl_clonedup_tent_t own;
	boolean_t have = B_FALSE;
	boolean_t hinted = B_FALSE;
	boolean_t learn = B_FALSE;
	boolean_t found = B_FALSE;
	boolean_t dead = B_FALSE;
	boolean_t moving = B_FALSE;
	arc_buf_t *sab = NULL;
	dnode_phys_t *dnp = &gb->gb_dnp;
	dch_hint_t h;
	blkptr_t *sbp = &gb->gb_sbp;
	uint64_t sobj = 0;
	uint64_t sblkid = 0;
	int miss = DCK_NUM;
	int tsub = DCT_SHARED;
	dva_t prev_dva = {{ 0 }};
	uint64_t prev_birth = 0;
	boolean_t queued = B_FALSE;
	int err;

	memset(&te, 0, sizeof (te));
	memset(&lte, 0, sizeof (lte));
	memset(&h, 0, sizeof (h));
	memset(dnp, 0, sizeof (*dnp));
	BP_ZERO(sbp);
	err = zfs_btree_numnodes(&rc->rc_hints) == 0 ?
	    SET_ERROR(ENOENT) :
	    dch_hint_source(rc, mem, n, &s1, sbp, dnp, &h);
	if (err == 0) {
		have = hinted = B_TRUE;
	} else if (err != ENOENT) {
		miss = err == ESRCH ? DCK_RECV_MISS_UNRESOLVED :
		    DCK_RECV_MISS_DEAD;
	}
	if (!have && rc->rc_match && kq->kq_v != NULL) {
		for (int s = 0; s < DCT_NSUB && !found; s++) {
			if (s == DCT_UNSHARED &&
			    !dsl_clonedup_tview_all(kq->kq_v))
				break;
			if (dch_kq_find(rc, kq, s, key, p16,
			    &te) == 0) {
				found = B_TRUE;
				tsub = s;
			}
		}
		if (!found) {
			miss = DCK_RECV_MISS_NONE;
		} else {
			miss = dch_table_source(rc, &te, &s1, sbp,
			    dnp, kq->kq_v, &dead);
			have = miss == DCK_NUM;
		}
	}
	if (have) {
		sobj = hinted ? h.h_refobj : DCT_OBJECT(&te);
		sblkid = hinted ? h.h_refblkid : DCT_BLKID(&te);
	}
	if (have && (dsl_clonedup_bp_key(sbp) != key ||
	    dsl_clonedup_bp_prop(sbp) != mem[0]->dce_prop ||
	    !dch_source_ok(spa, sbp, dnp, s1->s1_obj, sobj,
	    sblkid, &moving))) {
		have = B_FALSE;
		miss = hinted ? DCK_RECV_MISS_REJECTED :
		    DCK_RECV_MISS_DEAD;
		/* a removal may still be cancelled */
		dead = !hinted && !moving;
	}
	/* what the table learns from a hint, once a block clones */
	if (have && hinted) {
		int hi = dsl_clonedup_tapp_head(&rc->rc_app,
		    s1->s1_head, s1->s1_hguid);
		int64_t lb = BP_GET_BIRTH(sbp);

		if (hi > 0 && h.h_refobj <= DCT_OBJ_MAX &&
		    h.h_refblkid <= DCT_BLKID_MAX && lb > 0 &&
		    (uint64_t)lb <= DCT_LBIRTH_MAX) {
			learn = B_TRUE;
			lte.dte_w[0] = key;
			lte.dte_w[1] = h.h_refobj |
			    (p16 << DCT_OBJ_BITS);
			lte.dte_w[2] = h.h_refblkid | DCT_W2_SNAPHELD;
			lte.dte_w[3] = (uint64_t)lb | ((uint64_t)hi <<
			    DCT_LBIRTH_BITS);
		}
	}

	for (uint_t i = 0; have && i < n; i++) {
		dsl_clonedup_entry_t *e = mem[i];
		uint64_t blksz = (uint64_t)e->dce_blkszsec <<
		    SPA_MINBLOCKSHIFT;
		size_t nbps = 1;
		blkptr_t *dbp = &gb->gb_dbp;
		dch_pair_t *pr = &gb->gb_pr;
		boolean_t own_src;

		/* the block is still what the walk saw */
		if (dmu_read_l0_bps(rc->rc_os, e->dce_object,
		    e->dce_blkid * blksz, blksz, dbp, &nbps) != 0 ||
		    nbps != 1 || !DVA_EQUAL(&dbp->blk_dva[0],
		    &e->dce_dva) ||
		    BP_GET_PHYSICAL_BIRTH(dbp) != e->dce_birth ||
		    !dch_same_content(sbp, dbp) ||
		    DCH_BLKSZ(dnp) != blksz ||
		    !dsl_clonedup_copies_kept(dcl, sbp, dbp)) {
			RC_BUMP(rc, DCK_RECV_MISS_REJECTED, 1);
			continue;
		}
		if (!zfs_dedupe_bp_provably_equal(sbp, dbp) &&
		    !dch_data_equal(dp, sbp, dbp, s1, sobj,
		    sblkid, rc->rc_dsobj, e->dce_object, e->dce_blkid,
		    &sab)) {
			RC_BUMP(rc, DCK_RECV_MISS_REJECTED, 1);
			continue;
		}
		memset(pr, 0, sizeof (*pr));
		pr->p_e = e;
		pr->p_obj = e->dce_object;
		pr->p_blkid = e->dce_blkid;
		pr->p_blksz = blksz;
		pr->p_sbp = *sbp;
		pr->p_sobj = s1->s1_obj;
		pr->p_sguid = s1->s1_guid;
		pr->p_sctxg = s1->s1_ctxg;
		pr->p_hint = hinted;
		pr->p_learn = learn;
		pr->p_te = lte;
		/* as a run counts it, once for a block pairs share */
		if (!queued ||
		    !DVA_EQUAL(&prev_dva, &e->dce_dva) ||
		    prev_birth != e->dce_birth)
			pr->p_dasize = BP_GET_ASIZE(dbp);
		queued = B_TRUE;
		prev_dva = e->dce_dva;
		prev_birth = e->dce_birth;
		own_src = s1->s1_obj == rc->rc_fromobj ||
		    s1->s1_obj == rc->rc_dsobj;
		dch_queue(rc, pr, own_src);
	}
	if (sab != NULL)
		arc_buf_destroy(sab, &sab);

	if (found && dead)
		dch_tomb(rc, tsub, &te);
	if (!have) {
		if (miss != DCK_NUM)
			RC_BUMP(rc, miss, n);
		/* a group gets its entry from the apply */
		if (n == 1 && dch_own_entry(mem[0], &own) &&
		    ((found && miss == DCK_RECV_MISS_HEADONLY) ||
		    (rc->rc_all && (!found || dead))))
			dsl_clonedup_tapp_add(dcl, &rc->rc_app,
			    found && tsub == DCT_SHARED ? DCT_SHARED :
			    DCT_UNSHARED, &own);
	}
}

/*
 * The foreign part of a partition, after its index walk and before
 * the apply: blocks with a hint, and under -K every block, are cloned
 * from the place the hint or the table names, and leave the index.
 */
uint64_t
dsl_clonedup_recv_foreign(dsl_clonedup_t *dcl, objset_t *os)
{
	dsl_clonedup_rctx_t *rc = dcl->dcl_recv_cd;
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	dsl_clonedup_entry_t **mem;
	dsl_clonedup_entry_t *e;
	dch_gbuf_t *gb;
	dch_kq_t kq;
	uint64_t lo;
	uint64_t bits;

	if (rc == NULL)
		return (0);
	if (zfs_btree_numnodes(&rc->rc_hints) == 0 && !rc->rc_match &&
	    !rc->rc_all)
		return (0);
	rc->rc_os = os;
	rc->rc_txg = 0;
	memset(&kq, 0, sizeof (kq));
	bits = p->dclp_partition_shift;
	lo = bits == 0 ? 0 : p->dclp_partition << (64 - bits);
	if (rc->rc_match && dsl_clonedup_tview_open(dcl,
	    &kq.kq_v) == 0) {
		uint64_t c = 0;
		uint64_t t;
		uint64_t l;
		boolean_t all = dsl_clonedup_tview_all(kq.kq_v);

		/* the keys the partition indexed */
		mutex_enter(&dcl->dcl_lock);
		for (e = avl_first(&dcl->dcl_index); e != NULL;
		    e = AVL_NEXT(&dcl->dcl_index, e)) {
			dsl_clonedup_entry_t *pe =
			    AVL_PREV(&dcl->dcl_index, e);

			if (pe == NULL || pe->dce_key != e->dce_key)
				c++;
		}
		mutex_exit(&dcl->dcl_lock);
		t = dsl_clonedup_tview_span_bytes(kq.kq_v, DCT_SHARED,
		    lo, bits);
		l = dsl_clonedup_tview_levels(kq.kq_v, DCT_SHARED);
		if (all) {
			t += dsl_clonedup_tview_span_bytes(kq.kq_v,
			    DCT_UNSHARED, lo, bits);
			l += dsl_clonedup_tview_levels(kq.kq_v,
			    DCT_UNSHARED);
		}
		kq.kq_copy = dsl_clonedup_tcopy_hold(dcl);
		kq.kq_merge = c * l * DCT_BLKSZ >= t;
		for (int s = 0; kq.kq_merge && s < DCT_NSUB; s++) {
			if (s == DCT_UNSHARED && !all)
				break;
			kq.kq_it[s] = dsl_clonedup_titer_open(dcl,
			    &rc->rc_rs, kq.kq_v, s, lo, bits);
		}
		if (!kq.kq_merge) {
			kq.kq_lk = dsl_clonedup_tlk_create(dcl,
			    &rc->rc_rs);
		}
	}

	mem = vmem_alloc(DCH_GROUP_MAX * sizeof (*mem), KM_SLEEP);
	gb = kmem_alloc(sizeof (*gb), KM_SLEEP);
	mutex_enter(&dcl->dcl_lock);
	e = avl_first(&dcl->dcl_index);
	while (e != NULL && !issig()) {
		dsl_clonedup_entry_t *next = e;
		uint_t n = 0;

		while (next != NULL && next->dce_key == e->dce_key &&
		    next->dce_prop == e->dce_prop) {
			if (n < DCH_GROUP_MAX)
				mem[n++] = next;
			next = AVL_NEXT(&dcl->dcl_index, next);
		}
		mutex_exit(&dcl->dcl_lock);
		/* only this thread changes the index now */
		dch_group(rc, &kq, gb, mem, n);
		/* a point lookup reader pins its view a while only */
		if (kq.kq_lk != NULL &&
		    (++kq.kq_nlook >= DCH_RELOOK ||
		    dsl_clonedup_tview_stale(kq.kq_v))) {
			dsl_clonedup_tview_t *nv;

			kq.kq_nlook = 0;
			if (dsl_clonedup_tview_open(dcl, &nv) == 0) {
				dsl_clonedup_tview_close(kq.kq_v);
				kq.kq_v = nv;
			}
		}
		mutex_enter(&dcl->dcl_lock);
		e = next;
	}
	mutex_exit(&dcl->dcl_lock);
	vmem_free(mem, DCH_GROUP_MAX * sizeof (*mem));
	kmem_free(gb, sizeof (*gb));
	dch_flush(rc);

	for (int s = 0; s < DCT_NSUB; s++)
		dsl_clonedup_titer_close(kq.kq_it[s]);
	dsl_clonedup_tlk_destroy(kq.kq_lk);
	dsl_clonedup_tcopy_rele(dcl, kq.kq_copy);
	dsl_clonedup_tview_close(kq.kq_v);
	return (rc->rc_txg);
}

/* A group the pass's apply decided, named by its survivor. */
void
dsl_clonedup_recv_group(dsl_clonedup_t *dcl, uint64_t key,
    uint64_t prop, const dsl_clonedup_src_t *src)
{
	dsl_clonedup_rctx_t *rc = dcl->dcl_recv_cd;
	dsl_clonedup_entry_t e;
	dsl_clonedup_tent_t t;

	if (rc == NULL || src->dcs_objset != rc->rc_dsobj)
		return;
	memset(&e, 0, sizeof (e));
	e.dce_key = key;
	e.dce_prop = prop;
	e.dce_object = src->dcs_object;
	e.dce_blkid = src->dcs_blkid;
	e.dce_birth = src->dcs_birth;
	e.dce_lboff = src->dcs_lboff;
	e.dce_flags = src->dcs_flags;
	if (dch_own_entry(&e, &t))
		dsl_clonedup_tapp_add(dcl, &rc->rc_app, DCT_SHARED,
		    &t);
}

/* The pass is done: its counts go to the kstat. */
void
dsl_clonedup_recv_end(dsl_clonedup_t *dcl)
{
	dsl_clonedup_rctx_t *rc = dcl->dcl_recv_cd;

	if (rc == NULL)
		return;
	for (int i = 0; i < DCK_NUM; i++) {
		if (rc->rc_counts[i] != 0)
			DCL_BUMP(dcl, i, rc->rc_counts[i]);
		rc->rc_counts[i] = 0;
	}
	DCL_BUMP(dcl, DCK_TABLE_RECV_BYTES, rc->rc_rs.trs_bytes);
	rc->rc_rs.trs_bytes = 0;
	rc->rc_os = NULL;
}

/*
 * What the pass added goes in, once dmu_recv_end() has taken the
 * snapshot that holds the blocks it names.  tofs is the dataset
 * received into, which those entries name, and tosnap the snapshot
 * the stream made, whose guid is toguid.  When tofs@tosnap is not
 * that snapshot, as after a rename, nothing goes in.
 */
int
dsl_clonedup_rctx_append(dsl_pool_t *dp, dsl_clonedup_rctx_t *rc,
    const char *tofs, const char *tosnap, uint64_t toguid)
{
	dsl_dataset_t *ds;
	dsl_dataset_t *ss;
	char *name;
	int err;

	if (rc == NULL)
		return (0);
	name = kmem_asprintf("%s@%s", tofs, tosnap);
	dsl_pool_config_enter(dp, FTAG);
	err = dsl_dataset_hold(dp, name, FTAG, &ss);
	if (err == 0) {
		uint64_t head =
		    dsl_dir_phys(ss->ds_dir)->dd_head_dataset_obj;

		err = dsl_dataset_phys(ss)->ds_guid != toguid ?
		    SET_ERROR(ESRCH) : dsl_dataset_hold_obj(dp, head,
		    FTAG, &ds);
		dsl_dataset_rele(ss, FTAG);
	}
	if (err == 0) {
		uint64_t *h = rc->rc_app.tap_heads[0];

		h[0] = ds->ds_object;
		h[1] = dsl_dataset_phys(ds)->ds_guid;
		dsl_dataset_rele(ds, FTAG);
	}
	dsl_pool_config_exit(dp, FTAG);
	kmem_strfree(name);
	if (err != 0)
		return (err);
	if (rc->rc_app.tap_lost != 0)
		DCL_BUMP(rc->rc_dcl, DCK_RECV_ENTRY_LOST,
		    rc->rc_app.tap_lost);
	return (dsl_clonedup_table_append(rc->rc_dcl, &rc->rc_app));
}

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, recv_assign_delay_ms,
	UINT, ZMOD_RW,
	    "Test only: ms a clone batch waits before its txg");
