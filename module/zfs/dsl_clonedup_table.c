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
 * The clonedup table.
 *
 * A run learns which blocks have duplicates and forgets it when it
 * ends.  The table keeps that on disk, one 32-byte entry per known
 * duplicate, naming one place that holds the block.  Known duplicates
 * are the groups a run finds, cloned or skipped, and every block the
 * BRT shares.  The clonedup_table pool property's scope all also
 * keeps every other block, in a second, unshared sub-table.
 *
 * Only runs, the hints of sends, and the writes and lookups of
 * receives touch the table.  No write, free, read, clone or destroy
 * looks it up, and import reads none of it.  A wrong
 * or missing entry costs a hint and nothing else, so damage is
 * counted and skipped, and -f rebuilds the whole table.
 *
 * The key space is split into ranges, each with a base and an overlay
 * segment per sub-table.  A run works one partition of the key space
 * at a time.  Its index walk reads what was written since the last
 * run, each dataset from where the table last indexed it, and the
 * zthr looks the partition's keys up in the table, one at a time or
 * by reading that part of the table beside the index, whichever
 * reads less.  An entry gives a source once a read finds the same
 * key and properties at the place it names.
 * Scope dups then walks the pool once from txg 0 for the groups the
 * table did not serve.  After the apply, the zthr merges the groups
 * the apply settled, under scope all its singletons too, and the
 * places the walk kept into new segments.
 * Sync tasks write them, zfs_clonedup_table_txg_bytes a txg at most,
 * and a last one installs them and retires what they replace.
 * Retired objects are freed a span a txg, once no reader holds the
 * generation they belong to.
 *
 * Once the old data freed since the last prune reaches
 * zfs_clonedup_table_prune_pct percent of what the pool held then, a
 * run walks the whole pool once, writes the places it finds to
 * sorted runs in the MOS, and merges them with the table.  An entry
 * with no place left goes, and each key gets its best place.  Under
 * scope dups the prune rides the run's walk from txg 0 when it has
 * one.  Every walk from txg 0 is one walk for all partitions.
 *
 * An entry whose place a lookup found gone gives way to a new copy
 * of its block, or gets the re-home bit, which lookups skip until a
 * prune names a new place for it.  Under scope all a shared entry
 * that gives way goes on the takeover list too, and the next prune
 * clones the copies of its key together.
 */

#include <sys/dsl_clonedup_table.h>
#include <sys/dsl_clonedup_hint.h>
#include <sys/dsl_pool.h>
#include <sys/dsl_scan.h>
#include <sys/dsl_dataset.h>
#include <sys/dsl_dir.h>
#include <sys/dsl_prop.h>
#include <sys/dsl_synctask.h>
#include <sys/dmu_tx.h>
#include <sys/dmu_objset.h>
#include <sys/dnode.h>
#include <sys/dbuf.h>
#include <sys/zap.h>
#include <sys/zfeature.h>
#include <sys/spa.h>
#include <sys/spa_impl.h>
#include <sys/arc.h>
#include <sys/zio.h>
#include <sys/brt.h>
#include <sys/txg.h>
#include <sys/zthr.h>
#include <zfs_prop.h>
#include <cityhash.h>

/*
 * Test only: ms to sleep before each write a run or a receive hands
 * to sync, before the zthr frees an ended run's state, and per 1024
 * entries a send's copy reads.
 */
static uint_t zfs_clonedup_table_delay_ms = 0;

/*
 * Allocated bytes one txg takes of a run's or a receive's write,
 * copies included.  A write past it goes on in the txgs after, as
 * they turn over on their own.
 */
static uint64_t zfs_clonedup_table_txg_bytes = 32ULL << 20;
/*
 * A run prunes the table once the old data freed since the last
 * prune reaches this percent of what the pool held then.  0 prunes
 * in every run.
 */
static uint_t zfs_clonedup_table_prune_pct = 10;
/* Smallest write a txg takes, whatever the memory cap leaves. */
#define	DCT_CHUNK_MIN		(64ULL << 10)
/* Blocks a reader holds at once. */
#define	DCT_RD_BLKS		4
/* Datasets held under one config lock hold. */
#define	DCT_HOLD_BATCH		64
/* Indirect spans of a retired object freed a txg. */
#define	DCT_FREE_SPANS		16
/* Retired objects freed a txg, and looked at to find them. */
#define	DCT_FREE_BATCH		16
#define	DCT_FREE_LOOK		(16 * DCT_FREE_BATCH)
/*
 * What the readers, the queue and the builders of a partition take
 * besides the index.
 */
#define	DCT_IO_RESERVE		(4 * DCT_RD_BLKS * DCT_BLKSZ + \
	2 * DCT_CHUNK_MIN + 4 * DCT_BLKSZ)

static dsl_clonedup_tw_t *
dct_tw(dsl_clonedup_t *dcl)
{
	return (&dcl->dcl_tbl->dtb_tw);
}

static uint64_t
dct_prop16(uint64_t prop)
{
	return (cityhash1(prop) & 0xffff);
}

static uint64_t
dct_hi(uint64_t lo, uint64_t bits)
{
	if (bits == 0)
		return (UINT64_MAX);
	if (bits >= 64)
		return (lo);
	return (lo | (UINT64_MAX >> bits));
}

static boolean_t
dct_in(uint64_t key, uint64_t lo, uint64_t bits)
{
	return (key >= lo && key <= dct_hi(lo, bits));
}

static int
dct_cmp(const dsl_clonedup_tent_t *a, const dsl_clonedup_tent_t *b)
{
	int c = TREE_CMP(DCT_KEY(a), DCT_KEY(b));

	if (c != 0)
		return (c);
	return (TREE_CMP(DCT_PROP16(a), DCT_PROP16(b)));
}

static int
dct_ent_compare(const void *a, const void *b)
{
	return (dct_cmp(a, b));
}

static int
dct_cand_compare(const void *a, const void *b)
{
	return (dct_cmp(&((const dsl_clonedup_tcand_t *)a)->dtc_ent,
	    &((const dsl_clonedup_tcand_t *)b)->dtc_ent));
}

static int
dct_range_compare(const void *a, const void *b)
{
	return (TREE_CMP(((const dsl_clonedup_range_t *)a)->dcr_lo,
	    ((const dsl_clonedup_range_t *)b)->dcr_lo));
}

static boolean_t
dct_eq(const dsl_clonedup_tent_t *a, const dsl_clonedup_tent_t *b)
{
	return (a->dte_w[0] == b->dte_w[0] && a->dte_w[1] ==
	    b->dte_w[1] && (a->dte_w[2] & DCT_W2_DISK) ==
	    (b->dte_w[2] & DCT_W2_DISK) && a->dte_w[3] ==
	    b->dte_w[3]);
}

/* What a property value asks the segments' level 0 blocks to be. */
static uint64_t
dct_policy(uint64_t prop)
{
	uint64_t b = prop - ZPOOL_CLONEDUP_TABLE_ON;
	uint64_t pol = DCT_POLICY_VALID;

	if (b & ZPOOL_CLONEDUP_TABLE_SPECIAL)
		pol |= DCT_POLICY_SPECIAL;
	if (b & ZPOOL_CLONEDUP_TABLE_FULL)
		pol |= DCT_POLICY_FULL;
	return (pol);
}

static boolean_t
dct_scope_all(uint64_t prop)
{
	return (prop != ZPOOL_CLONEDUP_TABLE_OFF &&
	    ((prop - ZPOOL_CLONEDUP_TABLE_ON) &
	    ZPOOL_CLONEDUP_TABLE_ALL) != 0);
}

/*
 * The root ZAP.
 */
static int
dct_root(objset_t *mos, uint64_t *rootp)
{
	return (zap_lookup(mos, DMU_POOL_DIRECTORY_OBJECT,
	    DMU_POOL_CLONEDUP_TABLE, sizeof (uint64_t), 1, rootp));
}

/*
 * Whether err says a read failed, rather than that what it read is
 * not what the reader asks for.
 */
static boolean_t
dct_read_failed(int err)
{
	return (err != 0 && err != ENOENT && err != EINVAL &&
	    err != EOVERFLOW);
}

/* Keep err in *errp, a read that failed over any other error. */
static void
dct_err_keep(int *errp, int err)
{
	if (err != 0 && err != ENOENT && (*errp == 0 ||
	    (dct_read_failed(err) && !dct_read_failed(*errp))))
		*errp = err;
}

/*
 * A root key.  One that is not there reads as 0.  One that does not
 * read reads as 0 too, and its error goes to *errp, see
 * dct_err_keep(), so a caller tests once after several reads.
 */
static uint64_t
dct_get(objset_t *mos, uint64_t root, const char *name, int *errp)
{
	uint64_t v = 0;
	int err;

	err = zap_lookup(mos, root, name, sizeof (uint64_t), 1, &v);
	if (err == 0)
		return (v);
	dct_err_keep(errp, err);
	return (0);
}

/*
 * The root of a table this code reads and writes.  ENOENT means the
 * pool has none.  ENOTSUP means a later version, or a version key
 * that does not read as one integer, which nothing here reads,
 * writes or frees, and a run indexes as if there were no table.
 * EINVAL means an earlier version, read as such, which syncing
 * context discards, see dct_root_old().
 */
static int
dct_root_v(dsl_clonedup_t *dcl, objset_t *mos, uint64_t *rootp)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	uint64_t v = 0;
	boolean_t note;
	int err;
	int verr;

	if ((err = dct_root(mos, rootp)) != 0)
		return (err);
	verr = zap_lookup(mos, *rootp, DCT_ROOT_VERSION,
	    sizeof (uint64_t), 1, &v);
	if (verr == 0 && v == DCT_VERSION)
		return (0);
	if (verr == 0 && v < DCT_VERSION)
		return (SET_ERROR(EINVAL));
	mutex_enter(&tb->dtb_lock);
	note = !tb->dtb_newer_seen;
	tb->dtb_newer_seen = B_TRUE;
	mutex_exit(&tb->dtb_lock);
	if (note && verr != 0) {
		zfs_dbgmsg("clonedup: %s: the table's version does "
		    "not read, error %d, and the table is left alone",
		    spa_name(dcl->dcl_dp->dp_spa), verr);
	} else if (note) {
		zfs_dbgmsg("clonedup: %s: the table has version "
		    "%llu, newer than %d, and is left alone",
		    spa_name(dcl->dcl_dp->dp_spa), (u_longlong_t)v,
		    DCT_VERSION);
	}
	return (SET_ERROR(ENOTSUP));
}

static int dct_root_old(dsl_pool_t *dp, uint64_t root, dmu_tx_t *tx);

static void
dct_set(objset_t *mos, uint64_t root, const char *name, uint64_t v,
    dmu_tx_t *tx)
{
	VERIFY0(zap_update(mos, root, name, sizeof (uint64_t), 1, &v,
	    tx));
}

/* the keys of the prune and churn record and the takeover list */
static const char *const dct_prune_keys[] = {
	DCT_ROOT_PRUNE_TXG, DCT_ROOT_PRUNE_ALLOC,
	DCT_ROOT_PRUNE_RECORDS, DCT_ROOT_CHURN_TXG,
	DCT_ROOT_CHURN_BASE, DCT_ROOT_CHURN_FREED,
	DCT_ROOT_CHURN_APPLY, DCT_ROOT_END_TXG, DCT_ROOT_PRUNE_DUE,
	DCT_ROOT_TAKEOVER, DCT_ROOT_TAKEOVER_BYTES
};

static void
dct_prune_clear(objset_t *mos, uint64_t root, dmu_tx_t *tx)
{
	int err;

	for (size_t i = 0; i < ARRAY_SIZE(dct_prune_keys); i++) {
		err = zap_remove(mos, root, dct_prune_keys[i], tx);
		VERIFY(err == 0 || err == ENOENT);
	}
}

/* The words of "takeover", all 0 when the key does not read. */
static int
dct_tko_get(objset_t *mos, uint64_t root, uint64_t *tko)
{
	int err;

	memset(tko, 0, DCT_TKO_WORDS * sizeof (uint64_t));
	err = zap_lookup(mos, root, DCT_ROOT_TAKEOVER,
	    sizeof (uint64_t), DCT_TKO_WORDS, tko);
	if (err != 0)
		memset(tko, 0, DCT_TKO_WORDS * sizeof (uint64_t));
	return (err);
}

/*
 * Drop the takeover list: "takeover" and takeover_bytes go, and the
 * list, still on "pending", goes with the next cleanup.
 */
static void
dct_tko_drop(objset_t *mos, uint64_t root, dmu_tx_t *tx)
{
	int err;

	err = zap_remove(mos, root, DCT_ROOT_TAKEOVER, tx);
	VERIFY(err == 0 || err == ENOENT);
	err = zap_remove(mos, root, DCT_ROOT_TAKEOVER_BYTES, tx);
	VERIFY(err == 0 || err == ENOENT);
}

/*
 * "takeover" holds only while "pending" lists its object and the
 * object's first word is the txg that made it, since a freed object
 * number can come back as a table segment.  Otherwise the key and
 * takeover_bytes go together.  A read that fails leaves both, and
 * the next run checks again.  TABLE drops a list whose tail does not
 * read, see dct_tko_write().  In syncing context.
 */
static void
dct_tko_check(dsl_pool_t *dp, uint64_t root, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	uint64_t tko[DCT_TKO_WORDS];
	uint64_t first = 0;
	uint64_t pending;
	uint64_t bytes;
	int rerr = 0;
	int err;

	pending = dct_get(mos, root, DCT_ROOT_PENDING, &rerr);
	bytes = dct_get(mos, root, DCT_ROOT_TAKEOVER_BYTES, &rerr);
	err = dct_tko_get(mos, root, tko);
	if (dct_read_failed(rerr) || dct_read_failed(err))
		return;
	if (err == ENOENT && bytes == 0)
		return;
	if (err == 0 && tko[DCT_TKO_OBJ] != 0 &&
	    tko[DCT_TKO_TXG] != 0 && pending != 0) {
		err = zap_lookup_int(mos, pending, tko[DCT_TKO_OBJ]);
		if (err == 0) {
			err = dmu_read(mos, tko[DCT_TKO_OBJ], 0,
			    sizeof (first), &first,
			    DMU_READ_NO_PREFETCH);
		}
		if (dct_read_failed(err) ||
		    (err == 0 && first == tko[DCT_TKO_TXG]))
			return;
	}
	dct_tko_drop(mos, root, tx);
	zfs_dbgmsg("clonedup: %s: the takeover list does not check "
	    "out, and the run drops it", spa_name(dp->dp_spa));
}

/*
 * The prune and churn record and the takeover list's key.  Returns
 * the error of a key that does not read.
 */
static int
dct_pr_read(objset_t *mos, uint64_t root, dsl_clonedup_tprune_t *pr)
{
	int err = 0;
	int terr;

	memset(pr, 0, sizeof (*pr));
	pr->dpr_prune_alloc = dct_get(mos, root,
	    DCT_ROOT_PRUNE_ALLOC, &err);
	pr->dpr_prune_records = dct_get(mos, root,
	    DCT_ROOT_PRUNE_RECORDS, &err);
	pr->dpr_churn_txg = dct_get(mos, root, DCT_ROOT_CHURN_TXG,
	    &err);
	pr->dpr_churn_base = dct_get(mos, root, DCT_ROOT_CHURN_BASE,
	    &err);
	pr->dpr_churn_freed = dct_get(mos, root,
	    DCT_ROOT_CHURN_FREED, &err);
	pr->dpr_churn_apply = dct_get(mos, root,
	    DCT_ROOT_CHURN_APPLY, &err);
	pr->dpr_end_txg = dct_get(mos, root, DCT_ROOT_END_TXG, &err);
	pr->dpr_prune_due = dct_get(mos, root, DCT_ROOT_PRUNE_DUE,
	    &err);
	terr = dct_tko_get(mos, root, pr->dpr_tko);
	if (dct_read_failed(terr) && err == 0)
		err = terr;
	pr->dpr_tko_bytes = dct_get(mos, root,
	    DCT_ROOT_TAKEOVER_BYTES, &err);
	return (err);
}

/*
 * Whether the run is -f or the first fill, which write the whole
 * prune and churn record and set the root's scope.
 */
static boolean_t
dct_fill_run(dsl_clonedup_t *dcl)
{
	const dsl_clonedup_phys_t *p = &dcl->dcl_phys;

	return (!(p->dclp_flags & DSF_CLONEDUP_QUICK) &&
	    ((p->dclp_flags & DSF_CLONEDUP_FULL) ||
	    p->dclp_min_txg == 0));
}

/*
 * Take the record LOAD read for this run, with A.  It holds when it
 * names the last run that set last_txg.  With no record the churn
 * starts at this run's A.  A complete run that writes no record, see
 * dct_pr_write(), leaves one that names an earlier run.  The churn so
 * far and the baseline then stay, and the run measures no freed term.
 * Neither does a run at A 0.  Returns the error of a scope key that
 * does not read.
 */
static int
dct_pr_resolve(dsl_clonedup_t *dcl, uint64_t root)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_tprune_t *pr = &tw->tw_pr;
	const dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t a = p->dclp_alloc;
	uint64_t scope;
	int err = 0;

	scope = dct_get(mos, root, DCT_ROOT_SCOPE, &err);
	if (err != 0)
		return (err);
	tw->tw_pr_valid = pr->dpr_churn_txg != 0 &&
	    pr->dpr_churn_txg == p->dclp_last_txg && a != 0;
	if (pr->dpr_churn_txg == 0) {
		pr->dpr_churn_freed = 0;
		pr->dpr_prune_alloc = a;
	}
	tw->tw_fill = tw->tw_all && !dct_fill_run(dcl) && scope == 0;
	return (0);
}

/*
 * churn_freed with this run's term, churn_base - (A - n) -
 * churn_apply, all signed, the sum floored at 0.  n must be final.
 */
static uint64_t
dct_churn(dsl_clonedup_t *dcl)
{
	const dsl_clonedup_tw_t *tw = dct_tw(dcl);
	const dsl_clonedup_tprune_t *pr = &tw->tw_pr;
	const dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	int64_t sum;

	if (!tw->tw_pr_valid)
		return (pr->dpr_churn_freed);
	sum = (int64_t)pr->dpr_churn_freed +
	    (int64_t)pr->dpr_churn_base -
	    ((int64_t)p->dclp_alloc - (int64_t)p->dclp_new_bytes) -
	    (int64_t)pr->dpr_churn_apply;
	return (sum > 0 ? (uint64_t)sum : 0);
}

/* The entry counts, read as dct_get() reads a key. */
static void
dct_entries_get(objset_t *mos, uint64_t root, uint64_t *e, int *errp)
{
	int err;

	e[0] = e[1] = 0;
	err = zap_lookup(mos, root, DCT_ROOT_ENTRIES,
	    sizeof (uint64_t), DCT_NSUB, e);
	if (err == 0)
		return;
	e[0] = e[1] = 0;
	dct_err_keep(errp, err);
}

static void
dct_entries_set(objset_t *mos, uint64_t root, const uint64_t *e,
    dmu_tx_t *tx)
{
	VERIFY0(zap_update(mos, root, DCT_ROOT_ENTRIES,
	    sizeof (uint64_t), DCT_NSUB, e, tx));
}

static void
dct_gen_set(dsl_clonedup_tbl_t *tb, uint64_t gen)
{
	mutex_enter(&tb->dtb_lock);
	tb->dtb_gen = gen;
	tb->dtb_gen_ok = B_TRUE;
	mutex_exit(&tb->dtb_lock);
}

/* The range records changed, in syncing context. */
static void
dct_rgen_bump(dsl_clonedup_tbl_t *tb)
{
	mutex_enter(&tb->dtb_lock);
	tb->dtb_rgen++;
	mutex_exit(&tb->dtb_lock);
}

/*
 * Bump the generation in syncing context from cur, which the caller
 * read before its first write, and return the new one.
 */
static uint64_t
dct_gen_bump(dsl_clonedup_tbl_t *tb, objset_t *mos, uint64_t root,
    uint64_t cur, dmu_tx_t *tx)
{
	uint64_t gen = cur + 1;

	dct_set(mos, root, DCT_ROOT_GEN, gen, tx);
	dct_gen_set(tb, gen);
	return (gen);
}

static uint64_t
dct_root_create(dsl_pool_t *dp, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	uint64_t zero[DCT_NSUB] = { 0, 0 };
	uint64_t root;
	uint64_t obj;

	ASSERT(dmu_tx_is_syncing(tx));
	root = zap_create_link(mos, DMU_OTN_ZAP_METADATA,
	    DMU_POOL_DIRECTORY_OBJECT, DMU_POOL_CLONEDUP_TABLE, tx);
	dct_set(mos, root, DCT_ROOT_VERSION, DCT_VERSION, tx);
	dct_set(mos, root, DCT_ROOT_SCOPE, 0, tx);
	dct_set(mos, root, DCT_ROOT_GEN, 1, tx);
	dct_set(mos, root, DCT_ROOT_TXG, 0, tx);
	dct_set(mos, root, DCT_ROOT_SEEDED, 0, tx);
	dct_set(mos, root, DCT_ROOT_DISCARD, 0, tx);
	dct_set(mos, root, DCT_ROOT_LINEAGES, 0, tx);
	dct_entries_set(mos, root, zero, tx);
	obj = dmu_object_alloc(mos, DMU_OTN_UINT64_METADATA,
	    DCT_BLKSZ, DMU_OT_NONE, 0, tx);
	dct_set(mos, root, DCT_ROOT_DICT, obj, tx);
	obj = zap_create(mos, DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0,
	    tx);
	dct_set(mos, root, DCT_ROOT_RANGES, obj, tx);
	obj = zap_create(mos, DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0,
	    tx);
	dct_set(mos, root, DCT_ROOT_PENDING, obj, tx);
	obj = zap_create(mos, DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0,
	    tx);
	dct_set(mos, root, DCT_ROOT_FREEING, obj, tx);
	obj = zap_create(mos, DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0,
	    tx);
	dct_set(mos, root, DCT_ROOT_STUCK, obj, tx);
	dct_gen_set(dp->dp_clonedup->dcl_tbl, 1);
	zfs_dbgmsg("clonedup: %s: created the table, root %llu",
	    spa_name(dp->dp_spa), (u_longlong_t)root);
	return (root);
}

/*
 * Generations.  A reader pins the one it reads, and an object
 * retired by the install that made generation g is freed only once
 * no reader holds a generation below g.
 */
static uint64_t
dct_pin(dsl_clonedup_tbl_t *tb)
{
	dsl_clonedup_tpin_t *p;
	dsl_clonedup_tpin_t *np;
	uint64_t gen;

	np = kmem_zalloc(sizeof (*np), KM_SLEEP);
	mutex_enter(&tb->dtb_lock);
	gen = tb->dtb_gen;
	for (p = list_head(&tb->dtb_pins); p != NULL;
	    p = list_next(&tb->dtb_pins, p)) {
		if (p->dtp_gen == gen)
			break;
	}
	if (p == NULL) {
		p = np;
		np = NULL;
		p->dtp_gen = gen;
		list_insert_tail(&tb->dtb_pins, p);
	}
	p->dtp_count++;
	mutex_exit(&tb->dtb_lock);
	if (np != NULL)
		kmem_free(np, sizeof (*np));
	return (gen);
}

static void
dct_unpin(dsl_clonedup_tbl_t *tb, uint64_t gen)
{
	dsl_clonedup_tpin_t *p;

	mutex_enter(&tb->dtb_lock);
	for (p = list_head(&tb->dtb_pins); p != NULL;
	    p = list_next(&tb->dtb_pins, p)) {
		if (p->dtp_gen == gen)
			break;
	}
	if (p != NULL && --p->dtp_count == 0)
		list_remove(&tb->dtb_pins, p);
	else
		p = NULL;
	mutex_exit(&tb->dtb_lock);
	if (p != NULL)
		kmem_free(p, sizeof (*p));
}

static uint64_t
dct_pin_min(dsl_clonedup_tbl_t *tb)
{
	dsl_clonedup_tpin_t *p;
	uint64_t min = UINT64_MAX;

	mutex_enter(&tb->dtb_lock);
	for (p = list_head(&tb->dtb_pins); p != NULL;
	    p = list_next(&tb->dtb_pins, p))
		min = MIN(min, p->dtp_gen);
	mutex_exit(&tb->dtb_lock);
	return (min);
}

/*
 * The range ZAP.
 */
static void
dct_range_name(uint64_t lo, char *buf, size_t len)
{
	(void) snprintf(buf, len, "%016llx", (u_longlong_t)lo);
}

static boolean_t
dct_range_valid(const dsl_clonedup_range_t *r)
{
	if (r->dcr_bits > 64)
		return (B_FALSE);
	if (r->dcr_bits < 64 && r->dcr_bits != 0 &&
	    (r->dcr_lo & (UINT64_MAX >> r->dcr_bits)) != 0)
		return (B_FALSE);
	if (r->dcr_bits == 0 && r->dcr_lo != 0)
		return (B_FALSE);
	return (B_TRUE);
}

/*
 * A ZAP the root names.  One that is not there is damage, not an
 * empty ZAP, so its ENOENT is EINVAL here.
 */
static int
dct_zap_there(objset_t *mos, uint64_t obj)
{
	uint64_t n;
	int err = zap_count(mos, obj, &n);

	return (err == ENOENT ? SET_ERROR(EINVAL) : err);
}

/*
 * Read every record, sorted by first key.  A record that does not
 * parse, or that overlaps the one before it, is left out and counted
 * as damage.  A record that does not read fails the read.
 */
static int
dct_ranges_read(dsl_clonedup_t *dcl, uint64_t robj,
    dsl_clonedup_range_t **rp, uint64_t *np, uint64_t *capp)
{
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	dsl_clonedup_range_t *r = NULL;
	uint64_t n = 0;
	uint64_t cap = 0;
	uint64_t keep = 0;
	zap_cursor_t zc;
	zap_attribute_t *za;
	int err;

	if ((err = dct_zap_there(mos, robj)) != 0)
		return (err);
	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, mos, robj);
	    (err = zap_cursor_retrieve(&zc, za)) == 0;
	    zap_cursor_advance(&zc)) {
		if (za->za_integer_length != sizeof (uint64_t) ||
		    za->za_num_integers != DCT_RANGE_WORDS) {
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		if (n == cap) {
			uint64_t ncap = MAX(16, cap * 2);
			dsl_clonedup_range_t *nr = vmem_zalloc(ncap *
			    sizeof (*nr), KM_SLEEP);

			if (r != NULL) {
				memcpy(nr, r, n * sizeof (*nr));
				vmem_free(r, cap * sizeof (*r));
			}
			r = nr;
			cap = ncap;
		}
		/* the cursor named it, so ENOENT is damage here */
		err = zap_lookup(mos, robj, za->za_name,
		    sizeof (uint64_t), DCT_RANGE_WORDS, &r[n]);
		if (err == ENOENT)
			err = SET_ERROR(EINVAL);
		if (err != 0)
			break;
		if (!dct_range_valid(&r[n])) {
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		n++;
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
	if (err != ENOENT) {
		if (r != NULL)
			vmem_free(r, cap * sizeof (*r));
		return (err);
	}
	if (n > 1)
		qsort(r, n, sizeof (*r), dct_range_compare);
	for (uint64_t i = 0; i < n; i++) {
		if (keep > 0 && r[i].dcr_lo <=
		    dct_hi(r[keep - 1].dcr_lo,
		    r[keep - 1].dcr_bits)) {
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		r[keep++] = r[i];
	}
	*rp = r;
	*np = keep;
	*capp = cap;
	return (0);
}

static void
dct_ranges_free(dsl_clonedup_range_t *r, uint64_t cap)
{
	if (r != NULL)
		vmem_free(r, cap * sizeof (*r));
}

/*
 * Put the n records r back on ranges, in syncing context, after
 * dct_ranges_off() took them off in this txg.  The header and leaf
 * blocks they go back into are dirty from the removes.
 */
static void
dct_ranges_put(objset_t *mos, uint64_t robj,
    const dsl_clonedup_range_t *r, uint64_t n, dmu_tx_t *tx)
{
	char name[24];

	for (uint64_t i = 0; i < n; i++) {
		dct_range_name(r[i].dcr_lo, name, sizeof (name));
		VERIFY0(zap_update(mos, robj, name, sizeof (uint64_t),
		    DCT_RANGE_WORDS, &r[i], tx));
	}
}

/*
 * Take the n records r off ranges, in syncing context, before the
 * write that replaces them writes anything else.  A record whose
 * block does not read stays.  Then the ones taken off go back, the
 * error comes back, and the caller drops its write with the table
 * as it was.  A remove can fail after its record is gone, when the
 * ZAP's shrink reads a block that does not read, so a failed remove
 * looks the record up.  A record that is not there gives EAGAIN, as
 * the table changed.
 */
static int
dct_ranges_off(objset_t *mos, uint64_t robj,
    const dsl_clonedup_range_t *r, uint64_t n, dmu_tx_t *tx)
{
	char name[24];
	uint64_t i;
	int err = 0;

	for (i = 0; i < n; i++) {
		dct_range_name(r[i].dcr_lo, name, sizeof (name));
		err = zap_remove(mos, robj, name, tx);
		if (err != 0 && err != ENOENT && zap_length(mos, robj,
		    name, NULL, NULL) == ENOENT)
			err = 0;
		if (err != 0)
			break;
	}
	if (err == 0)
		return (0);
	dct_ranges_put(mos, robj, r, i, tx);
	return (err == ENOENT ? SET_ERROR(EAGAIN) : err);
}

/*
 * Put the n objects objs back on zobj, one of the pending ZAPs, in
 * syncing context, after dct_objs_off() took them off in this txg.
 */
static void
dct_objs_put(objset_t *mos, uint64_t zobj, const uint64_t *objs,
    uint64_t n, dmu_tx_t *tx)
{
	for (uint64_t i = 0; zobj != 0 && i < n; i++) {
		if (objs[i] != 0)
			VERIFY0(zap_add_int(mos, zobj, objs[i], tx));
	}
}

/*
 * Take the n new objects objs off zobj, one of the pending ZAPs, in
 * syncing context, before the write that installs them writes
 * anything else, as dct_ranges_off() does for records.  An object
 * whose block does not read stays, the ones taken off go back, and
 * the error comes back.  A failed remove looks the object up, and
 * one that is not there gives EAGAIN, as the table changed.  A ZAP
 * of 0 lists none.
 */
static int
dct_objs_off(objset_t *mos, uint64_t zobj, const uint64_t *objs,
    uint64_t n, dmu_tx_t *tx)
{
	uint64_t i;
	int err = 0;

	for (i = 0; zobj != 0 && i < n; i++) {
		if (objs[i] == 0)
			continue;
		err = zap_remove_int(mos, zobj, objs[i], tx);
		if (err != 0 && err != ENOENT &&
		    zap_lookup_int(mos, zobj, objs[i]) == ENOENT)
			err = 0;
		if (err != 0)
			break;
	}
	if (err == 0)
		return (0);
	dct_objs_put(mos, zobj, objs, i, tx);
	return (err == ENOENT ? SET_ERROR(EAGAIN) : err);
}

/*
 * Retiring.  An object goes on the freeing ZAP with the generation
 * whose install retired it.  Objects no reader ever saw go with 0.
 * freeing is the root's key, which the caller read before it wrote.
 */
static void
dct_retire(objset_t *mos, uint64_t freeing, uint64_t obj,
    uint64_t gen, dmu_tx_t *tx)
{
	int err;

	if (obj == 0 || freeing == 0)
		return;
	err = zap_add_int_key(mos, freeing, obj, gen, tx);
	VERIFY(err == 0 || err == EEXIST);
}

static int
dct_obj_compare(const void *a, const void *b)
{
	return (TREE_CMP(*(const uint64_t *)a, *(const uint64_t *)b));
}

/* Whether obj is an object the run's spill keeps on "pending". */
static boolean_t
dct_srt_kept(dsl_clonedup_t *dcl, uint64_t obj)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	boolean_t kept;

	mutex_enter(&dcl->dcl_lock);
	kept = tw->tw_active &&
	    zfs_btree_find(&tw->tw_sp.dsp_objs, &obj, NULL) != NULL;
	mutex_exit(&dcl->dcl_lock);
	return (kept);
}

/*
 * Move every object of a ZAP of object numbers to freeing but keep,
 * which stays where it is when not 0, and with spill the objects the
 * run's spill keeps.  The pass takes a batch, closes its cursor,
 * since a remove may shrink the ZAP under it, and opens it again
 * where it stopped, so it moves past what it keeps.  A freeing key
 * that does not read moves nothing.
 */
static void
dct_retire_keep(dsl_pool_t *dp, uint64_t root, uint64_t zobj,
    uint64_t gen, uint64_t keep, boolean_t spill, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	zap_cursor_t zc;
	zap_attribute_t *za;
	uint64_t batch[DCT_FREE_BATCH];
	uint64_t pos = 0;
	uint64_t freeing;
	uint_t n;
	int err = 0;

	if (zobj == 0)
		return;
	freeing = dct_get(mos, root, DCT_ROOT_FREEING, &err);
	if (err != 0)
		return;
	za = zap_attribute_alloc();
	do {
		n = 0;
		for ((void) zap_cursor_init_serialized(&zc, mos, zobj,
		    pos); n < DCT_FREE_BATCH &&
		    zap_cursor_retrieve(&zc, za) == 0;
		    zap_cursor_advance(&zc)) {
			uint64_t obj = zfs_strtonum(za->za_name,
			    NULL);

			if ((keep == 0 || obj != keep) && !(spill &&
			    dct_srt_kept(dp->dp_clonedup, obj)))
				batch[n++] = obj;
		}
		pos = zap_cursor_serialize(&zc);
		zap_cursor_fini(&zc);
		for (uint_t i = 0; i < n; i++) {
			VERIFY0(zap_remove_int(mos, zobj, batch[i],
			    tx));
			dct_retire(mos, freeing, batch[i], gen, tx);
		}
	} while (n == DCT_FREE_BATCH && pos != UINT64_MAX);
	zap_attribute_free(za);
	mutex_enter(&dp->dp_clonedup->dcl_tbl->dtb_lock);
	dp->dp_clonedup->dcl_tbl->dtb_freeing = B_TRUE;
	mutex_exit(&dp->dp_clonedup->dcl_tbl->dtb_lock);
}

/* Move every object of a ZAP of object numbers to freeing. */
static void
dct_retire_all(dsl_pool_t *dp, uint64_t root, uint64_t zobj,
    uint64_t gen, dmu_tx_t *tx)
{
	dct_retire_keep(dp, root, zobj, gen, 0, B_FALSE, tx);
}

/*
 * What a cleanup or a run end leaves on "pending": the takeover list
 * that "takeover" names, whose records outlive the run, and the runs
 * of a live run's spill.  A run never retires its spill by number.
 * It drops the numbers and lets a cleanup retire what "pending"
 * still lists, so a discard that took them first costs nothing.  A
 * key that does not read leaves "pending" as it is.
 */
static void
dct_retire_pending(dsl_pool_t *dp, uint64_t root, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	uint64_t tko[DCT_TKO_WORDS];
	uint64_t pending;
	int err = 0;
	int terr;

	terr = dct_tko_get(mos, root, tko);
	pending = dct_get(mos, root, DCT_ROOT_PENDING, &err);
	if (dct_read_failed(err) || dct_read_failed(terr))
		return;
	dct_retire_keep(dp, root, pending, 0, tko[DCT_TKO_OBJ],
	    B_TRUE, tx);
}

static void
dct_range_retire(objset_t *mos, uint64_t freeing,
    const dsl_clonedup_range_t *r, int sub, uint64_t gen,
    dmu_tx_t *tx)
{
	for (int s = 0; s < DCT_NSUB; s++) {
		if (sub >= 0 && s != sub)
			continue;
		for (int l = 0; l < DCT_NLEVEL; l++) {
			dct_retire(mos, freeing,
			    r->dcr_lv[s][l].dtv_seg, gen, tx);
			dct_retire(mos, freeing,
			    r->dcr_lv[s][l].dtv_fence, gen, tx);
		}
	}
}

/*
 * Lineages.  A run reads the dictionary once, keeps it by head
 * object, and writes back the records it changed.
 */
static int
dct_lin_compare(const void *a, const void *b)
{
	return (TREE_CMP(
	    ((const dsl_clonedup_tlin_t *)a)->dln_phys.dlp_head,
	    ((const dsl_clonedup_tlin_t *)b)->dln_phys.dlp_head));
}

static int
dct_dslin_compare(const void *a, const void *b)
{
	return (TREE_CMP(((const dsl_clonedup_tdslin_t *)a)->dsn_ds,
	    ((const dsl_clonedup_tdslin_t *)b)->dsn_ds));
}

static int
dct_stale_compare(const void *a, const void *b)
{
	const dsl_clonedup_tstale_t *x = a;
	const dsl_clonedup_tstale_t *y = b;
	int c = TREE_CMP(x->dsk_key, y->dsk_key);

	return (c != 0 ? c : TREE_CMP(x->dsk_prop16, y->dsk_prop16));
}

static void dct_mem_add(uint64_t *v, int64_t delta);

static void
dct_mem_run(dsl_clonedup_t *dcl, int64_t delta)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);

	mutex_enter(&dcl->dcl_lock);
	dct_mem_add(&tw->tw_mem_run, delta);
	dsl_clonedup_mem_note(dcl);
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Bytes of tw_stale, tw_dslin or LOOKUP's resolve caches, which grow
 * while an index lives.  tw_mem_look counts them beside tw_mem_run,
 * so dsl_clonedup_mem_use() charges their growth to the index.
 */
static void
dct_mem_look(dsl_clonedup_t *dcl, int64_t delta)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);

	mutex_enter(&dcl->dcl_lock);
	dct_mem_add(&tw->tw_mem_run, delta);
	dct_mem_add(&tw->tw_mem_look, delta);
	dsl_clonedup_mem_note(dcl);
	mutex_exit(&dcl->dcl_lock);
}

static dsl_clonedup_tlin_t *
dct_lin_find(dsl_clonedup_tw_t *tw, uint64_t head)
{
	dsl_clonedup_tlin_t probe;

	probe.dln_phys.dlp_head = head;
	return (avl_find(&tw->tw_heads, &probe, NULL));
}

static dsl_clonedup_tlin_t *
dct_lin_add(dsl_clonedup_t *dcl, const dsl_clonedup_tlin_phys_t *ph,
    boolean_t dirty)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_tlin_t *l;
	dsl_clonedup_tlin_t *old;
	int64_t grow = sizeof (*l);

	if (tw->tw_nlin > DCT_LINEAGE_MAX)
		return (NULL);
	if (tw->tw_nlin == tw->tw_lincap) {
		uint64_t ncap = MAX(64, tw->tw_lincap * 2);
		dsl_clonedup_tlin_t **nl = vmem_zalloc(ncap *
		    sizeof (*nl), KM_SLEEP);

		if (tw->tw_lin != NULL) {
			memcpy(nl, tw->tw_lin, tw->tw_nlin *
			    sizeof (*nl));
			vmem_free(tw->tw_lin,
			    tw->tw_lincap * sizeof (*nl));
		}
		grow += (ncap - tw->tw_lincap) * sizeof (*nl);
		tw->tw_lin = nl;
		tw->tw_lincap = ncap;
	}
	l = kmem_zalloc(sizeof (*l), KM_SLEEP);
	l->dln_idx = tw->tw_nlin;
	l->dln_phys = *ph;
	if (dirty)
		l->dln_run |= DLN_DIRTY;
	tw->tw_lin[tw->tw_nlin++] = l;
	/*
	 * A head whose object number a new dataset took has a dead
	 * record and a live one.  Lookups by head find the live one.
	 */
	old = avl_find(&tw->tw_heads, l, NULL);
	if (old != NULL && (old->dln_phys.dlp_flags & DLP_F_DEAD) &&
	    !(ph->dlp_flags & DLP_F_DEAD))
		avl_remove(&tw->tw_heads, old);
	if (avl_find(&tw->tw_heads, l, NULL) == NULL)
		avl_add(&tw->tw_heads, l);
	dct_mem_run(dcl, grow);
	return (l);
}

static void
dct_lin_free(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	void *cookie = NULL;
	int64_t freed;

	while (avl_destroy_nodes(&tw->tw_heads, &cookie) != NULL)
		;
	avl_destroy(&tw->tw_heads);
	avl_create(&tw->tw_heads, dct_lin_compare,
	    sizeof (dsl_clonedup_tlin_t),
	    offsetof(dsl_clonedup_tlin_t, dln_node));
	for (uint64_t i = 0; i < tw->tw_nlin; i++)
		kmem_free(tw->tw_lin[i],
		    sizeof (dsl_clonedup_tlin_t));
	if (tw->tw_lin != NULL)
		vmem_free(tw->tw_lin, tw->tw_lincap *
		    sizeof (*tw->tw_lin));
	freed = tw->tw_nlin * sizeof (dsl_clonedup_tlin_t) +
	    tw->tw_lincap * sizeof (*tw->tw_lin);
	tw->tw_lin = NULL;
	tw->tw_nlin = 0;
	tw->tw_lincap = 0;
	dct_mem_run(dcl, -freed);
}

static boolean_t
dct_lin_alive(const dsl_clonedup_tw_t *tw, uint64_t idx)
{
	return (idx < tw->tw_nlin &&
	    (tw->tw_lin[idx]->dln_run & DLN_ALIVE) != 0);
}

/* The lineage of a head the caller holds, added if new. */
static uint64_t
dct_lin_of(dsl_clonedup_t *dcl, uint64_t head, uint64_t guid)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_tlin_t *l = dct_lin_find(tw, head);
	dsl_clonedup_tlin_phys_t ph = { 0 };

	if (l != NULL && l->dln_phys.dlp_guid == guid &&
	    !(l->dln_phys.dlp_flags & DLP_F_DEAD))
		return (l->dln_idx);
	if (l != NULL) {
		/* a new dataset took a dead head's object number */
		avl_remove(&tw->tw_heads, l);
		l->dln_run &= ~DLN_ALIVE;
		if (!(l->dln_phys.dlp_flags & DLP_F_DEAD)) {
			l->dln_phys.dlp_flags |= DLP_F_DEAD;
			l->dln_run |= DLN_DIRTY;
		}
	}
	ph.dlp_head = head;
	ph.dlp_guid = guid;
	l = dct_lin_add(dcl, &ph, B_TRUE);
	if (l == NULL)
		return (UINT64_MAX);
	l->dln_run |= DLN_ALIVE;
	return (l->dln_idx);
}

/*
 * The head of dataset object dsobj and its lineage, or UINT64_MAX.
 * A head whose hold fails for a read puts its error in *errp, when
 * errp is not NULL.
 */
static uint64_t
dct_lin_of_ds(dsl_clonedup_t *dcl, dsl_dataset_t *ds, int *errp)
{
	dsl_pool_t *dp = dcl->dcl_dp;
	uint64_t head = dsl_dir_phys(ds->ds_dir)->dd_head_dataset_obj;
	dsl_dataset_t *hds;
	uint64_t lin;
	int err;

	if (head == ds->ds_object && !ds->ds_is_snapshot)
		return (dct_lin_of(dcl, head,
		    dsl_dataset_phys(ds)->ds_guid));
	if (head == 0)
		return (UINT64_MAX);
	err = dsl_dataset_hold_obj(dp, head, FTAG, &hds);
	if (err != 0) {
		if (errp != NULL && dct_read_failed(err))
			*errp = err;
		return (UINT64_MAX);
	}
	lin = hds->ds_is_snapshot ? UINT64_MAX :
	    dct_lin_of(dcl, head, dsl_dataset_phys(hds)->ds_guid);
	dsl_dataset_rele(hds, FTAG);
	return (lin);
}

/* The lineage of a dataset the walk entered, UINT64_MAX for none. */
static void
dct_dslin_note(dsl_clonedup_t *dcl, uint64_t dsobj, uint64_t lin)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_tdslin_t d = { .dsn_ds = dsobj, .dsn_lin = lin };
	dsl_clonedup_tdslin_t *old;
	zfs_btree_index_t where;
	uint64_t nodes = tw->tw_dslin.bt_num_nodes;

	old = zfs_btree_find(&tw->tw_dslin, &d, &where);
	if (old != NULL) {
		old->dsn_lin = lin;
		return;
	}
	zfs_btree_add_idx(&tw->tw_dslin, &d, &where);
	if (tw->tw_dslin.bt_num_nodes > nodes) {
		dct_mem_look(dcl,
		    (tw->tw_dslin.bt_num_nodes - nodes) *
		    BTREE_LEAF_SIZE);
	}
}

/*
 * Whether LOAD leaves lineage l out of the floor: it would lower the
 * floor, and its head ds is clonedup=off or inconsistent at LOAD.
 * The property is not valid on a snapshot, so the head decides for
 * the lineage.  The config lock is held.
 */
static boolean_t
dct_lin_left_out(const dsl_clonedup_tw_t *tw,
    const dsl_clonedup_tlin_t *l, dsl_dataset_t *ds)
{
	uint64_t mode = ZFS_CLONEDUP_ON;

	if (!(l->dln_phys.dlp_flags & DLP_F_FROM) ||
	    l->dln_phys.dlp_from >= tw->tw_from)
		return (B_FALSE);
	if (dsl_dataset_phys(ds)->ds_flags & DS_FLAG_INCONSISTENT)
		return (B_TRUE);
	(void) dsl_prop_get_int_ds(ds,
	    zfs_prop_to_name(ZFS_PROP_CLONEDUP), &mode);
	return (mode == ZFS_CLONEDUP_OFF);
}

/*
 * Read the dictionary, then check each head, DCT_HOLD_BATCH at a time
 * under the config lock.  A head that is gone, a snapshot now, or
 * another dataset or object with its object number is dead.  A live
 * one may leave its lineage out of the floor, see
 * dct_lin_left_out().  A head whose hold fails for a read fails the
 * dictionary's read.
 */
static int
dct_lin_read(dsl_clonedup_t *dcl, uint64_t root)
{
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	uint64_t per = DCT_BLKSZ / sizeof (dsl_clonedup_tlin_phys_t);
	dsl_clonedup_tlin_phys_t *buf;
	uint64_t dict;
	uint64_t n;
	int err = 0;

	dict = dct_get(mos, root, DCT_ROOT_DICT, &err);
	n = dct_get(mos, root, DCT_ROOT_LINEAGES, &err);
	if (err != 0)
		return (err);
	if (dict == 0 || n > DCT_LINEAGE_MAX + 1)
		return (SET_ERROR(EINVAL));
	buf = kmem_alloc(DCT_BLKSZ, KM_SLEEP);
	for (uint64_t i = 0; i < n && err == 0; i += per) {
		uint64_t k = MIN(per, n - i);

		err = dmu_read(mos, dict, i * sizeof (*buf),
		    k * sizeof (*buf), buf, DMU_READ_PREFETCH);
		for (uint64_t j = 0; j < k && err == 0; j++) {
			if (dct_lin_add(dcl, &buf[j], B_FALSE) ==
			    NULL)
				err = SET_ERROR(EINVAL);
		}
	}
	kmem_free(buf, DCT_BLKSZ);
	if (err != 0)
		return (err);

	for (uint64_t i = 0; i < tw->tw_nlin && err == 0;
	    i += DCT_HOLD_BATCH) {
		uint64_t end = MIN(tw->tw_nlin, i + DCT_HOLD_BATCH);

		dsl_pool_config_enter(dp, FTAG);
		for (uint64_t j = i; j < end && err == 0; j++) {
			dsl_clonedup_tlin_t *l = tw->tw_lin[j];
			dsl_dataset_t *ds = NULL;
			boolean_t alive = B_FALSE;
			int herr = ENOENT;

			if (!(l->dln_phys.dlp_flags & DLP_F_DEAD) &&
			    l->dln_phys.dlp_head != 0) {
				herr = dsl_dataset_hold_obj(dp,
				    l->dln_phys.dlp_head, FTAG, &ds);
			}
			if (herr == 0) {
				alive = !ds->ds_is_snapshot &&
				    dsl_dataset_phys(ds)->ds_guid ==
				    l->dln_phys.dlp_guid;
				if (alive &&
				    dct_lin_left_out(tw, l, ds))
					l->dln_run |= DLN_LEFT_OUT;
				dsl_dataset_rele(ds, FTAG);
			} else if (dct_read_failed(herr)) {
				err = herr;
				break;
			}
			if (alive) {
				l->dln_run |= DLN_ALIVE;
			} else if (!(l->dln_phys.dlp_flags &
			    DLP_F_DEAD)) {
				l->dln_phys.dlp_flags |= DLP_F_DEAD;
				l->dln_run |= DLN_DIRTY;
			}
		}
		dsl_pool_config_exit(dp, FTAG);
	}
	return (err);
}

/*
 * Holds on the blocks of the dictionary or the takeover list that a
 * write covers only in part.  dmu_write() reads such a block with
 * DB_RF_MUST_SUCCEED, so in syncing context a block that does not
 * read would suspend the pool.  A hold reads the block with
 * DB_RF_CANFAIL and keeps it cached until the write is done.
 */
typedef struct dct_lholds {
	dmu_buf_t	**lh_db;
	uint_t		lh_n;
	uint_t		lh_cap;
} dct_lholds_t;

/*
 * Hold the block of obj that byte off falls in.  Offsets come in
 * rising order, so a block held last is not held again.
 */
static int
dct_lh_hold(objset_t *mos, uint64_t obj, uint64_t off,
    dct_lholds_t *lh)
{
	dmu_buf_t *db;
	int err;

	if (lh->lh_n > 0) {
		db = lh->lh_db[lh->lh_n - 1];
		if (off >= db->db_offset &&
		    off < db->db_offset + db->db_size)
			return (0);
	}
	if (lh->lh_n == lh->lh_cap) {
		uint_t cap = MAX(4, lh->lh_cap * 2);
		dmu_buf_t **na = kmem_alloc(cap * sizeof (*na),
		    KM_SLEEP);

		if (lh->lh_cap > 0) {
			memcpy(na, lh->lh_db,
			    lh->lh_n * sizeof (*na));
			kmem_free(lh->lh_db,
			    lh->lh_cap * sizeof (*na));
		}
		lh->lh_db = na;
		lh->lh_cap = cap;
	}
	err = dmu_buf_hold(mos, obj, off, lh, &db,
	    DMU_READ_NO_PREFETCH);
	if (err != 0)
		return (err);
	lh->lh_db[lh->lh_n++] = db;
	return (0);
}

/* Hold the block of dict that record idx falls in. */
static int
dct_lh_add(objset_t *mos, uint64_t dict, uint64_t idx,
    dct_lholds_t *lh)
{
	return (dct_lh_hold(mos, dict,
	    idx * sizeof (dsl_clonedup_tlin_phys_t), lh));
}

static void
dct_lh_rele(dct_lholds_t *lh)
{
	for (uint_t i = 0; i < lh->lh_n; i++)
		dmu_buf_rele(lh->lh_db[i], lh);
	if (lh->lh_cap > 0) {
		kmem_free(lh->lh_db,
		    lh->lh_cap * sizeof (dmu_buf_t *));
	}
	lh->lh_db = NULL;
	lh->lh_n = lh->lh_cap = 0;
}

/*
 * Write the changed dictionary records, in syncing context.  dict
 * and ondisk are the root's dictionary and lineage count, which the
 * caller read before it wrote.  The blocks are held first, see
 * dct_lholds_t, and one that does not read returns its error before
 * any record is written.
 */
static int
dct_lin_write(dsl_clonedup_t *dcl, objset_t *mos, uint64_t root,
    uint64_t dict, uint64_t ondisk, dmu_tx_t *tx)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dct_lholds_t lh = { 0 };
	int err = 0;

	if (dict == 0)
		return (0);
	for (uint64_t i = 0; i < tw->tw_nlin && err == 0; i++) {
		if ((tw->tw_lin[i]->dln_run & DLN_DIRTY) ||
		    i >= ondisk)
			err = dct_lh_add(mos, dict, i, &lh);
	}
	for (uint64_t i = 0; i < tw->tw_nlin && err == 0; i++) {
		dsl_clonedup_tlin_t *l = tw->tw_lin[i];

		if (!(l->dln_run & DLN_DIRTY) && i < ondisk)
			continue;
		dmu_write(mos, dict, i * sizeof (l->dln_phys),
		    sizeof (l->dln_phys), &l->dln_phys, tx, 0);
		l->dln_run &= ~DLN_DIRTY;
	}
	dct_lh_rele(&lh);
	if (err == 0 && tw->tw_nlin > ondisk)
		dct_set(mos, root, DCT_ROOT_LINEAGES, tw->tw_nlin,
		    tx);
	return (err);
}

/*
 * Memory a partition holds, kept in dcl_mem_used.
 */
static uint64_t
dct_part_bytes(const dsl_clonedup_tw_t *tw)
{
	return ((tw->tw_spill.bt_num_nodes +
	    tw->tw_cand.bt_num_nodes) * BTREE_LEAF_SIZE);
}

static void
dct_mem_sync(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	uint64_t now = dct_part_bytes(tw);

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_mem_used + now > tw->tw_mem_part)
		dcl->dcl_mem_used = dcl->dcl_mem_used + now -
		    tw->tw_mem_part;
	else
		dcl->dcl_mem_used = 0;
	tw->tw_mem_part = now;
	dsl_clonedup_mem_note(dcl);
}

/* Add delta to a byte count, which never goes below zero. */
static void
dct_mem_add(uint64_t *v, int64_t delta)
{
	if (delta < 0 && (uint64_t)-delta > *v)
		*v = 0;
	else
		*v += delta;
}

static void
dct_mem_io(dsl_clonedup_t *dcl, int64_t delta)
{
	mutex_enter(&dcl->dcl_lock);
	dct_mem_add(&dcl->dcl_mem_used, delta);
	dct_mem_add(&dcl->dcl_tbl->dtb_tw.tw_mem_rd, delta);
	dsl_clonedup_mem_note(dcl);
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Bytes a run's write holds until its txg syncs.  A new index counts
 * them again, see dsl_clonedup_index_create(), so a write that syncs
 * after the next partition began takes back only its own.
 */
static void
dct_mem_fly(dsl_clonedup_t *dcl, int64_t delta)
{
	mutex_enter(&dcl->dcl_lock);
	dct_mem_add(&dcl->dcl_mem_used, delta);
	dct_mem_add(&dcl->dcl_tbl->dtb_tw.tw_mem_fly, delta);
	dsl_clonedup_mem_note(dcl);
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Bytes a spill's write holds until its txg syncs.  dct_srt_setup()
 * gives them a part of B, so they count where the spill's halves
 * do, in what the cap leaves and off a new index's room, and never
 * in the index's measured use.  The count lives across runs, as
 * tw_mem_fly does, since a write can sync after run end.
 */
static void
dct_mem_sfly(dsl_clonedup_t *dcl, int64_t delta)
{
	mutex_enter(&dcl->dcl_lock);
	dct_mem_add(&dcl->dcl_tbl->dtb_tw.tw_mem_sfly, delta);
	dsl_clonedup_mem_note(dcl);
	mutex_exit(&dcl->dcl_lock);
}

/* Bytes a send or a receive holds for the table. */
void
dsl_clonedup_table_mem(dsl_clonedup_t *dcl, int64_t delta)
{
	mutex_enter(&dcl->dcl_lock);
	dct_mem_add(&dcl->dcl_tbl->dtb_mem_ext, delta);
	dsl_clonedup_mem_note(dcl);
	mutex_exit(&dcl->dcl_lock);
}

/*
 * What sends and receives hold, as far as a run or a pass counts
 * it: never more than their share.  dcl_lock is held.
 */
uint64_t
dsl_clonedup_table_ext(dsl_clonedup_t *dcl)
{
	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_tbl == NULL)
		return (0);
	return (MIN(dcl->dcl_tbl->dtb_mem_ext,
	    DCT_EXT_SHARE(dsl_clonedup_mem_max(dcl))));
}

/* What a run's unsynced writes hold.  dcl_lock is held. */
uint64_t
dsl_clonedup_table_fly(dsl_clonedup_t *dcl)
{
	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_tbl == NULL)
		return (0);
	return (dcl->dcl_tbl->dtb_tw.tw_mem_fly);
}

/* What the run's open readers hold.  dcl_lock is held. */
uint64_t
dsl_clonedup_table_rd(dsl_clonedup_t *dcl)
{
	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_tbl == NULL)
		return (0);
	return (dcl->dcl_tbl->dtb_tw.tw_mem_rd);
}

/* What the cap leaves now, and the part of it sends may take. */
static void
dct_mem_free(dsl_clonedup_t *dcl, uint64_t *allp, uint64_t *extp)
{
	uint64_t max = dsl_clonedup_mem_max(dcl);
	uint64_t share = DCT_EXT_SHARE(max);
	uint64_t used;
	uint64_t ext;

	mutex_enter(&dcl->dcl_lock);
	ext = dcl->dcl_tbl->dtb_mem_ext;
	used = dcl->dcl_mem_used + ext +
	    dcl->dcl_tbl->dtb_tw.tw_mem_run +
	    dcl->dcl_tbl->dtb_tw.tw_mem_sfly;
	if (dcl->dcl_filter != NULL)
		used += dcl->dcl_filter->dcf_bytes;
	mutex_exit(&dcl->dcl_lock);
	*allp = max > used ? max - used : 0;
	*extp = MIN(*allp, share > ext ? share - ext : 0);
}

/*
 * What a send or a receive may still take: what is left of their
 * share, and never more than the cap leaves.  The rest of the cap is
 * the run's or the pass's, whether they use it or not.
 */
uint64_t
dsl_clonedup_table_mem_left(dsl_clonedup_t *dcl)
{
	uint64_t all;
	uint64_t ext;

	dct_mem_free(dcl, &all, &ext);
	return (ext);
}

static void
dct_rs_mem(dsl_clonedup_t *dcl, const dsl_clonedup_trs_t *rs,
    int64_t delta)
{
	if (rs->trs_ext)
		dsl_clonedup_table_mem(dcl, delta);
	else
		dct_mem_io(dcl, delta);
}

/* Free a partition's spill and groups. */
static void
dct_part_free(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);

	mutex_enter(&dcl->dcl_lock);
	zfs_btree_clear(&tw->tw_spill);
	zfs_btree_clear(&tw->tw_cand);
	zfs_btree_clear(&tw->tw_stale);
	dct_mem_add(&tw->tw_mem_run, -(int64_t)tw->tw_stale_mem);
	dct_mem_add(&tw->tw_mem_look, -(int64_t)tw->tw_stale_mem);
	tw->tw_stale_mem = 0;
	dct_mem_sync(dcl);
	tw->tw_walking = B_FALSE;
	tw->tw_rs.trs_damaged = B_FALSE;
	tw->tw_rs.trs_ent_bad = B_FALSE;
	tw->tw_lk_short = B_FALSE;
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Damage.  A reader remembers DCT_MAX_BAD blocks it failed to read
 * and never reads them again.  Past that it stops using the
 * sub-table, and TABLE installs nothing for the rest of the run.
 * Damage a run's LOOKUP meets makes the next prune due, and the
 * prune rebuilds what the blocks held.  A merge that writes what
 * it read, TABLE's, a receive's fold, a merge of the log or a base
 * rewrite, installs nothing once its reader passed a block, so no
 * entry goes, and makes the next prune due, see dct_due_hand().
 * TABLE's merge, a merge of the log and a base rewrite stop at the
 * first such block, and TABLE starts no merge once a reader of the
 * partition met an entry block that does not read.  A fence block
 * that a merge or a fold fails to read counts as such a block, see
 * dct_cur_narrow().  MERGE and the dups key filter
 * read the table in key order through tw_prs, which passes and
 * counts any number of bad blocks and never gives a sub-table up,
 * so bad blocks never stop a prune.
 */
static boolean_t
dct_bad_own(const dsl_clonedup_trs_t *rs, uint64_t obj,
    uint64_t blkid)
{
	for (uint_t i = 0; i < rs->trs_nbad; i++) {
		if (rs->trs_bad[i][0] == obj && rs->trs_bad[i][1] ==
		    blkid)
			return (B_TRUE);
	}
	return (B_FALSE);
}

/* Whether rs or the reader trs_also names lists the block. */
static boolean_t
dct_bad_has(const dsl_clonedup_trs_t *rs, uint64_t obj,
    uint64_t blkid)
{
	return (dct_bad_own(rs, obj, blkid) ||
	    (rs->trs_also != NULL &&
	    dct_bad_own(rs->trs_also, obj, blkid)));
}

/*
 * tw_prs for a new run.  It and tw_rs each skip the blocks the
 * other lists, so no phase of the run reads a block that LOOKUP,
 * TABLE, MERGE or the dups key filter listed again.
 */
static void
dct_prs_reset(dsl_clonedup_tw_t *tw)
{
	memset(&tw->tw_prs, 0, sizeof (tw->tw_prs));
	tw->tw_prs.trs_keep = B_TRUE;
	tw->tw_prs.trs_also = &tw->tw_rs;
	tw->tw_rs.trs_also = &tw->tw_prs;
}

/*
 * A block rs could not read.  A block the other reader listed counts
 * there already, and rs neither reads it again nor counts it.  A
 * reader that may give a sub-table up lists it as its own, so it
 * gives up after as many bad blocks as it would have read.  ent is
 * set for an entry block, and clear for a fence block.  The damage
 * flags are set for a block listed before too.
 */
static void
dct_bad_add(dsl_clonedup_t *dcl, dsl_clonedup_trs_t *rs, int sub,
    uint64_t obj, uint64_t blkid, boolean_t ent)
{
	boolean_t also = rs->trs_also != NULL &&
	    dct_bad_own(rs->trs_also, obj, blkid);

	rs->trs_damaged = B_TRUE;
	if (ent)
		rs->trs_ent_bad = B_TRUE;
	if (dct_bad_own(rs, obj, blkid) || (also && rs->trs_keep))
		return;
	if (rs->trs_nbad < DCT_MAX_BAD) {
		rs->trs_bad[rs->trs_nbad][0] = obj;
		rs->trs_bad[rs->trs_nbad][1] = blkid;
		rs->trs_nbad++;
		if (also)
			return;
		DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
		zfs_dbgmsg("clonedup: %s: table object %llu block "
		    "%llu unreadable", spa_name(dcl->dcl_dp->dp_spa),
		    (u_longlong_t)obj, (u_longlong_t)blkid);
	} else if (rs->trs_keep) {
		DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
	} else if (sub >= 0 && !rs->trs_abandon[sub]) {
		rs->trs_abandon[sub] = B_TRUE;
		DCL_BUMP(dcl, DCK_TABLE_ABANDONED, 1);
	}
}

/*
 * A reader of one segment.  Level 0 blocks are read through the ARC
 * with ZIO_FLAG_DONT_PROPAGATE, so a bad checksum counts on the vdev
 * and logs no permanent error.
 */
typedef struct dct_rd {
	dsl_clonedup_t	*rd_dcl;
	dsl_clonedup_trs_t *rd_rs;
	int		rd_sub;
	uint64_t	rd_obj;
	uint64_t	rd_count;
	uint64_t	rd_next;
	uint64_t	rd_first;	/* entry index of rd_buf[0] */
	uint64_t	rd_nbuf;	/* entries rd_buf covers */
	uint64_t	rd_blks;	/* blocks a fill reads */
	uint8_t		rd_ok[DCT_RD_BLKS];
	dsl_clonedup_tent_t *rd_buf;
	blkptr_t	rd_bps[DCT_RD_BLKS];
	arc_buf_t	*rd_abufs[DCT_RD_BLKS];
	/* the fence block last read, for seeks */
	uint64_t	rd_fobj;
	uint64_t	rd_fblk;
	uint64_t	rd_fn;		/* keys in rd_fbuf */
	uint64_t	*rd_fbuf;
} dct_rd_t;

static dct_rd_t *
dct_rd_open_n(dsl_clonedup_t *dcl, dsl_clonedup_trs_t *rs, int sub,
    uint64_t obj, uint64_t count, uint64_t blks)
{
	dct_rd_t *rd = kmem_zalloc(sizeof (*rd), KM_SLEEP);

	rd->rd_dcl = dcl;
	rd->rd_rs = rs;
	rd->rd_sub = sub;
	rd->rd_obj = obj;
	rd->rd_count = obj == 0 ? 0 : count;
	rd->rd_blks = blks;
	rd->rd_fblk = UINT64_MAX;
	rd->rd_buf = vmem_alloc(blks * DCT_BLKSZ, KM_SLEEP);
	dct_rs_mem(dcl, rs, blks * DCT_BLKSZ);
	return (rd);
}

static dct_rd_t *
dct_rd_open(dsl_clonedup_t *dcl, dsl_clonedup_trs_t *rs, int sub,
    uint64_t obj, uint64_t count)
{
	return (dct_rd_open_n(dcl, rs, sub, obj, count, DCT_RD_BLKS));
}

static void
dct_rd_close(dct_rd_t *rd)
{
	if (rd == NULL)
		return;
	if (rd->rd_fbuf != NULL) {
		vmem_free(rd->rd_fbuf, DCT_BLKSZ);
		dct_rs_mem(rd->rd_dcl, rd->rd_rs,
		    -(int64_t)DCT_BLKSZ);
	}
	vmem_free(rd->rd_buf, rd->rd_blks * DCT_BLKSZ);
	dct_rs_mem(rd->rd_dcl, rd->rd_rs,
	    -(int64_t)(rd->rd_blks * DCT_BLKSZ));
	kmem_free(rd, sizeof (*rd));
}

/* Point the reader at another segment, keeping its buffers. */
static void
dct_rd_retarget(dct_rd_t *rd, int sub, uint64_t obj, uint64_t count)
{
	if (rd->rd_obj != obj) {
		rd->rd_nbuf = 0;
		rd->rd_first = 0;
	}
	rd->rd_sub = sub;
	rd->rd_obj = obj;
	rd->rd_count = obj == 0 ? 0 : count;
	rd->rd_next = 0;
}

static void
dct_rd_fill(dct_rd_t *rd)
{
	dsl_clonedup_t *dcl = rd->rd_dcl;
	dsl_clonedup_trs_t *rs = rd->rd_rs;
	spa_t *spa = dcl->dcl_dp->dp_spa;
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t blk = rd->rd_next / DCT_PER_BLK;
	uint64_t last = (rd->rd_count - 1) / DCT_PER_BLK;
	uint64_t nblk = MIN(rd->rd_blks, last - blk + 1);
	size_t nbps = nblk;
	uint8_t added[DCT_RD_BLKS];
	zio_t *zio;

	rd->rd_first = blk * DCT_PER_BLK;
	rd->rd_nbuf = nblk * DCT_PER_BLK;
	memset(rd->rd_ok, 0, sizeof (rd->rd_ok));
	memset(added, 0, sizeof (added));
	if (dmu_read_l0_bps(mos, rd->rd_obj, blk << DCT_BLKSHIFT,
	    nblk << DCT_BLKSHIFT, rd->rd_bps, &nbps) != 0) {
		/* one at a time, so only the bad ones are lost */
		for (uint64_t i = 0; i < nblk; i++) {
			uint64_t off = (blk + i) << DCT_BLKSHIFT;
			dsl_clonedup_tent_t *dst =
			    &rd->rd_buf[i * DCT_PER_BLK];
			size_t one = 1;
			int err;

			BP_ZERO(&rd->rd_bps[i]);
			if (dct_bad_has(rs, rd->rd_obj, blk + i)) {
				err = SET_ERROR(EIO);
			} else {
				err = dmu_read_l0_bps(mos, rd->rd_obj,
				    off, DCT_BLKSZ, &rd->rd_bps[i],
				    &one);
			}
			/* dirty: written in a txg still syncing */
			if (err == EAGAIN && dmu_read(mos, rd->rd_obj,
			    off, DCT_BLKSZ, dst,
			    DMU_READ_NO_PREFETCH) == 0) {
				BP_ZERO(&rd->rd_bps[i]);
				rd->rd_ok[i] = 1;
				rs->trs_bytes += DCT_BLKSZ;
				continue;
			}
			if (err != 0) {
				BP_ZERO(&rd->rd_bps[i]);
				dct_bad_add(dcl, rs, rd->rd_sub,
				    rd->rd_obj, blk + i, B_TRUE);
				added[i] = 1;
			}
		}
	}

	zio = zio_root(spa, NULL, NULL, ZIO_FLAG_CANFAIL);
	for (uint64_t i = 0; i < nblk; i++) {
		blkptr_t *bp = &rd->rd_bps[i];
		arc_flags_t af = ARC_FLAG_NOWAIT;
		zbookmark_phys_t zb;

		rd->rd_abufs[i] = NULL;
		if (BP_IS_HOLE(bp) || BP_IS_EMBEDDED(bp) ||
		    dct_bad_has(rs, rd->rd_obj, blk + i))
			continue;
		rs->trs_bytes += DCT_BLKSZ;
		SET_BOOKMARK(&zb, DMU_META_OBJSET, rd->rd_obj, 0,
		    blk + i);
		(void) arc_read(zio, spa, bp, arc_getbuf_func,
		    &rd->rd_abufs[i], ZIO_PRIORITY_ASYNC_READ,
		    ZIO_FLAG_CANFAIL | ZIO_FLAG_DONT_PROPAGATE, &af,
		    &zb);
	}
	(void) zio_wait(zio);

	for (uint64_t i = 0; i < nblk; i++) {
		arc_buf_t *ab = rd->rd_abufs[i];
		dsl_clonedup_tent_t *dst =
		    &rd->rd_buf[i * DCT_PER_BLK];
		uint64_t size;

		if (ab == NULL) {
			if (!rd->rd_ok[i] && !added[i]) {
				dct_bad_add(dcl, rs, rd->rd_sub,
				    rd->rd_obj, blk + i, B_TRUE);
			}
			continue;
		}
		size = MIN(arc_buf_size(ab), DCT_BLKSZ);
		memcpy(dst, ab->b_data, size);
		if (size < DCT_BLKSZ)
			memset((char *)dst + size, 0, DCT_BLKSZ -
			    size);
		/* arc_buf_fill() swapped it, by the block's type */
		arc_buf_destroy(ab, &rd->rd_abufs[i]);
		rd->rd_abufs[i] = NULL;
		rd->rd_ok[i] = 1;
	}
}

static boolean_t
dct_rd_next(dct_rd_t *rd, dsl_clonedup_tent_t *e)
{
	dsl_clonedup_trs_t *rs = rd->rd_rs;

	for (;;) {
		uint64_t i;

		if (rd->rd_next >= rd->rd_count ||
		    (rd->rd_sub >= 0 && rs->trs_abandon[rd->rd_sub]))
			return (B_FALSE);
		if (rd->rd_next < rd->rd_first ||
		    rd->rd_next >= rd->rd_first + rd->rd_nbuf)
			dct_rd_fill(rd);
		i = rd->rd_next - rd->rd_first;
		if (!rd->rd_ok[i / DCT_PER_BLK]) {
			rd->rd_next = rd->rd_first +
			    (i / DCT_PER_BLK + 1) * DCT_PER_BLK;
			rs->trs_skips++;
			continue;
		}
		rd->rd_next++;
		*e = rd->rd_buf[i];
		return (B_TRUE);
	}
}

/*
 * Whether a reader that started with no damage met a block it could
 * not read: it listed one or passed one.
 */
static boolean_t
dct_rs_bad(const dsl_clonedup_trs_t *rs)
{
	return (rs->trs_nbad != 0 || rs->trs_skips != 0);
}

/*
 * One sub-table over a sorted list of records, base and overlay
 * merged.  For each key it gives what the base holds, what the
 * overlay holds, and what a reader finds.  An entry that is out of
 * order, outside its record or has stray bits is skipped as damage.
 */
typedef struct dct_kv {
	boolean_t	kv_base_ok;
	boolean_t	kv_ovl_ok;
	boolean_t	kv_log_ok;
	boolean_t	kv_fin_ok;
	boolean_t	kv_old_ok;
	dsl_clonedup_tent_t kv_base;
	dsl_clonedup_tent_t kv_ovl;
	dsl_clonedup_tent_t kv_log;	/* the newest batch's */
	dsl_clonedup_tent_t kv_fin;
	dsl_clonedup_tent_t kv_old;	/* newest at or before cut */
} dct_kv_t;

/* The cut of a lineage, for kv_old. */
typedef uint64_t (*dct_cutf_t)(void *arg, uint64_t lin);

/* One log batch a cursor reads. */
typedef struct dct_lb {
	dsl_clonedup_tbatch_t lb_b;
	dct_rd_t	*lb_rd;
	boolean_t	lb_have;
	boolean_t	lb_any;
	dsl_clonedup_tent_t lb_head;
	dsl_clonedup_tent_t lb_last;
} dct_lb_t;

typedef struct dct_cur {
	dsl_clonedup_t	*cu_dcl;
	dsl_clonedup_trs_t *cu_rs;
	int		cu_sub;
	const dsl_clonedup_range_t *cu_r;
	uint64_t	cu_nr;
	uint64_t	cu_ri;
	boolean_t	cu_base;	/* read the base level */
	boolean_t	cu_open;
	dct_rd_t	*cu_rd[DCT_NLEVEL];
	boolean_t	cu_have[DCT_NLEVEL];
	boolean_t	cu_any[DCT_NLEVEL];
	dsl_clonedup_tent_t cu_head[DCT_NLEVEL];
	dsl_clonedup_tent_t cu_last[DCT_NLEVEL];
	/* the records' next key, read ahead of the log's */
	boolean_t	cu_rhave;
	boolean_t	cu_rdone;
	dct_kv_t	cu_rkv;
	/* the log over [cu_lo, cu_hi], the newest batch first */
	uint_t		cu_nlb;
	dct_lb_t	*cu_lb;
	boolean_t	cu_span;	/* cu_lo and cu_hi are set */
	uint64_t	cu_lo;
	uint64_t	cu_hi;
	uint64_t	cu_fkey;
	uint64_t	cu_fepoch;
	/* with a cut, kv_old by the cut of each entry's lineage */
	dct_cutf_t	cu_cutf;
	void		*cu_cuta;
} dct_cur_t;

static void
dct_cur_init(dct_cur_t *c, dsl_clonedup_t *dcl,
    dsl_clonedup_trs_t *rs,
    int sub, const dsl_clonedup_range_t *r, uint64_t nr,
    boolean_t base)
{
	memset(c, 0, sizeof (*c));
	c->cu_dcl = dcl;
	c->cu_rs = rs;
	c->cu_sub = sub;
	c->cu_r = r;
	c->cu_nr = nr;
	c->cu_base = base;
}

static void
dct_cur_close(dct_cur_t *c)
{
	for (int l = 0; l < DCT_NLEVEL; l++) {
		dct_rd_close(c->cu_rd[l]);
		c->cu_rd[l] = NULL;
		c->cu_have[l] = B_FALSE;
	}
	c->cu_open = B_FALSE;
}

static void
dct_cur_fini(dct_cur_t *c)
{
	dct_cur_close(c);
	for (uint_t i = 0; i < c->cu_nlb; i++)
		dct_rd_close(c->cu_lb[i].lb_rd);
	if (c->cu_lb != NULL)
		kmem_free(c->cu_lb,
		    DCT_LOG_SLOTS * sizeof (dct_lb_t));
	c->cu_lb = NULL;
	c->cu_nlb = 0;
}

static void
dct_cur_adv(dct_cur_t *c, int l)
{
	const dsl_clonedup_range_t *r = &c->cu_r[c->cu_ri];
	dsl_clonedup_tent_t e;

	c->cu_have[l] = B_FALSE;
	while (c->cu_rd[l] != NULL && dct_rd_next(c->cu_rd[l], &e)) {
		if ((e.dte_w[2] & ~DCT_W2_DISK) != 0 ||
		    !dct_in(DCT_KEY(&e), r->dcr_lo, r->dcr_bits) ||
		    (l == DCT_BASE && (e.dte_w[2] & DCT_W2_TOMB)) ||
		    (c->cu_any[l] && dct_cmp(&c->cu_last[l], &e) >=
		    0)) {
			DCL_BUMP(c->cu_dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		c->cu_last[l] = e;
		c->cu_any[l] = B_TRUE;
		c->cu_head[l] = e;
		c->cu_have[l] = B_TRUE;
		return;
	}
}

static int dct_rd_seek(dct_rd_t *rd, uint64_t fence, uint64_t key);

/*
 * Read only the blocks of a record's segment that can hold keys of
 * the cursor's span.  The block found for the key after the span is
 * the last one read.  A fence that cannot be read narrows nothing,
 * so the whole segment is read.  A fence block the reader fails to
 * read counts as damage, see dct_bad_add(), so TABLE's merge stops
 * and a fold fails there as at an entry block.  One that the reader
 * listed before counts nothing.
 */
static void
dct_cur_narrow(dct_cur_t *c, dct_rd_t *rd, uint64_t fence)
{
	if (!c->cu_span || fence == 0)
		return;
	if (c->cu_hi != UINT64_MAX &&
	    dct_rd_seek(rd, fence, c->cu_hi + 1) == 0) {
		rd->rd_count = MIN(rd->rd_count, rd->rd_next +
		    DCT_PER_BLK);
	}
	(void) dct_rd_seek(rd, fence, c->cu_lo);
}

static void
dct_cur_open(dct_cur_t *c)
{
	const dsl_clonedup_range_t *r = &c->cu_r[c->cu_ri];

	for (int l = 0; l < DCT_NLEVEL; l++) {
		const dsl_clonedup_tlevel_t *v =
		    &r->dcr_lv[c->cu_sub][l];

		c->cu_any[l] = B_FALSE;
		if ((l == DCT_BASE && !c->cu_base) || v->dtv_seg ==
		    0 || v->dtv_count == 0)
			continue;
		c->cu_rd[l] = dct_rd_open(c->cu_dcl, c->cu_rs,
		    c->cu_sub, v->dtv_seg, v->dtv_count);
		dct_cur_narrow(c, c->cu_rd[l], v->dtv_fence);
		dct_cur_adv(c, l);
	}
	c->cu_open = B_TRUE;
}

static boolean_t
dct_cur_rnext(dct_cur_t *c, dct_kv_t *kv)
{
	int c01;

	for (;;) {
		if (!c->cu_open) {
			if (c->cu_ri >= c->cu_nr)
				return (B_FALSE);
			dct_cur_open(c);
		}
		if (c->cu_have[DCT_BASE] || c->cu_have[DCT_OVERLAY])
			break;
		dct_cur_close(c);
		c->cu_ri++;
	}
	memset(kv, 0, sizeof (*kv));
	if (c->cu_have[DCT_BASE] && c->cu_have[DCT_OVERLAY])
		c01 = dct_cmp(&c->cu_head[DCT_BASE],
		    &c->cu_head[DCT_OVERLAY]);
	else
		c01 = c->cu_have[DCT_BASE] ? -1 : 1;
	if (c01 <= 0) {
		kv->kv_base = c->cu_head[DCT_BASE];
		kv->kv_base_ok = B_TRUE;
		dct_cur_adv(c, DCT_BASE);
	}
	if (c01 >= 0) {
		kv->kv_ovl = c->cu_head[DCT_OVERLAY];
		kv->kv_ovl_ok = B_TRUE;
		dct_cur_adv(c, DCT_OVERLAY);
	}
	if (kv->kv_ovl_ok) {
		kv->kv_fin_ok = !(kv->kv_ovl.dte_w[2] & DCT_W2_TOMB);
		kv->kv_fin = kv->kv_ovl;
	} else {
		kv->kv_fin_ok = B_TRUE;
		kv->kv_fin = kv->kv_base;
	}
	return (B_TRUE);
}

static const dsl_clonedup_tent_t *
dct_kv_key(const dct_kv_t *kv)
{
	if (kv->kv_log_ok)
		return (&kv->kv_log);
	return (kv->kv_ovl_ok ? &kv->kv_ovl : &kv->kv_base);
}

/*
 * The log.  Whether batch b's entry for key counts, with the fold
 * cursor at (fkey, fepoch).  The cursor has folded the keys from the
 * batch's recorded key up to fkey in the same epoch, and every key
 * from the recorded one on, plus those below fkey, one epoch later.
 */
static boolean_t
dct_vis(const dsl_clonedup_tbatch_t *b, uint64_t fkey,
    uint64_t fepoch,
    uint64_t key)
{
	if (fepoch == b->dtg_epoch)
		return (key < b->dtg_key || key >= fkey);
	if (fepoch == b->dtg_epoch + 1)
		return (key >= fkey && key < b->dtg_key);
	return (B_FALSE);
}

/* Whether the cursor has passed all of batch b. */
static boolean_t
dct_batch_gone(const dsl_clonedup_tbatch_t *b, uint64_t fkey,
    uint64_t fepoch)
{
	return (fepoch > b->dtg_epoch + 1 || (fepoch == b->dtg_epoch +
	    1 && fkey >= b->dtg_key));
}

/*
 * Read fence key i of the segment rd reads, whose fence object is
 * fence.  The reader keeps one fence block.
 */
static int
dct_fence_key(dct_rd_t *rd, uint64_t fence, uint64_t i, uint64_t *kp)
{
	objset_t *mos = rd->rd_dcl->dcl_dp->dp_meta_objset;
	uint64_t per = DCT_BLKSZ / sizeof (uint64_t);
	uint64_t nblk = howmany(rd->rd_count, DCT_PER_BLK);
	uint64_t fb = i / per;

	if (rd->rd_fobj != fence || rd->rd_fblk != fb) {
		uint64_t n = MIN(per, nblk - fb * per);

		if (dct_bad_has(rd->rd_rs, fence, fb)) {
			dct_bad_add(rd->rd_dcl, rd->rd_rs, rd->rd_sub,
			    fence, fb, B_FALSE);
			return (SET_ERROR(EIO));
		}
		if (rd->rd_fbuf == NULL) {
			rd->rd_fbuf = vmem_alloc(DCT_BLKSZ, KM_SLEEP);
			dct_rs_mem(rd->rd_dcl, rd->rd_rs, DCT_BLKSZ);
		}
		rd->rd_fblk = UINT64_MAX;
		if (dmu_read(mos, fence, fb * DCT_BLKSZ, n *
		    sizeof (uint64_t), rd->rd_fbuf,
		    DMU_READ_NO_PREFETCH) != 0) {
			/* damage, see dct_bad_add() */
			dct_bad_add(rd->rd_dcl, rd->rd_rs, rd->rd_sub,
			    fence, fb, B_FALSE);
			return (SET_ERROR(EIO));
		}
		rd->rd_rs->trs_bytes += DCT_BLKSZ;
		rd->rd_fobj = fence;
		rd->rd_fblk = fb;
		rd->rd_fn = n;
	}
	if (i - fb * per >= rd->rd_fn)
		return (SET_ERROR(EINVAL));
	*kp = rd->rd_fbuf[i - fb * per];
	return (0);
}

/*
 * Move rd to the first block of its segment that can hold key: the
 * one before the first block whose first key is not below key.  A
 * fence that cannot be read leaves rd at the segment's start, and
 * says so.
 */
static int
dct_rd_seek(dct_rd_t *rd, uint64_t fence, uint64_t key)
{
	uint64_t nblk = howmany(rd->rd_count, DCT_PER_BLK);
	uint64_t lo = 0;
	uint64_t hi = nblk;
	uint64_t k;
	int err;

	rd->rd_next = 0;
	if (fence == 0 || nblk <= 1 || key == 0)
		return (0);
	while (lo < hi) {
		uint64_t mid = lo + (hi - lo) / 2;

		if ((err = dct_fence_key(rd, fence, mid, &k)) != 0)
			return (err);
		if (k < key)
			lo = mid + 1;
		else
			hi = mid;
	}
	rd->rd_next = (lo == 0 ? 0 : lo - 1) * DCT_PER_BLK;
	return (0);
}

static void
dct_lb_adv(dct_cur_t *c, dct_lb_t *lb)
{
	dsl_clonedup_tent_t e;

	lb->lb_have = B_FALSE;
	while (lb->lb_rd != NULL && dct_rd_next(lb->lb_rd, &e)) {
		if ((e.dte_w[2] & ~DCT_W2_DISK) != 0 ||
		    (lb->lb_any && dct_cmp(&lb->lb_last, &e) >= 0)) {
			DCL_BUMP(c->cu_dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		lb->lb_last = e;
		lb->lb_any = B_TRUE;
		if (DCT_KEY(&e) < c->cu_lo)
			continue;
		if (DCT_KEY(&e) > c->cu_hi)
			return;
		if (!dct_vis(&lb->lb_b, c->cu_fkey, c->cu_fepoch,
		    DCT_KEY(&e)))
			continue;
		lb->lb_head = e;
		lb->lb_have = B_TRUE;
		return;
	}
}

/*
 * A batch's reader seeks once, so its fence block goes after the
 * seek, and a cursor holds one block for each batch.
 */
static void
dct_rd_fence_drop(dct_rd_t *rd)
{
	if (rd->rd_fbuf == NULL)
		return;
	vmem_free(rd->rd_fbuf, DCT_BLKSZ);
	dct_rs_mem(rd->rd_dcl, rd->rd_rs, -(int64_t)DCT_BLKSZ);
	rd->rd_fbuf = NULL;
	rd->rd_fobj = 0;
	rd->rd_fblk = UINT64_MAX;
	rd->rd_fn = 0;
}

/*
 * Add the log to a cursor: the batches of b[], oldest first, over
 * the keys from lo to hi, with the fold cursor at (fkey, fepoch).
 */
static void
dct_cur_log(dct_cur_t *c, const dsl_clonedup_tbatch_t *b, uint_t nb,
    uint64_t fkey, uint64_t fepoch, uint64_t lo, uint64_t hi)
{
	c->cu_span = B_TRUE;
	c->cu_lo = lo;
	c->cu_hi = hi;
	c->cu_fkey = fkey;
	c->cu_fepoch = fepoch;
	if (nb == 0)
		return;
	c->cu_lb = kmem_zalloc(DCT_LOG_SLOTS * sizeof (dct_lb_t),
	    KM_SLEEP);
	for (uint_t i = nb; i-- > 0 && c->cu_nlb < DCT_LOG_SLOTS; ) {
		dct_lb_t *lb = &c->cu_lb[c->cu_nlb];

		if (b[i].dtg_seg == 0 || b[i].dtg_count == 0 ||
		    dct_batch_gone(&b[i], fkey, fepoch))
			continue;
		lb->lb_b = b[i];
		lb->lb_rd = dct_rd_open_n(c->cu_dcl, c->cu_rs,
		    c->cu_sub,
		    b[i].dtg_seg, b[i].dtg_count, 1);
		(void) dct_rd_seek(lb->lb_rd, b[i].dtg_fence, lo);
		dct_rd_fence_drop(lb->lb_rd);
		c->cu_nlb++;
		dct_lb_adv(c, lb);
	}
}

/*
 * Whether e is born past the cut of its lineage, in the window of the
 * run that indexes it.  A tombstone is not.
 */
static boolean_t
dct_late(dct_cutf_t cutf, void *arg, const dsl_clonedup_tent_t *e)
{
	return (!(e->dte_w[2] & DCT_W2_TOMB) &&
	    DCT_LBIRTH(e) > cutf(arg, DCT_LINEAGE(e)));
}

/* e is kv_old when no newer entry is at or before its cut. */
static void
dct_kv_old(dct_cutf_t cutf, void *arg, dct_kv_t *kv,
    const dsl_clonedup_tent_t *e)
{
	if (cutf == NULL || kv->kv_old_ok || dct_late(cutf, arg, e))
		return;
	kv->kv_old = *e;
	kv->kv_old_ok = B_TRUE;
}

/*
 * The cut of a lineage outside a run, the txg the next default run
 * indexes it from: base, the lower of dclp_last_txg and "current",
 * lowered to dlp_from when DLP_F_FROM is set.
 */
static uint64_t
dct_ocut(uint64_t base, const dsl_clonedup_tlin_phys_t *ph)
{
	if (ph->dlp_flags & DLP_F_FROM)
		return (MIN(base, ph->dlp_from));
	return (base);
}

/* The base of dct_ocut(), or the error of a failed key read. */
static int
dct_ocut_base(dsl_clonedup_t *dcl, uint64_t root, uint64_t *basep)
{
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t cur;
	uint64_t last;
	int err = 0;

	*basep = 0;
	if (root == 0)
		return (0);
	cur = dct_get(mos, root, DCT_ROOT_CURRENT, &err);
	if (err != 0)
		return (err);
	mutex_enter(&dcl->dcl_lock);
	last = dcl->dcl_phys.dclp_last_txg;
	mutex_exit(&dcl->dcl_lock);
	*basep = MIN(last, cur);
	return (0);
}

/*
 * The next key of the cursor's sub-table.  The newest batch that
 * holds the key wins over the older ones and over the records.  With
 * a cut, kv_old is the newest entry at or before it, the log's
 * batches newest first, then the overlay, then the base.
 */
static boolean_t
dct_cur_next(dct_cur_t *c, dct_kv_t *kv)
{
	const dsl_clonedup_tent_t *lk = NULL;
	dsl_clonedup_tent_t key;
	int cmp;

	if (!c->cu_rhave && !c->cu_rdone) {
		c->cu_rhave = dct_cur_rnext(c, &c->cu_rkv);
		c->cu_rdone = !c->cu_rhave;
	}
	for (uint_t i = 0; i < c->cu_nlb; i++) {
		dct_lb_t *lb = &c->cu_lb[i];

		if (lb->lb_have && (lk == NULL ||
		    dct_cmp(&lb->lb_head, lk) < 0))
			lk = &lb->lb_head;
	}
	if (!c->cu_rhave && lk == NULL)
		return (B_FALSE);
	if (!c->cu_rhave)
		cmp = 1;
	else if (lk == NULL)
		cmp = -1;
	else
		cmp = dct_cmp(dct_kv_key(&c->cu_rkv), lk);
	memset(kv, 0, sizeof (*kv));
	if (cmp <= 0) {
		*kv = c->cu_rkv;
		c->cu_rhave = B_FALSE;
	}
	if (cmp < 0)
		goto old;
	key = *lk;
	for (uint_t i = 0; i < c->cu_nlb; i++) {
		dct_lb_t *lb = &c->cu_lb[i];

		if (!lb->lb_have || dct_cmp(&lb->lb_head, &key) != 0)
			continue;
		if (!kv->kv_log_ok) {
			kv->kv_log = lb->lb_head;
			kv->kv_log_ok = B_TRUE;
		}
		dct_kv_old(c->cu_cutf, c->cu_cuta, kv, &lb->lb_head);
		dct_lb_adv(c, lb);
	}
	kv->kv_fin = kv->kv_log;
	kv->kv_fin_ok = !(kv->kv_log.dte_w[2] & DCT_W2_TOMB);
old:
	if (kv->kv_ovl_ok)
		dct_kv_old(c->cu_cutf, c->cu_cuta, kv, &kv->kv_ovl);
	if (kv->kv_base_ok)
		dct_kv_old(c->cu_cutf, c->cu_cuta, kv, &kv->kv_base);
	return (B_TRUE);
}

/*
 * A reader's snapshot of the table: the root's counts, the range
 * records and the log, read under the config lock, so no install
 * comes in between.  A pinned view keeps every object it names.
 */
struct dsl_clonedup_tview {
	dsl_clonedup_t	*v_dcl;
	uint64_t	v_epoch;
	uint64_t	v_gen;
	boolean_t	v_pinned;
	hrtime_t	v_time;
	uint64_t	v_root;
	dsl_clonedup_range_t *v_r;
	uint64_t	v_nr;
	uint64_t	v_rcap;
	/* each sub-table's batches, oldest first */
	dsl_clonedup_tbatch_t v_log[DCT_NSUB][DCT_LOG_SLOTS];
	uint_t		v_nlog[DCT_NSUB];
	uint64_t	v_nbatch;	/* records, gone ones too */
	/* batches the cursor has passed, for a write to drop */
	dsl_clonedup_tbatch_t v_gone[DCT_LOG_SLOTS];
	uint_t		v_ngone;
	uint64_t	v_fkey;
	uint64_t	v_fepoch;
	uint64_t	v_logseq;
	uint64_t	v_ent[DCT_NSUB];
	uint64_t	v_logent[DCT_NSUB];
	uint64_t	v_base;		/* base entries of both */
	uint64_t	v_dict;
	uint64_t	v_nlin;
	uint64_t	v_scope;
	uint64_t	v_rgen;		/* dtb_rgen it read */
	uint64_t	v_lgen;		/* and dtb_lgen */
};

static void dct_inputs(const dsl_clonedup_range_t *r, uint64_t n,
    uint64_t lo, uint64_t bits, uint64_t *firstp, uint64_t *countp);
static uint64_t dct_shr(uint64_t v, uint64_t sh);
static boolean_t dct_epoch_ok(dsl_clonedup_tbl_t *tb, uint64_t epoch);
static boolean_t dct_comeback(dsl_clonedup_t *dcl, zthr_t *zthr);

static int
dct_batch_compare(const void *a, const void *b)
{
	return (TREE_CMP(((const dsl_clonedup_tbatch_t *)a)->dtg_seq,
	    ((const dsl_clonedup_tbatch_t *)b)->dtg_seq));
}

static void
dct_batch_name(uint64_t seq, char *buf, size_t len)
{
	(void) snprintf(buf, len, "%016llx", (u_longlong_t)seq);
}

static boolean_t
dct_batch_valid(const dsl_clonedup_tbatch_t *b)
{
	return (b->dtg_sub < DCT_NSUB && b->dtg_seg != 0 &&
	    b->dtg_fence != 0);
}

/*
 * Read the log ZAP into v.  A sub-table keeps its DCT_LOG_SLOTS
 * newest batches, and a record that does not parse is damage.  A
 * record that does not read fails the read.
 */
static int
dct_log_read(dsl_clonedup_t *dcl, uint64_t lobj,
    dsl_clonedup_tview_t *v)
{
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	dsl_clonedup_tbatch_t *all = NULL;
	uint64_t n = 0;
	uint64_t cap = 0;
	zap_cursor_t zc;
	zap_attribute_t *za;
	int err;

	if (lobj == 0)
		return (0);
	if ((err = dct_zap_there(mos, lobj)) != 0)
		return (err);
	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, mos, lobj);
	    (err = zap_cursor_retrieve(&zc, za)) == 0;
	    zap_cursor_advance(&zc)) {
		if (n == cap) {
			uint64_t ncap = MAX(16, cap * 2);
			dsl_clonedup_tbatch_t *na = kmem_alloc(ncap *
			    sizeof (*na), KM_SLEEP);

			if (all != NULL) {
				memcpy(na, all, n * sizeof (*na));
				kmem_free(all, cap * sizeof (*all));
			}
			all = na;
			cap = ncap;
		}
		if (za->za_integer_length != sizeof (uint64_t) ||
		    za->za_num_integers != DCT_BATCH_WORDS) {
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		/* the cursor named it, so ENOENT is damage here */
		err = zap_lookup(mos, lobj, za->za_name,
		    sizeof (uint64_t), DCT_BATCH_WORDS, &all[n]);
		if (err == ENOENT)
			err = SET_ERROR(EINVAL);
		if (err != 0)
			break;
		if (!dct_batch_valid(&all[n])) {
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		n++;
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
	if (err == ENOENT)
		err = 0;
	if (n > 1)
		qsort(all, n, sizeof (*all), dct_batch_compare);
	v->v_nbatch = n;
	for (uint64_t i = n; err == 0 && i-- > 0; ) {
		int s = all[i].dtg_sub;

		if (dct_batch_gone(&all[i], v->v_fkey, v->v_fepoch)) {
			if (v->v_ngone < DCT_LOG_SLOTS)
				v->v_gone[v->v_ngone++] = all[i];
			continue;
		}
		if (v->v_nlog[s] == DCT_LOG_SLOTS) {
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		v->v_log[s][v->v_nlog[s]++] = all[i];
		v->v_logent[s] += all[i].dtg_count;
	}
	/* newest first so far, so turn each around */
	for (int s = 0; s < DCT_NSUB; s++) {
		dsl_clonedup_tbatch_t *l = v->v_log[s];
		uint_t nl = v->v_nlog[s];

		for (uint_t i = 0; i < nl / 2; i++) {
			dsl_clonedup_tbatch_t t = l[i];

			l[i] = l[nl - 1 - i];
			l[nl - 1 - i] = t;
		}
	}
	if (all != NULL)
		kmem_free(all, cap * sizeof (*all));
	return (err);
}

static void
dct_view_free(dsl_clonedup_tview_t *v)
{
	if (v->v_pinned)
		dct_unpin(v->v_dcl->dcl_tbl, v->v_gen);
	v->v_pinned = B_FALSE;
	dct_ranges_free(v->v_r, v->v_rcap);
	v->v_r = NULL;
	v->v_nr = v->v_rcap = 0;
}

/*
 * Read the view.  ENOENT means the pool has no table this code reads,
 * or one being discarded.  Any other error means the table does not
 * read, which counts in table_damaged unless the phase zthr is in
 * comes back to it, see dct_comeback().
 */
static int
dct_view_read(dsl_clonedup_t *dcl, dsl_clonedup_tview_t *v,
    boolean_t pin, zthr_t *zthr)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t f[2] = { 0, 0 };
	uint64_t gen;
	uint64_t robj;
	uint64_t lobj;
	int err;

	memset(v, 0, sizeof (*v));
	v->v_dcl = dcl;
	v->v_time = gethrtime();
	mutex_enter(&tb->dtb_lock);
	v->v_epoch = tb->dtb_epoch;
	mutex_exit(&tb->dtb_lock);
	dsl_pool_config_enter(dp, FTAG);
	err = dct_root_v(dcl, mos, &v->v_root);
	if (err == ENOTSUP || err == EINVAL)
		err = SET_ERROR(ENOENT);
	if (err == 0 && dct_get(mos, v->v_root, DCT_ROOT_DISCARD,
	    &err) != 0)
		err = SET_ERROR(ENOENT);
	if (err == 0 && !tb->dtb_gen_ok) {
		gen = dct_get(mos, v->v_root, DCT_ROOT_GEN, &err);
		if (err == 0)
			dct_gen_set(tb, gen);
	}
	if (err != 0) {
		dsl_pool_config_exit(dp, FTAG);
		goto out;
	}
	if (pin) {
		v->v_gen = dct_pin(tb);
		v->v_pinned = B_TRUE;
	} else {
		mutex_enter(&tb->dtb_lock);
		v->v_gen = tb->dtb_gen;
		mutex_exit(&tb->dtb_lock);
	}
	/* the config lock keeps the records and the count together */
	mutex_enter(&tb->dtb_lock);
	v->v_rgen = tb->dtb_rgen;
	v->v_lgen = tb->dtb_lgen;
	mutex_exit(&tb->dtb_lock);
	err = zap_lookup(mos, v->v_root, DCT_ROOT_FOLD,
	    sizeof (uint64_t), 2, f);
	if (err == 0) {
		v->v_fkey = f[0];
		v->v_fepoch = f[1];
	} else if (err == ENOENT) {
		err = 0;
	}
	v->v_logseq = dct_get(mos, v->v_root, DCT_ROOT_LOGSEQ, &err);
	v->v_dict = dct_get(mos, v->v_root, DCT_ROOT_DICT, &err);
	v->v_nlin = dct_get(mos, v->v_root, DCT_ROOT_LINEAGES, &err);
	v->v_scope = dct_get(mos, v->v_root, DCT_ROOT_SCOPE, &err);
	dct_entries_get(mos, v->v_root, v->v_ent, &err);
	robj = dct_get(mos, v->v_root, DCT_ROOT_RANGES, &err);
	lobj = dct_get(mos, v->v_root, DCT_ROOT_LOG, &err);
	if (err == 0 && robj != 0)
		err = dct_ranges_read(dcl, robj, &v->v_r, &v->v_nr,
		    &v->v_rcap);
	if (err == 0)
		err = dct_log_read(dcl, lobj, v);
	dsl_pool_config_exit(dp, FTAG);
	for (uint64_t i = 0; i < v->v_nr; i++) {
		for (int s = 0; s < DCT_NSUB; s++) {
			const dsl_clonedup_tlevel_t *lv =
			    &v->v_r[i].dcr_lv[s][DCT_BASE];

			v->v_base += lv->dtv_count;
		}
	}
out:
	if (err != 0) {
		if (err != ENOENT && !dct_comeback(dcl, zthr))
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
		dct_view_free(v);
	}
	return (err);
}

/* The record that holds key, or NULL. */
static const dsl_clonedup_range_t *
dct_view_range(const dsl_clonedup_tview_t *v, uint64_t key)
{
	uint64_t lo = 0;
	uint64_t hi = v->v_nr;

	while (lo < hi) {
		uint64_t mid = lo + (hi - lo) / 2;

		if (v->v_r[mid].dcr_lo <= key)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo == 0 || !dct_in(key, v->v_r[lo - 1].dcr_lo,
	    v->v_r[lo - 1].dcr_bits))
		return (NULL);
	return (&v->v_r[lo - 1]);
}

uint64_t
dsl_clonedup_tprop16(uint64_t prop)
{
	return (dct_prop16(prop));
}

int
dsl_clonedup_tview_open(dsl_clonedup_t *dcl,
    dsl_clonedup_tview_t **vp)
{
	dsl_clonedup_tview_t *v;
	int err;

	*vp = NULL;
	if (dcl == NULL || dcl->dcl_tbl == NULL)
		return (SET_ERROR(ENOENT));
	v = kmem_alloc(sizeof (*v), KM_SLEEP);
	err = dct_view_read(dcl, v, B_TRUE, NULL);
	if (err != 0) {
		kmem_free(v, sizeof (*v));
		return (err);
	}
	*vp = v;
	return (0);
}

void
dsl_clonedup_tview_close(dsl_clonedup_tview_t *v)
{
	if (v == NULL)
		return;
	dct_view_free(v);
	kmem_free(v, sizeof (*v));
}

/*
 * Whether a view should be read again: a discard came, or it has
 * been held a second.  A newer generation alone does not make it
 * wrong, but the objects it pins wait for it.
 */
boolean_t
dsl_clonedup_tview_stale(dsl_clonedup_tview_t *v)
{
	dsl_clonedup_tbl_t *tb = v->v_dcl->dcl_tbl;
	boolean_t stale;

	mutex_enter(&tb->dtb_lock);
	stale = tb->dtb_epoch != v->v_epoch || (tb->dtb_gen !=
	    v->v_gen && gethrtime() - v->v_time > SEC2NSEC(1));
	mutex_exit(&tb->dtb_lock);
	return (stale);
}

/*
 * A reader that may sit idle between lookups, such as a send stalled
 * on its pipe, lets its pin go and keeps what it read.  It takes the
 * pin back only while no install has come since the view was read:
 * every install bumps the generation before it retires, so nothing
 * the view names can have been retired.  B_FALSE means read a new
 * view.
 */
void
dsl_clonedup_tview_unpin(dsl_clonedup_tview_t *v)
{
	if (v == NULL || !v->v_pinned)
		return;
	dct_unpin(v->v_dcl->dcl_tbl, v->v_gen);
	v->v_pinned = B_FALSE;
}

boolean_t
dsl_clonedup_tview_repin(dsl_clonedup_tview_t *v)
{
	dsl_clonedup_tbl_t *tb = v->v_dcl->dcl_tbl;
	dsl_clonedup_tpin_t *np;
	dsl_clonedup_tpin_t *p;
	boolean_t ok;

	if (v->v_pinned)
		return (B_TRUE);
	np = kmem_zalloc(sizeof (*np), KM_SLEEP);
	mutex_enter(&tb->dtb_lock);
	ok = tb->dtb_epoch == v->v_epoch && tb->dtb_gen == v->v_gen;
	if (ok) {
		for (p = list_head(&tb->dtb_pins); p != NULL;
		    p = list_next(&tb->dtb_pins, p)) {
			if (p->dtp_gen == v->v_gen)
				break;
		}
		if (p == NULL) {
			p = np;
			np = NULL;
			p->dtp_gen = v->v_gen;
			list_insert_tail(&tb->dtb_pins, p);
		}
		p->dtp_count++;
		v->v_pinned = B_TRUE;
	}
	mutex_exit(&tb->dtb_lock);
	if (np != NULL)
		kmem_free(np, sizeof (*np));
	return (ok);
}

/* What a reader finds in sub, the log counted as all new. */
uint64_t
dsl_clonedup_tview_entries(const dsl_clonedup_tview_t *v, int sub)
{
	return (v->v_ent[sub] + v->v_logent[sub]);
}

/* Blocks a point lookup in sub reads at most: two and the log. */
uint64_t
dsl_clonedup_tview_levels(const dsl_clonedup_tview_t *v, int sub)
{
	return (2 + v->v_nlog[sub]);
}

boolean_t
dsl_clonedup_tview_all(const dsl_clonedup_tview_t *v)
{
	return (v->v_scope != 0 || v->v_ent[DCT_UNSHARED] != 0 ||
	    v->v_nlog[DCT_UNSHARED] != 0);
}

/* Bytes of sub over the keys of (lo, bits), from the counts. */
uint64_t
dsl_clonedup_tview_span_bytes(const dsl_clonedup_tview_t *v, int sub,
    uint64_t lo, uint64_t bits)
{
	uint64_t first;
	uint64_t count;
	uint64_t n = 0;

	dct_inputs(v->v_r, v->v_nr, lo, bits, &first, &count);
	for (uint64_t i = first; i < first + count; i++) {
		const dsl_clonedup_range_t *r = &v->v_r[i];
		uint64_t sh = r->dcr_bits < bits ?
		    bits - r->dcr_bits : 0;

		for (int l = 0; l < DCT_NLEVEL; l++)
			n += dct_shr(r->dcr_lv[sub][l].dtv_count, sh);
	}
	for (uint_t i = 0; i < v->v_nlog[sub]; i++)
		n += dct_shr(v->v_log[sub][i].dtg_count, bits);
	return (n * sizeof (dsl_clonedup_tent_t));
}

int
dsl_clonedup_tview_lineage(dsl_clonedup_tview_t *v, uint64_t lin,
    dsl_clonedup_tlin_phys_t *ph)
{
	objset_t *mos = v->v_dcl->dcl_dp->dp_meta_objset;

	if (v->v_dict == 0 || lin >= v->v_nlin)
		return (SET_ERROR(ENOENT));
	return (dmu_read(mos, v->v_dict, lin * sizeof (*ph),
	    sizeof (*ph), ph, DMU_READ_PREFETCH));
}

/* The live lineage of a head, by a walk of the dictionary. */
int
dsl_clonedup_tview_find_lineage(dsl_clonedup_tview_t *v,
    uint64_t head,
    uint64_t guid, uint64_t *linp)
{
	objset_t *mos = v->v_dcl->dcl_dp->dp_meta_objset;
	uint64_t per = DCT_BLKSZ / sizeof (dsl_clonedup_tlin_phys_t);
	dsl_clonedup_tlin_phys_t *buf;
	int err = SET_ERROR(ENOENT);

	if (v->v_dict == 0)
		return (err);
	buf = vmem_alloc(DCT_BLKSZ, KM_SLEEP);
	for (uint64_t i = 0; i < v->v_nlin &&
	    err == ENOENT; i += per) {
		uint64_t k = MIN(per, v->v_nlin - i);

		if (dmu_read(mos, v->v_dict, i * sizeof (*buf),
		    k * sizeof (*buf), buf, DMU_READ_PREFETCH) != 0) {
			err = SET_ERROR(EIO);
			break;
		}
		for (uint64_t j = 0; j < k; j++) {
			if (buf[j].dlp_head == head &&
			    buf[j].dlp_guid ==
			    guid &&
			    !(buf[j].dlp_flags & DLP_F_DEAD)) {
				*linp = i + j;
				err = 0;
				break;
			}
		}
	}
	vmem_free(buf, DCT_BLKSZ);
	return (err);
}

/* The dictionary's object and count, for a reader without a view. */
uint64_t
dsl_clonedup_tview_dict(const dsl_clonedup_tview_t *v,
    uint64_t *nlinp)
{
	*nlinp = v->v_nlin;
	return (v->v_dict);
}

uint64_t
dsl_clonedup_tview_epoch(const dsl_clonedup_tview_t *v)
{
	return (v->v_epoch);
}

/*
 * Point lookups.  A lookup reads one block of each level that can
 * hold the key, found through its fence, the newest batch first.
 */
struct dsl_clonedup_tlk {
	dsl_clonedup_t	*lk_dcl;
	dsl_clonedup_trs_t *lk_rs;
	dct_rd_t	*lk_rd;
};

dsl_clonedup_tlk_t *
dsl_clonedup_tlk_create(dsl_clonedup_t *dcl, dsl_clonedup_trs_t *rs)
{
	dsl_clonedup_tlk_t *lk = kmem_zalloc(sizeof (*lk), KM_SLEEP);

	lk->lk_dcl = dcl;
	lk->lk_rs = rs;
	lk->lk_rd = dct_rd_open_n(dcl, rs, -1, 0, 0, 1);
	return (lk);
}

void
dsl_clonedup_tlk_destroy(dsl_clonedup_tlk_t *lk)
{
	if (lk == NULL)
		return;
	dct_rd_close(lk->lk_rd);
	kmem_free(lk, sizeof (*lk));
}

/* Find (key, prop16) in one segment.  A tombstone counts as found. */
static int
dct_seg_find(dsl_clonedup_tlk_t *lk, int sub, uint64_t seg,
    uint64_t fence, uint64_t count, uint64_t key, uint64_t p16,
    dsl_clonedup_tent_t *e)
{
	dct_rd_t *rd = lk->lk_rd;
	dsl_clonedup_tent_t x;
	dsl_clonedup_tent_t last;
	boolean_t any = B_FALSE;

	if (seg == 0 || count == 0)
		return (SET_ERROR(ENOENT));
	dct_rd_retarget(rd, sub, seg, count);
	(void) dct_rd_seek(rd, fence, key);
	while (dct_rd_next(rd, &x)) {
		if ((x.dte_w[2] & ~DCT_W2_DISK) != 0 || (any &&
		    dct_cmp(&last, &x) >= 0)) {
			DCL_BUMP(lk->lk_dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		last = x;
		any = B_TRUE;
		if (DCT_KEY(&x) < key || (DCT_KEY(&x) == key &&
		    DCT_PROP16(&x) < p16))
			continue;
		if (DCT_KEY(&x) > key || DCT_PROP16(&x) > p16)
			break;
		*e = x;
		return (0);
	}
	return (SET_ERROR(ENOENT));
}

/*
 * Look (key, prop16) up in sub.  0 and the entry, or ENOENT for none
 * or a tombstone.
 */
int
dsl_clonedup_tlk_find(dsl_clonedup_tlk_t *lk, dsl_clonedup_tview_t *v,
    int sub, uint64_t key, uint64_t prop16, dsl_clonedup_tent_t *e)
{
	const dsl_clonedup_range_t *r;
	const dsl_clonedup_tlevel_t *lv;

	DCL_BUMP(lk->lk_dcl, DCK_TABLE_LOOKUPS, 1);
	if (lk->lk_rs->trs_abandon[sub])
		return (SET_ERROR(ENOENT));
	for (uint_t i = v->v_nlog[sub]; i-- > 0; ) {
		const dsl_clonedup_tbatch_t *b = &v->v_log[sub][i];

		if (!dct_vis(b, v->v_fkey, v->v_fepoch, key))
			continue;
		if (dct_seg_find(lk, sub, b->dtg_seg, b->dtg_fence,
		    b->dtg_count, key, prop16, e) == 0) {
			return ((e->dte_w[2] & DCT_W2_TOMB) ?
			    SET_ERROR(ENOENT) : 0);
		}
	}
	if ((r = dct_view_range(v, key)) == NULL)
		return (SET_ERROR(ENOENT));
	lv = &r->dcr_lv[sub][DCT_OVERLAY];
	if (dct_seg_find(lk, sub, lv->dtv_seg, lv->dtv_fence,
	    lv->dtv_count, key, prop16, e) == 0)
		return ((e->dte_w[2] & DCT_W2_TOMB) ?
		    SET_ERROR(ENOENT) : 0);
	lv = &r->dcr_lv[sub][DCT_BASE];
	if (dct_seg_find(lk, sub, lv->dtv_seg, lv->dtv_fence,
	    lv->dtv_count, key, prop16, e) == 0 &&
	    !(e->dte_w[2] & DCT_W2_TOMB))
		return (0);
	return (SET_ERROR(ENOENT));
}

/*
 * A walk of one sub-table over the keys of (lo, bits), in key order,
 * with the log on top.
 */
struct dsl_clonedup_titer {
	dct_cur_t	it_cu;
	uint64_t	it_lo;
	uint64_t	it_hi;
};

dsl_clonedup_titer_t *
dsl_clonedup_titer_open(dsl_clonedup_t *dcl, dsl_clonedup_trs_t *rs,
    dsl_clonedup_tview_t *v, int sub, uint64_t lo, uint64_t bits)
{
	dsl_clonedup_titer_t *it = kmem_zalloc(sizeof (*it),
	    KM_SLEEP);
	uint64_t first;
	uint64_t count;

	dct_inputs(v->v_r, v->v_nr, lo, bits, &first, &count);
	it->it_lo = lo;
	it->it_hi = dct_hi(lo, bits);
	dct_cur_init(&it->it_cu, dcl, rs, sub, &v->v_r[first], count,
	    B_TRUE);
	dct_cur_log(&it->it_cu, v->v_log[sub], v->v_nlog[sub],
	    v->v_fkey, v->v_fepoch, lo, dct_hi(lo, bits));
	return (it);
}

boolean_t
dsl_clonedup_titer_next(dsl_clonedup_titer_t *it,
    dsl_clonedup_tent_t *e)
{
	dct_kv_t kv;

	while (dct_cur_next(&it->it_cu, &kv)) {
		if (!kv.kv_fin_ok || DCT_KEY(&kv.kv_fin) < it->it_lo)
			continue;
		if (DCT_KEY(&kv.kv_fin) > it->it_hi)
			return (B_FALSE);
		*e = kv.kv_fin;
		return (B_TRUE);
	}
	return (B_FALSE);
}

void
dsl_clonedup_titer_close(dsl_clonedup_titer_t *it)
{
	if (it == NULL)
		return;
	dct_cur_fini(&it->it_cu);
	kmem_free(it, sizeof (*it));
}

/*
 * In-core copies of the shared sub-table, for sends.  A send shares a
 * ready copy of the current generation, and at most two exist.  A
 * copy pins its generation only while it loads, and its bytes count
 * in dtb_mem_ext, inside the share of sends and receives.
 */
struct dsl_clonedup_tcopy {
	list_node_t	dc_node;
	uint64_t	dc_gen;
	uint64_t	dc_epoch;
	uint64_t	dc_refs;
	boolean_t	dc_ready;
	uint64_t	dc_n;
	uint64_t	dc_cap;
	dsl_clonedup_tent_t *dc_ents;
};

dsl_clonedup_tcopy_t *
dsl_clonedup_tcopy_hold(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb;
	dsl_clonedup_tcopy_t *c;

	if (dcl == NULL || (tb = dcl->dcl_tbl) == NULL)
		return (NULL);
	mutex_enter(&tb->dtb_lock);
	for (c = list_head(&tb->dtb_copies); c != NULL;
	    c = list_next(&tb->dtb_copies, c)) {
		if (c->dc_ready && tb->dtb_gen_ok &&
		    c->dc_gen == tb->dtb_gen &&
		    c->dc_epoch == tb->dtb_epoch) {
			c->dc_refs++;
			break;
		}
	}
	mutex_exit(&tb->dtb_lock);
	return (c);
}

uint_t
dsl_clonedup_tcopy_count(dsl_clonedup_t *dcl)
{
	uint_t n;

	if (dcl == NULL || dcl->dcl_tbl == NULL)
		return (0);
	mutex_enter(&dcl->dcl_tbl->dtb_lock);
	n = dcl->dcl_tbl->dtb_ncopies;
	mutex_exit(&dcl->dcl_tbl->dtb_lock);
	return (n);
}

static void
dct_copy_free(dsl_clonedup_t *dcl, dsl_clonedup_tcopy_t *c)
{
	if (c->dc_ents != NULL) {
		vmem_free(c->dc_ents,
		    c->dc_cap * sizeof (*c->dc_ents));
		dsl_clonedup_table_mem(dcl,
		    -(int64_t)(c->dc_cap * sizeof (*c->dc_ents)));
	}
	kmem_free(c, sizeof (*c));
}

void
dsl_clonedup_tcopy_rele(dsl_clonedup_t *dcl, dsl_clonedup_tcopy_t *c)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	boolean_t last;

	if (c == NULL)
		return;
	mutex_enter(&tb->dtb_lock);
	last = --c->dc_refs == 0;
	if (last) {
		list_remove(&tb->dtb_copies, c);
		tb->dtb_ncopies--;
	}
	mutex_exit(&tb->dtb_lock);
	if (last)
		dct_copy_free(dcl, c);
}

/*
 * Read the whole shared sub-table into a new copy, in key order.
 * NULL if two copies exist already, the copy would pass max bytes, or
 * the table went away.
 */
dsl_clonedup_tcopy_t *
dsl_clonedup_tcopy_load(dsl_clonedup_t *dcl, dsl_clonedup_trs_t *rs,
    uint64_t max)
{
	dsl_clonedup_tbl_t *tb;
	dsl_clonedup_tcopy_t *c;
	dsl_clonedup_tview_t *v;
	dsl_clonedup_titer_t *it;
	dsl_clonedup_tent_t e;
	boolean_t ok = B_TRUE;
	uint64_t want = 1024;
	uint64_t n = 0;

	if (dcl == NULL || (tb = dcl->dcl_tbl) == NULL)
		return (NULL);
	c = kmem_zalloc(sizeof (*c), KM_SLEEP);
	c->dc_refs = 1;
	mutex_enter(&tb->dtb_lock);
	if (tb->dtb_ncopies >= 2) {
		mutex_exit(&tb->dtb_lock);
		kmem_free(c, sizeof (*c));
		return (NULL);
	}
	c->dc_epoch = tb->dtb_epoch;
	list_insert_tail(&tb->dtb_copies, c);
	tb->dtb_ncopies++;
	mutex_exit(&tb->dtb_lock);

	if (dsl_clonedup_tview_open(dcl, &v) != 0) {
		ok = B_FALSE;
		v = NULL;
	} else {
		uint64_t s = dsl_clonedup_tview_entries(v,
		    DCT_SHARED);

		want = MAX(want, s + s / 8);
	}
	it = ok ? dsl_clonedup_titer_open(dcl, rs, v, DCT_SHARED, 0,
	    0) :
	    NULL;
	while (ok && dsl_clonedup_titer_next(it, &e)) {
		if ((++n & 1023) == 0 &&
		    zfs_clonedup_table_delay_ms != 0) {
			zfs_dbgmsg("clonedup: a send's copy waits "
			    "after %llu entries", (u_longlong_t)n);
			for (uint_t ms = 0; ms <
			    zfs_clonedup_table_delay_ms && !issig() &&
			    dct_epoch_ok(tb, c->dc_epoch); ms += 10)
				delay(MAX(1, MSEC_TO_TICK(10)));
		}
		if ((n & 1023) == 0 && (issig() ||
		    !dct_epoch_ok(tb, c->dc_epoch))) {
			ok = B_FALSE;
			break;
		}
		if (c->dc_n == c->dc_cap) {
			/* sized from the counts, which can be off */
			uint64_t ncap = c->dc_cap == 0 ? want :
			    c->dc_cap * 2;
			dsl_clonedup_tent_t *na;

			ncap = MIN(ncap, max / sizeof (*na));
			/*
			 * Both arrays are held during the copy, and
			 * the share may fill after the send chose.
			 */
			if (ncap <= c->dc_cap || ncap * sizeof (*na) >
			    dsl_clonedup_table_mem_left(dcl)) {
				ok = B_FALSE;
				break;
			}
			dsl_clonedup_table_mem(dcl,
			    ncap * sizeof (*na));
			na = vmem_alloc(ncap * sizeof (*na),
			    KM_SLEEP);
			if (c->dc_ents != NULL) {
				memcpy(na, c->dc_ents,
				    c->dc_n * sizeof (*na));
				vmem_free(c->dc_ents,
				    c->dc_cap * sizeof (*na));
				dsl_clonedup_table_mem(dcl, -(int64_t)
				    (c->dc_cap * sizeof (*na)));
			}
			c->dc_ents = na;
			c->dc_cap = ncap;
		}
		c->dc_ents[c->dc_n++] = e;
	}
	dsl_clonedup_titer_close(it);
	if (v != NULL) {
		c->dc_gen = v->v_gen;
		dsl_clonedup_tview_close(v);
	}
	mutex_enter(&tb->dtb_lock);
	if (ok && c->dc_epoch == tb->dtb_epoch) {
		c->dc_ready = B_TRUE;
		mutex_exit(&tb->dtb_lock);
		return (c);
	}
	list_remove(&tb->dtb_copies, c);
	tb->dtb_ncopies--;
	mutex_exit(&tb->dtb_lock);
	dct_copy_free(dcl, c);
	return (NULL);
}

boolean_t
dsl_clonedup_tcopy_find(const dsl_clonedup_tcopy_t *c, uint64_t key,
    uint64_t prop16, dsl_clonedup_tent_t *e)
{
	uint64_t lo = 0;
	uint64_t hi = c->dc_n;

	while (lo < hi) {
		uint64_t mid = lo + (hi - lo) / 2;
		const dsl_clonedup_tent_t *m = &c->dc_ents[mid];

		if (DCT_KEY(m) < key || (DCT_KEY(m) == key &&
		    DCT_PROP16(m) < prop16))
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < c->dc_n && DCT_KEY(&c->dc_ents[lo]) == key &&
	    DCT_PROP16(&c->dc_ents[lo]) == prop16) {
		*e = c->dc_ents[lo];
		return (B_TRUE);
	}
	return (B_FALSE);
}

/*
 * The partition a run works, as a key range.
 */
static void
dct_span(dsl_clonedup_t *dcl, uint64_t *lop, uint64_t *bitsp)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;

	*bitsp = p->dclp_partition_shift;
	*lop = p->dclp_partition_shift == 0 ? 0 :
	    p->dclp_partition << (64 - p->dclp_partition_shift);
}

/*
 * The records of r[] that hold keys of the span.  That is the ones
 * inside it, or the one that holds the whole span.
 */
static void
dct_inputs(const dsl_clonedup_range_t *r, uint64_t n, uint64_t lo,
    uint64_t bits, uint64_t *firstp, uint64_t *countp)
{
	uint64_t hi = dct_hi(lo, bits);
	uint64_t i = 0;

	while (i < n && dct_hi(r[i].dcr_lo, r[i].dcr_bits) < lo)
		i++;
	*firstp = i;
	while (i < n && r[i].dcr_lo <= hi)
		i++;
	*countp = i - *firstp;
}

static uint64_t
dct_shr(uint64_t v, uint64_t sh)
{
	return (sh >= 64 ? 0 : v >> sh);
}

static boolean_t dct_stop(dsl_clonedup_t *dcl, zthr_t *zthr);
static void dct_run_clear(dsl_clonedup_t *dcl);
static void dct_cleanup_sync(void *arg, dmu_tx_t *tx);
static int dct_dispatch(dsl_pool_t *dp, dsl_syncfunc_t *func,
    void *arg, uint64_t *txgp);
static void dct_srt_off(dsl_clonedup_t *dcl, zthr_t *zthr);
static void dct_kf_free(dsl_clonedup_t *dcl);
static int dct_kf_build(dsl_clonedup_t *dcl, zthr_t *zthr);
static boolean_t dct_default_run(dsl_clonedup_t *dcl);
static int dct_prune_room(dsl_clonedup_t *dcl, boolean_t *roomp);
static boolean_t dct_load_back(dsl_clonedup_t *dcl, zthr_t *zthr);

/*
 * LOAD for the count, in the zthr: free what the cut partition kept,
 * with the spill of a MATCH a prune rode, and allocate the counting
 * filter.  The run takes the filter only while it is the run that
 * asked for it: not ended, still active and still in LOAD for the
 * count.  A run that replaced it, such as a -f, would index through
 * a filter that drops every key.  Without a filter each partition
 * matches, and a due prune takes its own walk, whose step builds the
 * dups key filter again.  A restart that counts again comes here at
 * the end of its LOAD, with nothing to free, see dct_load_restart().
 */
static void
dct_load_count(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_filter_t *f;

	dct_part_free(dcl);
	dct_srt_off(dcl, zthr);
	f = dsl_clonedup_count_filter(dcl);
	if (f == NULL)
		dct_kf_free(dcl);
	mutex_enter(&dcl->dcl_lock);
	if (f != NULL && !tw->tw_orphan &&
	    dsl_clonedup_table_active(dcl) && tw->tw_count_next &&
	    dcl->dcl_phys.dclp_phase == POOL_CLONEDUP_LOAD &&
	    dcl->dcl_filter == NULL) {
		dcl->dcl_filter = f;
		f = NULL;
		dsl_clonedup_mem_note(dcl);
	}
	mutex_exit(&dcl->dcl_lock);
	dsl_clonedup_filter_free(f);
}

/*
 * The rest of a restart's LOAD, by the bits dclp_tflags kept, which
 * only a restart starts with.  A due prune whose MERGE has not ended
 * tests its room again, since the test does not survive an import,
 * see dsl_clonedup_table_due().  Without room it waits and does not
 * ride.  A run that counted counts again: the zthr allocates the
 * counting filter, see dct_load_count(), and COUNT and the spill
 * walk come before the partition the run kept.  A run whose view
 * did not read seeds and does neither: its partitions index from
 * txg 0.  A room test that cannot read the table finds no room,
 * unless LOAD comes back, which this returns.
 */
static boolean_t
dct_load_restart(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	boolean_t def = dct_default_run(dcl);
	boolean_t count;
	boolean_t room;
	uint64_t f;

	mutex_enter(&dcl->dcl_lock);
	f = dcl->dcl_phys.dclp_tflags;
	count = dcl->dcl_recount && tw->tw_count_next;
	if (count && !def)
		tw->tw_count_next = B_FALSE;
	mutex_exit(&dcl->dcl_lock);
	if (def && (f & DCLP_TF_DUE) && !(f & DCLP_TF_MERGED)) {
		if (dct_prune_room(dcl, &room) != 0 &&
		    dct_load_back(dcl, zthr))
			return (B_TRUE);
		if (!room) {
			DCL_BUMP(dcl, DCK_TABLE_PRUNES_DEFERRED, 1);
			zfs_dbgmsg("clonedup: %s: after the restart "
			    "the prune waits for room",
			    spa_name(dcl->dcl_dp->dp_spa));
		}
		mutex_enter(&dcl->dcl_lock);
		tw->tw_prune_room = room;
		if (!room)
			dcl->dcl_phys.dclp_tflags &= ~DCLP_TF_RIDING;
		mutex_exit(&dcl->dcl_lock);
	}
	if (count && def)
		dct_load_count(dcl, zthr);
	return (B_FALSE);
}

/*
 * Whether LOAD comes back after its reads, see dct_comeback().  A
 * read that failed for the stop would leave the run without the
 * table, make it seed or mark a live head dead.  LOAD gives back its
 * pin and the dictionary, and the next try reads both again.
 */
static boolean_t
dct_load_back(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);

	if (!dct_comeback(dcl, zthr))
		return (B_FALSE);
	dct_lin_free(dcl);
	dct_unpin(dcl->dcl_tbl, tw->tw_gen);
	tw->tw_gen = 0;
	tw->tw_started = B_FALSE;
	tw->tw_seed = B_FALSE;
	return (B_TRUE);
}

/*
 * The LOAD phase, in the zthr, once at the start of a run, and once
 * more when the run counts, see dct_load_count().  Unless the run is
 * a dry run, objects a cut-short run left on pending go to freeing
 * first.  LOAD then reads the prune and churn record, the dictionary
 * with a check of each head, and the view.  A run that cannot read
 * the record or the dictionary goes without the table.  A run whose
 * view does not read seeds: each partition indexes from txg 0.  A dry
 * run, which writes no table, goes without it then.  A restart then
 * takes up what its flags kept, see dct_load_restart().  When the
 * zthr stops, LOAD comes back after a root or a view that does not
 * read and after the dictionary, see dct_load_back().
 */
static void
dct_load(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tw_t *tw = &tb->dtb_tw;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	dsl_clonedup_tview_t *v;
	uint64_t root;
	uint64_t txg;
	int err;

	if (tw->tw_started && tw->tw_count_next) {
		dct_load_count(dcl, zthr);
		goto out;
	}
	if (tw->tw_started || !dsl_clonedup_table_active(dcl) ||
	    dct_root_v(dcl, mos, &root) != 0) {
		if (dct_comeback(dcl, zthr))
			return;
		goto out;
	}
	tw->tw_gen = dct_pin(tb);
	if (!(dcl->dcl_phys.dclp_flags & DSF_CLONEDUP_DRYRUN))
		(void) dct_dispatch(dp, dct_cleanup_sync, dcl, &txg);
	err = dct_pr_read(mos, root, &tw->tw_pr);
	/* a dry run did not check the takeover list, see run_start */
	if (tw->tw_dry) {
		memset(tw->tw_pr.dpr_tko, 0,
		    sizeof (tw->tw_pr.dpr_tko));
		tw->tw_pr.dpr_tko_bytes = 0;
	}
	if (err == 0)
		err = dct_pr_resolve(dcl, root);
	if (err == 0)
		err = dct_lin_read(dcl, root);
	if (dct_load_back(dcl, zthr))
		return;
	if (err != 0) {
		zfs_dbgmsg("clonedup: %s: LOAD cannot read the "
		    "table's record or dictionary, error %d",
		    spa_name(dp->dp_spa), err);
		DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
		tw->tw_active = B_FALSE;
		goto out;
	}
	tw->tw_started = B_TRUE;
	if (!tw->tw_walks)
		goto out;

	/* the run's own pin keeps what the view names */
	v = kmem_alloc(sizeof (*v), KM_SLEEP);
	if (dct_view_read(dcl, v, B_FALSE, zthr) != 0)
		tw->tw_seed = B_TRUE;
	else
		dct_view_free(v);
	kmem_free(v, sizeof (*v));
	if (tw->tw_seed && dct_load_back(dcl, zthr))
		return;
	/* a dry run cannot seed, so it walks without the table */
	if (tw->tw_seed && tw->tw_dry) {
		zfs_dbgmsg("clonedup: %s: a dry run cannot read the "
		    "table and goes without it",
		    spa_name(dp->dp_spa));
		tw->tw_active = B_FALSE;
		goto out;
	}
	if (dct_load_restart(dcl, zthr))
		return;
out:
	mutex_enter(&dcl->dcl_lock);
	tw->tw_done = B_TRUE;
	mutex_exit(&dcl->dcl_lock);
}

/*
 * The walk.
 */
static int
dct_rank(const dsl_clonedup_tent_t *e)
{
	uint64_t w = e->dte_w[2];

	return (((w & DCT_W2_SNAPHELD) ? 4 : 0) +
	    ((w & DCT_W2_NOGANG) ? 2 : 0) +
	    ((w & DCT_W2_SPECIAL) ? 1 : 0));
}

/*
 * The member rule: a snapshot-held place first, then the one
 * dsl_clonedup_src_serves() would pick, a block that is not a gang
 * block and then one on the special class, then the oldest logical
 * birth.  The rest only makes the choice the same in every walk.
 */
static boolean_t
dct_better(const dsl_clonedup_tent_t *a, const dsl_clonedup_tent_t *b)
{
	int ra = dct_rank(a);
	int rb = dct_rank(b);

	if (ra != rb)
		return (ra > rb);
	if (DCT_LBIRTH(a) != DCT_LBIRTH(b))
		return (DCT_LBIRTH(a) < DCT_LBIRTH(b));
	if (DCT_LINEAGE(a) != DCT_LINEAGE(b))
		return (DCT_LINEAGE(a) < DCT_LINEAGE(b));
	if (DCT_OBJECT(a) != DCT_OBJECT(b))
		return (DCT_OBJECT(a) < DCT_OBJECT(b));
	return (DCT_BLKID(a) < DCT_BLKID(b));
}

/*
 * Keep place e in the partition's spill, or the better of it and
 * the place kept for its key.  A new place that would take the
 * spill past cap bytes, or past one leaf when cap is less, is not
 * kept.  dcl_lock is held.
 */
static void
dct_spill_put(dsl_clonedup_t *dcl, const dsl_clonedup_tent_t *e,
    uint64_t cap)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	zfs_btree_index_t where;
	dsl_clonedup_tent_t *old;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	old = zfs_btree_find(&tw->tw_spill, e, &where);
	if (old != NULL) {
		uint64_t sh = (old->dte_w[2] | e->dte_w[2]) &
		    DCT_W2_SHARED;

		if (dct_better(e, old))
			*old = *e;
		old->dte_w[2] |= sh;
		return;
	}
	if (cap != 0 && (tw->tw_spill.bt_num_nodes +
	    dsl_clonedup_bt_nodes(&tw->tw_spill, &where)) *
	    BTREE_LEAF_SIZE > MAX(cap, BTREE_LEAF_SIZE))
		return;
	zfs_btree_add_idx(&tw->tw_spill, e, &where);
	DCL_BUMP(dcl, DCK_TABLE_SPILLED, 1);
	dct_mem_sync(dcl);
}

/*
 * Keep a place in the partition's spill.  With cap 0 the index
 * splits first when a new place would take it past its cap, as
 * dsl_clonedup_insert() does.  With a cap nothing splits.
 */
static void
dct_spill_add(dsl_clonedup_t *dcl, const dsl_clonedup_tent_t *e,
    uint64_t cap)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;

	mutex_enter(&dcl->dcl_lock);
	while (cap == 0 &&
	    zfs_btree_find(&tw->tw_spill, e, NULL) == NULL &&
	    dsl_clonedup_split_wanted(dcl, DCT_KEY(e),
	    2 * sizeof (*e)) &&
	    p->dclp_partition_shift < DCL_MAX_PARTITION_SHIFT) {
		dsl_clonedup_split(dcl);
		if (dsl_clonedup_partition_of(DCT_KEY(e),
		    p->dclp_partition_shift) != p->dclp_partition) {
			mutex_exit(&dcl->dcl_lock);
			return;
		}
	}
	dct_spill_put(dcl, e, cap);
	mutex_exit(&dcl->dcl_lock);
}

/*
 * A place as an entry.  Values that do not fit the entry, and a
 * logical birth the index could not hold above INT32_MIN, give none.
 */
static boolean_t
dct_place(dsl_clonedup_t *dcl, const blkptr_t *bp,
    const zbookmark_phys_t *zb, uint8_t flags, uint64_t key,
    uint64_t lin, boolean_t snap, boolean_t shared,
    dsl_clonedup_tent_t *e)
{
	uint64_t lbirth = BP_GET_BIRTH(bp);

	if (flags & DCE_F_REMOVED)
		return (B_FALSE);
	if (zb->zb_object > DCT_OBJ_MAX || zb->zb_blkid >
	    DCT_BLKID_MAX || lbirth > DCT_LBIRTH_MAX || lin >
	    DCT_LINEAGE_MAX || dsl_clonedup_bp_lboff(bp) ==
	    DCE_LBOFF_NONE) {
		DCL_BUMP(dcl, DCK_TABLE_NO_ENTRY, 1);
		return (B_FALSE);
	}
	e->dte_w[0] = key;
	e->dte_w[1] = zb->zb_object |
	    (dct_prop16(dsl_clonedup_bp_prop(bp)) << DCT_OBJ_BITS);
	e->dte_w[2] = zb->zb_blkid;
	if (snap)
		e->dte_w[2] |= DCT_W2_SNAPHELD;
	if (shared)
		e->dte_w[2] |= DCT_W2_SHARED;
	if (!DVA_GET_GANG(&bp->blk_dva[0]))
		e->dte_w[2] |= DCT_W2_NOGANG;
	if (flags & DCE_F_SPECIAL)
		e->dte_w[2] |= DCT_W2_SPECIAL;
	e->dte_w[3] = lbirth | (lin << DCT_LBIRTH_BITS);
	return (B_TRUE);
}

/*
 * A singleton's place, from its index entry and the lineage of the
 * dataset the walk found it in, as dct_place() makes one from a
 * pointer.
 */
static boolean_t
dct_place_entry(dsl_clonedup_t *dcl, const dsl_clonedup_entry_t *ie,
    uint64_t lin, dsl_clonedup_tent_t *e)
{
	int64_t lbirth = (int64_t)ie->dce_birth + ie->dce_lboff;

	if (ie->dce_flags & DCE_F_REMOVED)
		return (B_FALSE);
	if (ie->dce_lboff == DCE_LBOFF_NONE || lbirth <= 0 ||
	    (uint64_t)lbirth > DCT_LBIRTH_MAX ||
	    ie->dce_object > DCT_OBJ_MAX ||
	    ie->dce_blkid > DCT_BLKID_MAX || lin > DCT_LINEAGE_MAX) {
		DCL_BUMP(dcl, DCK_TABLE_NO_ENTRY, 1);
		return (B_FALSE);
	}
	e->dte_w[0] = ie->dce_key;
	e->dte_w[1] = ie->dce_object |
	    (dct_prop16(ie->dce_prop) << DCT_OBJ_BITS);
	e->dte_w[2] = ie->dce_blkid;
	if (ie->dce_flags & DCE_F_SNAPHELD)
		e->dte_w[2] |= DCT_W2_SNAPHELD;
	if ((ie->dce_flags & DCE_F_MAYBE_SHARED) &&
	    ie->dce_lboff != 0)
		e->dte_w[2] |= DCT_W2_SHARED;
	if (!DVA_GET_GANG(&ie->dce_dva))
		e->dte_w[2] |= DCT_W2_NOGANG;
	if (ie->dce_flags & DCE_F_SPECIAL)
		e->dte_w[2] |= DCT_W2_SPECIAL;
	e->dte_w[3] = (uint64_t)lbirth | (lin << DCT_LBIRTH_BITS);
	return (B_TRUE);
}

/*
 * Whether the run is a default run that keeps the table and does
 * not seed: not -q, -f, the first fill or a dry run.
 */
static boolean_t
dct_default_run(dsl_clonedup_t *dcl)
{
	const dsl_clonedup_tw_t *tw = dct_tw(dcl);

	return (tw->tw_started && !tw->tw_seed &&
	    !dct_fill_run(dcl) && !(dcl->dcl_phys.dclp_flags &
	    (DSF_CLONEDUP_QUICK | DSF_CLONEDUP_DRYRUN)));
}

/*
 * The seeding hook.  It runs in the walk of the partition that
 * starts at txg 0 in -f and in a run that seeds, and keeps a place
 * for each block the BRT shares, and under scope all for every
 * block.
 */
static void
dct_visit_seed(dsl_clonedup_t *dcl, const blkptr_t *bp,
    const zbookmark_phys_t *zb, const dnode_phys_t *dnp,
    dsl_dataset_t *ds)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	spa_t *spa = dcl->dcl_dp->dp_spa;
	dsl_clonedup_tent_t place;
	boolean_t snap;
	boolean_t shared;
	uint8_t flags = 0;
	uint64_t key;
	uint64_t lbirth;

	if ((!tw->tw_seed && !tw->tw_fresh) || tw->tw_ds_off)
		return;
	if (!dsl_clonedup_bp_eligible(spa, bp, dnp, zb, &flags))
		return;
	key = dsl_clonedup_bp_key(bp);
	if (dsl_clonedup_partition_of(key, p->dclp_partition_shift) !=
	    p->dclp_partition)
		return;
	lbirth = BP_GET_BIRTH(bp);
	snap = ds->ds_is_snapshot ||
	    lbirth <= dsl_dataset_phys(ds)->ds_prev_snap_txg;
	/* zfs rewrite -P makes the births differ too */
	shared = lbirth != BP_GET_PHYSICAL_BIRTH(bp) &&
	    brt_maybe_exists(spa, bp);
	if (!(shared || tw->tw_all) || !dct_place(dcl, bp, zb, flags,
	    key, tw->tw_ds_lin, snap, shared, &place))
		return;
	dct_spill_add(dcl, &place, 0);
}

/*
 * The hook on each index walk of a default run that keeps the
 * table, does not seed and is not a dry run.  It keeps a place for
 * a block of the partition's keys that a copy outside clonedup
 * shared since the run that last set last_txg ended: its logical
 * birth is above end_txg and the BRT shares it.  Every clone that
 * run's applies made has a logical birth at or below end_txg.  It
 * keeps none without end_txg, none in a clonedup=off or inconsistent
 * dataset, and none past a sixteenth of the cap or one leaf,
 * whichever is more, a partition.  Nothing splits for a place.
 */
static void
dct_visit_new(dsl_clonedup_t *dcl, const blkptr_t *bp,
    const zbookmark_phys_t *zb, const dnode_phys_t *dnp,
    dsl_dataset_t *ds)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	spa_t *spa = dcl->dcl_dp->dp_spa;
	uint64_t end = tw->tw_pr.dpr_end_txg;
	uint64_t lbirth = BP_GET_BIRTH(bp);
	dsl_clonedup_tent_t place;
	boolean_t snap;
	uint8_t flags = 0;
	uint64_t key;

	if (end == 0 || lbirth <= end ||
	    lbirth == BP_GET_PHYSICAL_BIRTH(bp) || tw->tw_ds_off ||
	    (dsl_dataset_phys(ds)->ds_flags & DS_FLAG_INCONSISTENT))
		return;
	if (!dsl_clonedup_bp_eligible(spa, bp, dnp, zb, &flags))
		return;
	key = dsl_clonedup_bp_key(bp);
	if (dsl_clonedup_partition_of(key, p->dclp_partition_shift) !=
	    p->dclp_partition || !brt_maybe_exists(spa, bp))
		return;
	snap = ds->ds_is_snapshot ||
	    lbirth <= dsl_dataset_phys(ds)->ds_prev_snap_txg;
	if (!dct_place(dcl, bp, zb, flags, key, tw->tw_ds_lin, snap,
	    B_TRUE, &place))
		return;
	dct_spill_add(dcl, &place, dsl_clonedup_mem_max(dcl) / 16);
}

/* Whether the dups key filter holds key. */
static boolean_t
dct_kf_has(const dsl_clonedup_tw_t *tw, uint64_t key)
{
	uint64_t slot;

	if (tw->tw_kf == NULL)
		return (B_FALSE);
	slot = key & (tw->tw_kf_bytes * NBBY - 1);
	return ((tw->tw_kf[slot / NBBY] >> (slot % NBBY)) & 1);
}

/*
 * The hook on a walk that prunes.  It puts a place record in the
 * spill for each block the prune wants: under scope all and in a
 * fill every block, under dups a block whose key the dups key filter
 * holds or that the BRT shares.  A record counts one place, SHARED
 * when the BRT shares the block.  It is named unless the block is in
 * a clonedup=off or inconsistent dataset, is on a removing vdev, or
 * does not fit an entry; then only its key and prop16 count.
 */
static void
dct_visit_prune(dsl_clonedup_t *dcl, const blkptr_t *bp,
    const zbookmark_phys_t *zb, const dnode_phys_t *dnp,
    dsl_dataset_t *ds)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	spa_t *spa = dcl->dcl_dp->dp_spa;
	uint64_t lbirth = BP_GET_BIRTH(bp);
	dsl_clonedup_tent_t rec;
	boolean_t shared;
	boolean_t snap;
	uint8_t flags = 0;
	uint64_t key;

	if (!dsl_clonedup_bp_eligible(spa, bp, dnp, zb, &flags))
		return;
	key = dsl_clonedup_bp_key(bp);
	/* zfs rewrite -P makes the births differ too */
	shared = lbirth != BP_GET_PHYSICAL_BIRTH(bp) &&
	    brt_maybe_exists(spa, bp);
	if (!tw->tw_all && !shared && !dct_kf_has(tw, key))
		return;
	snap = ds->ds_is_snapshot ||
	    lbirth <= dsl_dataset_phys(ds)->ds_prev_snap_txg;
	if (dct_place(dcl, bp, zb, flags, key, tw->tw_ds_lin, snap,
	    shared, &rec)) {
		if (!tw->tw_ds_off &&
		    !(dsl_dataset_phys(ds)->ds_flags &
		    DS_FLAG_INCONSISTENT))
			rec.dte_w[2] |= DCT_W2_NAMED;
	} else {
		memset(&rec, 0, sizeof (rec));
		rec.dte_w[0] = key;
		rec.dte_w[1] = dct_prop16(dsl_clonedup_bp_prop(bp)) <<
		    DCT_OBJ_BITS;
		if (shared)
			rec.dte_w[2] |= DCT_W2_SHARED;
	}
	rec.dte_w[2] |= 1ULL << DCT_W2_PCOUNT_SHIFT;
	dsl_clonedup_table_spill_add(dcl, DCT_SP_PLACE, &rec);
}

/*
 * The table's hooks, from dsl_scan_clonedup_cb() before it drops
 * off and inconsistent datasets and before dsl_clonedup_wanted():
 * the seeding hook on a walk from txg 0 that keeps places,
 * dct_visit_prune() on a walk that prunes, and dct_visit_new() on a
 * default run's index walks.
 */
void
dsl_clonedup_table_visit(dsl_clonedup_t *dcl, const blkptr_t *bp,
    const zbookmark_phys_t *zb, const dnode_phys_t *dnp,
    dsl_dataset_t *ds)
{
	dsl_clonedup_phys_t *p;
	dsl_clonedup_tw_t *tw;

	if (dcl == NULL || !dsl_clonedup_table_active(dcl))
		return;
	tw = dct_tw(dcl);
	p = &dcl->dcl_phys;
	if (tw->tw_walking) {
		dct_visit_seed(dcl, bp, zb, dnp, ds);
		return;
	}
	if (tw->tw_pruning) {
		dct_visit_prune(dcl, bp, zb, dnp, ds);
		return;
	}
	if (p->dclp_phase == POOL_CLONEDUP_INDEX &&
	    dct_default_run(dcl))
		dct_visit_new(dcl, bp, zb, dnp, ds);
}

/*
 * Drop what falls outside the partition after dsl_clonedup_split()
 * halved it.  dcl_lock is held.
 */
void
dsl_clonedup_table_trim(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;
	zfs_btree_index_t idx;
	uint64_t lo;
	uint64_t bits;
	uint64_t hi;
	void *x;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_tbl == NULL || !dct_tw(dcl)->tw_active)
		return;
	tw = dct_tw(dcl);
	dct_span(dcl, &lo, &bits);
	hi = dct_hi(lo, bits);
	for (int t = 0; t < 2; t++) {
		zfs_btree_t *bt = t == 0 ? &tw->tw_spill :
		    &tw->tw_cand;

		while ((x = zfs_btree_first(bt, &idx)) != NULL &&
		    *(uint64_t *)x < lo)
			zfs_btree_remove_idx(bt, &idx);
		while ((x = zfs_btree_last(bt, &idx)) != NULL &&
		    *(uint64_t *)x > hi)
			zfs_btree_remove_idx(bt, &idx);
	}
	dct_mem_sync(dcl);
}

/*
 * Whether a place or a candidate of the partition falls in the other
 * half from key when the partition takes shift bits, the trim's side
 * of dsl_clonedup_split_frees().  dcl_lock is held.
 */
boolean_t
dsl_clonedup_table_parts(dsl_clonedup_t *dcl, uint64_t key,
    uint64_t shift)
{
	uint64_t half = dsl_clonedup_partition_of(key, shift);
	dsl_clonedup_tw_t *tw;
	zfs_btree_index_t idx;
	void *x;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_tbl == NULL || !dct_tw(dcl)->tw_active)
		return (B_FALSE);
	tw = dct_tw(dcl);
	for (int t = 0; t < 2; t++) {
		zfs_btree_t *bt = t == 0 ? &tw->tw_spill :
		    &tw->tw_cand;

		x = zfs_btree_first(bt, &idx);
		if (x != NULL && dsl_clonedup_partition_of(
		    *(uint64_t *)x, shift) != half)
			return (B_TRUE);
		x = zfs_btree_last(bt, &idx);
		if (x != NULL && dsl_clonedup_partition_of(
		    *(uint64_t *)x, shift) != half)
			return (B_TRUE);
	}
	return (B_FALSE);
}

/*
 * A singleton without a source, which the order pass hands the
 * table as a place in a default run under a filled scope all.  When
 * LOOKUP marked its key, the record keeps the block's dsize for a
 * takeover.  dcl_lock is not held.
 */
void
dsl_clonedup_table_single(dsl_clonedup_t *dcl, uint64_t gen,
    const dsl_clonedup_entry_t *ie)
{
	spa_t *spa = dcl->dcl_dp->dp_spa;
	dsl_clonedup_tw_t *tw;
	dsl_clonedup_tdslin_t dk;
	dsl_clonedup_tdslin_t *dl;
	dsl_clonedup_tstale_t k;
	dsl_clonedup_tstale_t *st;
	dsl_clonedup_tent_t place;
	boolean_t placed;
	boolean_t mark;
	uint64_t dsize;
	uint64_t lin;

	if (dcl->dcl_tbl == NULL || dcl->dcl_recv_os != NULL)
		return;
	tw = dct_tw(dcl);
	/* the prune's records hold the takeover APPLY's places */
	if (!tw->tw_active || tw->tw_epoch !=
	    dcl->dcl_tbl->dtb_epoch || !tw->tw_all || tw->tw_fill ||
	    !dct_default_run(dcl) || tw->tw_prune_walked)
		return;
	memset(&k, 0, sizeof (k));
	k.dsk_key = ie->dce_key;
	k.dsk_prop16 = (uint32_t)dct_prop16(ie->dce_prop);
	dk.dsn_ds = ie->dce_objset;
	mutex_enter(&dcl->dcl_lock);
	if (gen != dcl->dcl_gen || !dsl_clonedup_table_active(dcl)) {
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	dl = zfs_btree_find(&tw->tw_dslin, &dk, NULL);
	lin = dl != NULL ? dl->dsn_lin : UINT64_MAX;
	mutex_exit(&dcl->dcl_lock);
	placed = dct_place_entry(dcl, ie, lin, &place);

	mutex_enter(&dcl->dcl_lock);
	if (gen != dcl->dcl_gen || !dsl_clonedup_table_active(dcl)) {
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	if (placed)
		dct_spill_put(dcl, &place, UINT64_MAX);
	mark = zfs_btree_find(&tw->tw_stale, &k, NULL) != NULL;
	mutex_exit(&dcl->dcl_lock);
	if (!mark)
		return;

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	dsize = dva_get_dsize_sync(spa, &ie->dce_dva);
	spa_config_exit(spa, SCL_VDEV, FTAG);
	mutex_enter(&dcl->dcl_lock);
	if (gen == dcl->dcl_gen && dsl_clonedup_table_active(dcl) &&
	    (st = zfs_btree_find(&tw->tw_stale, &k, NULL)) != NULL) {
		st->dsk_dsize = dsize;
		st->dsk_flags |= DSK_DSIZE;
	}
	mutex_exit(&dcl->dcl_lock);
}

/*
 * A group the apply decided, named by the survivor it settled on.
 * dcl_lock is not held.
 */
void
dsl_clonedup_table_group(dsl_clonedup_t *dcl, uint64_t gen,
    uint64_t key, uint64_t prop, const dsl_clonedup_src_t *src)
{
	dsl_clonedup_tw_t *tw;
	dsl_clonedup_tcand_t c;
	dsl_clonedup_tcand_t *old;
	zfs_btree_index_t where;
	int64_t lbirth;

	if (dcl->dcl_tbl == NULL)
		return;
	/* a receive's pass keeps its groups for after its snapshot */
	if (dcl->dcl_recv_os != NULL) {
		dsl_clonedup_recv_group(dcl, key, prop, src);
		return;
	}
	tw = dct_tw(dcl);
	if (!tw->tw_active || tw->tw_epoch !=
	    dcl->dcl_tbl->dtb_epoch || (src->dcs_flags &
	    DCE_F_REMOVED))
		return;
	lbirth = (int64_t)src->dcs_birth + src->dcs_lboff;
	if (src->dcs_lboff == DCE_LBOFF_NONE || lbirth <= 0 ||
	    (uint64_t)lbirth > DCT_LBIRTH_MAX ||
	    src->dcs_object > DCT_OBJ_MAX ||
	    src->dcs_blkid > DCT_BLKID_MAX) {
		DCL_BUMP(dcl, DCK_TABLE_NO_ENTRY, 1);
		return;
	}
	memset(&c, 0, sizeof (c));
	c.dtc_ent.dte_w[0] = key;
	c.dtc_ent.dte_w[1] = src->dcs_object |
	    (dct_prop16(prop) << DCT_OBJ_BITS);
	c.dtc_ent.dte_w[2] = src->dcs_blkid;
	if (src->dcs_flags & DCE_F_SNAPHELD)
		c.dtc_ent.dte_w[2] |= DCT_W2_SNAPHELD;
	if (!DVA_GET_GANG(&src->dcs_dva))
		c.dtc_ent.dte_w[2] |= DCT_W2_NOGANG;
	if (src->dcs_flags & DCE_F_SPECIAL)
		c.dtc_ent.dte_w[2] |= DCT_W2_SPECIAL;
	c.dtc_ent.dte_w[3] = (uint64_t)lbirth;
	c.dtc_objset = src->dcs_objset;
	c.dtc_prop = prop;
	c.dtc_dva = src->dcs_dva;
	c.dtc_birth = src->dcs_birth;

	mutex_enter(&dcl->dcl_lock);
	if (gen != dcl->dcl_gen || !dsl_clonedup_table_active(dcl)) {
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	old = zfs_btree_find(&tw->tw_cand, &c, &where);
	if (old == NULL) {
		zfs_btree_add_idx(&tw->tw_cand, &c, &where);
		dct_mem_sync(dcl);
	} else if (dct_better(&c.dtc_ent, &old->dtc_ent)) {
		*old = c;
	}
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Writing.  The zthr fills 16 KiB blocks per segment and queues them
 * in chunks.  A chunk's sync task allocates the segment and its
 * fence on first use, puts both on the pending ZAP and writes the
 * blocks.  The last sync task installs the segments.
 */
/*
 * A segment being written.  Queued blocks hold a reference, so a sync
 * task the zthr stopped waiting for still finds it.
 */
typedef struct dct_bld {
	list_node_t	b_node;
	uint64_t	b_refs;
	uint64_t	b_policy;
	uint64_t	b_count;
	uint64_t	b_nblk;
	uint64_t	b_seg;		/* set by the sync task */
	uint64_t	b_fence;
	dsl_clonedup_tent_t *b_blk;
	uint_t		b_inblk;
	uint64_t	*b_fencev;
	uint64_t	b_fencecap;
	boolean_t	b_done;		/* finished */
	boolean_t	b_list;		/* b_seg is the list */
	/* a spill's run, no fence, or with b_list MERGE's new list */
	boolean_t	b_run;
	uint64_t	b_spgen;	/* and its spill's dsp_gen */
	uint64_t	b_txg;		/* that made the list */
	dct_lholds_t	*b_lh;		/* see dct_tko_tail() */
} dct_bld_t;

typedef struct dct_item {
	list_node_t	it_node;
	dct_bld_t	*it_bld;
	boolean_t	it_fence;
	uint64_t	it_off;
	uint64_t	it_len;
	void		*it_data;
	uint64_t	it_alloc;
} dct_item_t;

typedef struct dct_chunk {
	dsl_clonedup_t	*c_dcl;
	uint64_t	c_epoch;
	uint64_t	c_bytes;	/* see dct_chunk_mem() */
	const char	*c_pending;	/* ZAP of the new objects */
	boolean_t	c_ext;		/* a receive's */
	boolean_t	c_spill;	/* a spill's */
	list_t		c_items;
} dct_chunk_t;

/*
 * A run's writer works for the zthr.  A receive's writer has its own
 * epoch and its own pending ZAP, so a run's cleanup never retires the
 * objects a receive is writing.  So does the zthr's base rewrite,
 * which writes as a receive does but stops as the zthr does.
 */
typedef struct dct_wtxg {
	uint64_t	f_txg;
	uint64_t	f_bytes;
} dct_wtxg_t;

typedef struct dct_writer {
	dsl_clonedup_t	*w_dcl;
	zthr_t		*w_zthr;
	boolean_t	w_recv;
	boolean_t	w_bg;		/* and the zthr's rewrite */
	boolean_t	w_spill;	/* writes a spill's runs */
	uint64_t	w_epoch;
	dct_chunk_t	*w_cur;
	uint64_t	w_prev_txg;
	uint64_t	w_limit;	/* bytes a txg takes */
	uint64_t	w_chunk;	/* bytes a chunk holds */
	uint64_t	w_mem;		/* bytes in unsynced txgs */
	uint64_t	w_copies;
	dct_wtxg_t	w_fl[TXG_SIZE];	/* what each txg took */
	uint64_t	w_waits;	/* turnovers it waited for */
	uint64_t	w_most;		/* most one txg took */
	uint64_t	w_bytes;	/* all it sent */
	int		w_err;
	list_t		w_blds;
} dct_writer_t;

/*
 * Whether the run lost its table, to a discard or a dct_epoch_move(),
 * which move the epoch, or to clonedup_table=off.  Its table work
 * stops for the rest of the run.
 */
static boolean_t
dct_lost(dsl_clonedup_t *dcl)
{
	return (dct_tw(dcl)->tw_epoch != dcl->dcl_tbl->dtb_epoch ||
	    dcl->dcl_dp->dp_spa->spa_clonedup_table ==
	    ZPOOL_CLONEDUP_TABLE_OFF);
}

static boolean_t
dct_stop(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	spa_t *spa = dcl->dcl_dp->dp_spa;
	dsl_clonedup_tw_t *tw = dct_tw(dcl);

	if (zthr != NULL && zthr_iscurthread(zthr) &&
	    zthr_iscancelled(zthr))
		return (B_TRUE);
	if (spa_shutting_down(spa) || spa_suspended(spa))
		return (B_TRUE);
	if (!tw->tw_active || dct_lost(dcl))
		return (B_TRUE);
	return (B_FALSE);
}

static dct_chunk_t *
dct_chunk_new(dct_writer_t *w)
{
	dct_chunk_t *c = kmem_zalloc(sizeof (*c), KM_SLEEP);

	c->c_dcl = w->w_dcl;
	c->c_epoch = w->w_recv ? w->w_epoch :
	    dct_tw(w->w_dcl)->tw_epoch;
	c->c_pending = w->w_bg ? DCT_ROOT_WPENDING : w->w_recv ?
	    DCT_ROOT_RPENDING : DCT_ROOT_PENDING;
	c->c_ext = w->w_recv;
	c->c_spill = w->w_spill;
	list_create(&c->c_items, sizeof (dct_item_t),
	    offsetof(dct_item_t, it_node));
	return (c);
}

static boolean_t dct_rw_stop(dsl_clonedup_t *dcl, zthr_t *zthr);

/* Whether a writer should stop. */
static boolean_t
dct_wstop(dct_writer_t *w)
{
	dsl_clonedup_t *dcl = w->w_dcl;
	spa_t *spa = dcl->dcl_dp->dp_spa;

	if (!w->w_recv)
		return (dct_stop(dcl, w->w_zthr));
	if (w->w_bg && dct_rw_stop(dcl, w->w_zthr))
		return (B_TRUE);
	return (spa_shutting_down(spa) || spa_suspended(spa) ||
	    !dct_epoch_ok(dcl->dcl_tbl, w->w_epoch) ||
	    spa->spa_clonedup_table == ZPOOL_CLONEDUP_TABLE_OFF ||
	    issig());
}

/*
 * A chunk's bytes count from the write that queues them until the
 * sync that frees the chunk.  A receive's count with sends and
 * receives, a spill's with the spill, and the rest as the run's
 * unsynced writes.
 */
static void
dct_chunk_mem(dct_chunk_t *c, int64_t delta)
{
	if (c->c_ext)
		dsl_clonedup_table_mem(c->c_dcl, delta);
	else if (c->c_spill)
		dct_mem_sfly(c->c_dcl, delta);
	else
		dct_mem_fly(c->c_dcl, delta);
}

static void
dct_bld_rele(dct_bld_t *b)
{
	if (atomic_dec_64_nv(&b->b_refs) != 0)
		return;
	if (b->b_blk != NULL)
		vmem_free(b->b_blk, DCT_BLKSZ);
	if (b->b_fencev != NULL)
		vmem_free(b->b_fencev, b->b_fencecap *
		    sizeof (uint64_t));
	if (b->b_lh != NULL) {
		dct_lh_rele(b->b_lh);
		kmem_free(b->b_lh, sizeof (dct_lholds_t));
	}
	kmem_free(b, sizeof (*b));
}

static void
dct_item_free(dct_item_t *it)
{
	if (it->it_data != NULL)
		vmem_free(it->it_data, it->it_alloc);
	dct_bld_rele(it->it_bld);
	kmem_free(it, sizeof (*it));
}

static void
dct_chunk_free(dct_chunk_t *c)
{
	dct_item_t *it;

	while ((it = list_remove_head(&c->c_items)) != NULL)
		dct_item_free(it);
	list_destroy(&c->c_items);
	dct_chunk_mem(c, -(int64_t)c->c_bytes);
	kmem_free(c, sizeof (*c));
}

static boolean_t
dct_epoch_ok(dsl_clonedup_tbl_t *tb, uint64_t epoch)
{
	boolean_t ok;

	mutex_enter(&tb->dtb_lock);
	ok = tb->dtb_epoch == epoch;
	mutex_exit(&tb->dtb_lock);
	return (ok);
}

/*
 * A sync task of the epoch that cannot do its part of a write, as a
 * root key does not read, moves the epoch, as a discard does.  The
 * run's table work and each write in flight stop, and nothing
 * installs over the part that is missing.  The table stays as it is
 * on disk.
 */
static void
dct_epoch_move(dsl_clonedup_tbl_t *tb)
{
	mutex_enter(&tb->dtb_lock);
	tb->dtb_epoch++;
	mutex_exit(&tb->dtb_lock);
}

/*
 * A spill run's object, new on "pending", joins the objects its
 * spill keeps there while the run and that spill go on.
 */
static void
dct_srt_note(dsl_clonedup_t *dcl, const dct_bld_t *b)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_tspill_t *sp = &tw->tw_sp;
	uint64_t obj = b->b_seg;
	zfs_btree_index_t where;

	mutex_enter(&dcl->dcl_lock);
	if (tw->tw_active && sp->dsp_on && sp->dsp_err == 0 &&
	    sp->dsp_gen == b->b_spgen &&
	    zfs_btree_find(&sp->dsp_objs, &obj, &where) == NULL)
		zfs_btree_add_idx(&sp->dsp_objs, &obj, &where);
	mutex_exit(&dcl->dcl_lock);
}

/* Whether gen is the spill of a run that still goes on. */
static boolean_t
dct_srt_live(dsl_clonedup_t *dcl, uint64_t gen)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_tspill_t *sp = &tw->tw_sp;
	boolean_t live;

	mutex_enter(&dcl->dcl_lock);
	live = tw->tw_active && sp->dsp_on && sp->dsp_err == 0 &&
	    sp->dsp_gen == gen;
	mutex_exit(&dcl->dcl_lock);
	return (live);
}

/*
 * Write item it.  An item of the takeover list goes in only while
 * "takeover" names the list, tko.  MERGE's new list is made by its
 * first item, its first word the txg, and kept on "pending" with the
 * spill's runs.  Its items go in while the spill keeps it.  A
 * spill's run is made only while its spill goes on, and its items go
 * in only while the spill keeps it, so a chunk that syncs after run
 * end writes nothing.
 */
static void
dct_item_write(dsl_pool_t *dp, uint64_t pending, uint64_t tko,
    dct_item_t *it, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	dct_bld_t *b = it->it_bld;
	dnode_t *dn;

	if (b->b_run && b->b_seg == 0 &&
	    !dct_srt_live(dp->dp_clonedup, b->b_spgen))
		return;
	if (b->b_list && b->b_run && b->b_seg == 0) {
		b->b_seg = dmu_object_alloc(mos, DMU_OTN_UINT64_DATA,
		    DCT_BLKSZ, DMU_OT_NONE, 0, tx);
		b->b_txg = dmu_tx_get_txg(tx);
		dmu_write(mos, b->b_seg, 0, sizeof (b->b_txg),
		    &b->b_txg, tx, 0);
		VERIFY0(zap_add_int(mos, pending, b->b_seg, tx));
		dct_srt_note(dp->dp_clonedup, b);
	}
	if (b->b_list) {
		if (b->b_seg != 0 && (b->b_seg == tko || (b->b_run &&
		    dct_srt_kept(dp->dp_clonedup, b->b_seg)))) {
			dmu_write(mos, b->b_seg, it->it_off,
			    it->it_len, it->it_data, tx, 0);
		}
		return;
	}
	if (b->b_run && b->b_seg == 0) {
		b->b_seg = dmu_object_alloc(mos, DMU_OTN_UINT64_DATA,
		    DCT_BLKSZ, DMU_OT_NONE, 0, tx);
		VERIFY0(zap_add_int(mos, pending, b->b_seg, tx));
		dct_srt_note(dp->dp_clonedup, b);
	} else if (b->b_seg == 0) {
		b->b_seg = dmu_object_alloc(mos, DMU_OTN_UINT64_DATA,
		    DCT_BLKSZ, DMU_OT_NONE, 0, tx);
		b->b_fence = dmu_object_alloc(mos,
		    DMU_OTN_UINT64_METADATA, DCT_BLKSZ, DMU_OT_NONE,
		    0, tx);
		VERIFY0(zap_add_int(mos, pending, b->b_seg, tx));
		VERIFY0(zap_add_int(mos, pending, b->b_fence, tx));
	}
	if (b->b_run && !dct_srt_kept(dp->dp_clonedup, b->b_seg))
		return;
	if (it->it_fence) {
		dmu_write(mos, b->b_fence, it->it_off, it->it_len,
		    it->it_data, tx, 0);
		return;
	}
	VERIFY0(dnode_hold(mos, b->b_seg, FTAG, &dn));
	dnode_set_storage_type(dn,
	    (b->b_policy & DCT_POLICY_SPECIAL) ?
	    DMU_OTN_UINT64_METADATA : DMU_OT_NONE);
	dnode_set_storage_copies(dn,
	    (b->b_policy & DCT_POLICY_FULL) ? 0 : 1);
	VERIFY0(dmu_write_by_dnode(dn, it->it_off, it->it_len,
	    it->it_data, tx, 0));
	dnode_rele(dn, FTAG);
}

static void
dct_sync_time(dsl_clonedup_t *dcl, hrtime_t start)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	uint64_t us = NSEC2USEC(gethrtime() - start);

	mutex_enter(&tb->dtb_lock);
	if (us > tb->dtb_sync_max) {
		DCL_BUMP(dcl, DCK_TABLE_SYNC_MAX_US, us -
		    tb->dtb_sync_max);
		tb->dtb_sync_max = us;
	}
	mutex_exit(&tb->dtb_lock);
}

static void
dct_chunk_sync(void *arg, dmu_tx_t *tx)
{
	dct_chunk_t *c = arg;
	dsl_clonedup_t *dcl = c->c_dcl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	hrtime_t start = gethrtime();
	uint64_t root;
	uint64_t pending = 0;
	uint64_t bytes = 0;
	uint64_t tko[DCT_TKO_WORDS];
	dct_item_t *it;
	int err = 0;
	int terr;

	memset(tko, 0, sizeof (tko));
	if (dct_epoch_ok(dcl->dcl_tbl, c->c_epoch)) {
		if (dct_root_v(dcl, mos, &root) == 0 &&
		    dct_get(mos, root, DCT_ROOT_DISCARD, &err) == 0) {
			pending = dct_get(mos, root, c->c_pending,
			    &err);
			terr = dct_tko_get(mos, root, tko);
			if (dct_read_failed(terr) && err == 0)
				err = terr;
		}
		if (pending == 0 || err != 0) {
			pending = 0;
			dct_epoch_move(dcl->dcl_tbl);
		}
	}
	while ((it = list_remove_head(&c->c_items)) != NULL) {
		if (pending != 0) {
			dct_item_write(dp, pending,
			    tko[DCT_TKO_OBJ], it, tx);
			bytes += it->it_len;
		}
		dct_item_free(it);
	}
	DCL_BUMP(dcl, DCK_TABLE_BYTES, bytes);
	dct_sync_time(dcl, start);
	list_destroy(&c->c_items);
	dct_chunk_mem(c, -(int64_t)c->c_bytes);
	kmem_free(c, sizeof (*c));
}

/*
 * Objects a stopped write left on the pending ZAP go to freeing, all
 * but the takeover list and a live run's spill.
 */
static void
dct_cleanup_sync(void *arg, dmu_tx_t *tx)
{
	dsl_clonedup_t *dcl = arg;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t root;
	int err = 0;

	if (dct_root_v(dcl, mos, &root) != 0 ||
	    dct_get(mos, root, DCT_ROOT_DISCARD, &err) != 0 ||
	    err != 0)
		return;
	dct_retire_pending(dp, root, tx);
}

/*
 * Hand a sync task to the open txg, and say which txg that is.  A
 * suspended pool takes none.
 */
static int
dct_dispatch(dsl_pool_t *dp, dsl_syncfunc_t *func, void *arg,
    uint64_t *txgp)
{
	dmu_tx_t *tx;
	int err;

	if (spa_suspended(dp->dp_spa))
		return (SET_ERROR(ESHUTDOWN));
	tx = dmu_tx_create_dd(dp->dp_mos_dir);
	err = dmu_tx_assign(tx, DMU_TX_WAIT);
	if (err != 0) {
		dmu_tx_abort(tx);
		return (err);
	}
	*txgp = dmu_tx_get_txg(tx);
	dsl_sync_task_nowait(dp, func, arg, tx);
	dmu_tx_commit(tx);
	return (0);
}

/* The next prune is due, in syncing context. */
static void
dct_due_sync(void *arg, dmu_tx_t *tx)
{
	dsl_clonedup_t *dcl = arg;
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t root;
	int err = 0;

	if (dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_DISCARD, &err) == 0 &&
	    err == 0)
		dct_set(mos, root, DCT_ROOT_PRUNE_DUE, 1, tx);
}

/*
 * A merge met damage and installed nothing.  The next prune is due
 * on disk once the open txg syncs, so a crash or an export before
 * the next run keeps it due.
 */
static void
dct_due_hand(dsl_clonedup_t *dcl)
{
	uint64_t txg;

	(void) dct_dispatch(dcl->dcl_dp, dct_due_sync, dcl, &txg);
}

/*
 * A merge of the log, a receive's fold or a base rewrite met a block
 * that does not read, and installed nothing.  None of the three runs
 * again until the hold clears, so none reads the block again and
 * fails again.  The prune that rebuilds the table clears it, and so
 * do -f and the first fill, all at run end, see dct_pr_write().  A
 * discard clears it too, and an import starts without it, as it
 * lives in memory only.  A receive meanwhile puts its batch on the
 * log, and drops it once the log has no place, see dct_app_queue().
 */
static void
dct_bg_hold(dsl_clonedup_t *dcl, const char *who)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;

	if (atomic_cas_32(&tb->dtb_bg_hold, 0, 1) == 0) {
		zfs_dbgmsg("clonedup: %s: %s met a block that does "
		    "not read, and merges of the log, folds and base "
		    "rewrites wait for the next prune",
		    spa_name(dcl->dcl_dp->dp_spa), who);
	}
	dct_due_hand(dcl);
}

static boolean_t
dct_bg_held(dsl_clonedup_tbl_t *tb)
{
	return (atomic_load_32(&tb->dtb_bg_hold) != 0);
}

static boolean_t dct_cancelled(zthr_t *zthr);

/*
 * Wait for txg to sync without closing it early: nap until it is no
 * longer open, which it does on its own by time or by dirty data,
 * then wait for its sync.  A suspended pool ends the wait, and so do
 * a cancel of zthr and a stop of w's writer, when given.
 */
static int
dct_wait_w(dsl_clonedup_t *dcl, dct_writer_t *w, zthr_t *zthr,
    uint64_t txg)
{
	dsl_pool_t *dp = dcl->dcl_dp;

	if (txg == 0)
		return (0);
	while (atomic_load_64(&dp->dp_tx.tx_open_txg) <= txg) {
		if (w != NULL && dct_wstop(w))
			return (SET_ERROR(EINTR));
		if (dct_cancelled(zthr))
			return (SET_ERROR(EINTR));
		if (spa_suspended(dp->dp_spa))
			return (SET_ERROR(ESHUTDOWN));
		delay(MAX(1, MSEC_TO_TICK(10)));
	}
	return (txg_wait_synced_flags(dp, txg, TXG_WAIT_SUSPEND));
}

static int
dct_wait(dsl_clonedup_t *dcl, zthr_t *zthr, uint64_t txg)
{
	return (dct_wait_w(dcl, NULL, zthr, txg));
}

/*
 * Room for a chunk of bytes.  A writer waits until the open txg
 * holds less than w_limit of its bytes, and a run's writer also
 * until its unsynced txgs hold less than w_mem, and the txgs turn
 * over on their own.  So a receive's write waits only where it
 * passes w_limit, see dct_append().  Neither writes into the pool's
 * slop space: the used bytes, and every copy of what this writer
 * has not synced yet, fences included, stay under what
 * dsl_pool_unreserved_space() allows.
 */
static int
dct_room(dct_writer_t *w, uint64_t bytes)
{
	dsl_pool_t *dp = w->w_dcl->dcl_dp;
	spa_t *spa = dp->dp_spa;
	boolean_t waited = B_FALSE;
	uint64_t fly;
	uint64_t quota;
	uint64_t used;

	for (;;) {
		uint64_t synced = spa_last_synced_txg(spa);
		uint64_t open =
		    atomic_load_64(&dp->dp_tx.tx_open_txg);
		uint64_t here = 0;

		fly = 0;
		for (int i = 0; i < TXG_SIZE; i++) {
			if (w->w_fl[i].f_txg > synced)
				fly += w->w_fl[i].f_bytes;
			if (w->w_fl[i].f_txg == open)
				here = w->w_fl[i].f_bytes;
		}
		if ((here == 0 || here + bytes <= w->w_limit) &&
		    (w->w_recv || fly == 0 ||
		    fly + bytes <= w->w_mem))
			break;
		if (dct_wstop(w))
			return (SET_ERROR(EINTR));
		if (!waited) {
			waited = B_TRUE;
			w->w_waits++;
		}
		delay(MAX(1, MSEC_TO_TICK(10)));
	}
	/* a stop that came while the loop waited */
	if (dct_wstop(w))
		return (SET_ERROR(EINTR));
	quota = dsl_pool_unreserved_space(dp, ZFS_SPACE_CHECK_NORMAL);
	used = dsl_dir_phys(dp->dp_root_dir)->dd_used_bytes;
	if (used + (fly + bytes) * (w->w_copies + 1) > quota) {
		zfs_dbgmsg("clonedup: %s: no room for the table's "
		    "next %llu bytes", spa_name(spa),
		    (u_longlong_t)bytes);
		return (SET_ERROR(ENOSPC));
	}
	return (0);
}

/*
 * The writer's limits, from what the cap leaves, or for a receive
 * what is left of the share of sends and receives: one chunk fills
 * while unsynced txgs hold up to two more.
 */
static void
dct_wlimits(dct_writer_t *w, uint64_t policy)
{
	dsl_clonedup_t *dcl = w->w_dcl;
	uint64_t all;
	uint64_t left;

	dct_mem_free(dcl, &all, &left);
	if (!w->w_recv)
		left = all;

	w->w_copies = (policy & DCT_POLICY_FULL) ?
	    spa_max_replication(dcl->dcl_dp->dp_spa) : 1;
	w->w_limit = MAX(DCT_BLKSZ, zfs_clonedup_table_txg_bytes) /
	    w->w_copies;
	w->w_chunk = MIN(w->w_limit, MAX(DCT_CHUNK_MIN, left / 4));
	w->w_mem = MAX(2 * w->w_chunk, left / 2);
}

/* Send the chunk being filled, once there is room for it. */
static void
dct_push(dct_writer_t *w)
{
	dsl_clonedup_t *dcl = w->w_dcl;
	dct_chunk_t *c = w->w_cur;
	dct_wtxg_t *f;
	uint64_t txg = 0;
	uint64_t bytes;

	w->w_cur = NULL;
	if (c == NULL)
		return;
	if (w->w_err == 0) {
		if (zfs_clonedup_table_delay_ms != 0) {
			zfs_dbgmsg("clonedup: a %s's table write "
			    "waits before its chunk", w->w_bg ?
			    "rewrite" : w->w_recv ? "receive" :
			    "run");
		}
		for (uint_t ms = 0; ms <
		    zfs_clonedup_table_delay_ms && !dct_wstop(w);
		    ms += 10)
			delay(MAX(1, MSEC_TO_TICK(10)));
		if (dct_wstop(w))
			w->w_err = SET_ERROR(EINTR);
	}
	if (w->w_err == 0 && list_is_empty(&c->c_items)) {
		dct_chunk_free(c);
		return;
	}
	/* the sync task may free c as soon as it is handed over */
	bytes = c->c_bytes;
	if (w->w_err == 0)
		w->w_err = dct_room(w, bytes);
	if (w->w_err == 0)
		w->w_err = dct_dispatch(dcl->dcl_dp, dct_chunk_sync,
		    c, &txg);
	if (w->w_err != 0) {
		dct_chunk_free(c);
		return;
	}
	f = &w->w_fl[txg & TXG_MASK];
	if (f->f_txg != txg) {
		f->f_txg = txg;
		f->f_bytes = 0;
	}
	f->f_bytes += bytes;
	w->w_most = MAX(w->w_most, f->f_bytes);
	w->w_bytes += bytes;
	w->w_prev_txg = txg;
}

/* Wait until every chunk sent has synced. */
static int
dct_drain(dct_writer_t *w)
{
	if (w->w_err == 0)
		w->w_err = dct_wait_w(w->w_dcl, w, NULL,
		    w->w_prev_txg);
	return (w->w_err);
}

static void
dct_queue(dct_writer_t *w, dct_bld_t *b, boolean_t fence,
    uint64_t off, uint64_t len, void *data, uint64_t alloc)
{
	dct_item_t *it = kmem_zalloc(sizeof (*it), KM_SLEEP);

	atomic_inc_64(&b->b_refs);
	it->it_bld = b;
	it->it_fence = fence;
	it->it_off = off;
	it->it_len = len;
	it->it_data = data;
	it->it_alloc = alloc;
	if (w->w_err != 0) {
		dct_item_free(it);
		return;
	}
	if (w->w_cur == NULL)
		w->w_cur = dct_chunk_new(w);
	list_insert_tail(&w->w_cur->c_items, it);
	w->w_cur->c_bytes += alloc;
	dct_chunk_mem(w->w_cur, alloc);
	if (w->w_cur->c_bytes >= w->w_chunk)
		dct_push(w);
}

static dct_bld_t *
dct_bld_new(dct_writer_t *w, uint64_t policy)
{
	dct_bld_t *b = kmem_zalloc(sizeof (*b), KM_SLEEP);

	b->b_refs = 1;
	b->b_policy = policy;
	list_insert_tail(&w->w_blds, b);
	return (b);
}

/* Fence slots a builder starts with.  It doubles them when full. */
#define	DCT_FENCE_MIN		64

static void
dct_bld_put(dct_writer_t *w, dct_bld_t *b,
    const dsl_clonedup_tent_t *e)
{
	if (b->b_blk == NULL)
		b->b_blk = vmem_zalloc(DCT_BLKSZ, KM_SLEEP);
	if (b->b_inblk == 0) {
		if (b->b_nblk == b->b_fencecap) {
			uint64_t ncap = MAX(DCT_FENCE_MIN,
			    b->b_fencecap * 2);
			uint64_t *nf = vmem_alloc(ncap * sizeof (*nf),
			    KM_SLEEP);

			if (b->b_fencev != NULL) {
				memcpy(nf, b->b_fencev,
				    b->b_nblk * sizeof (*nf));
				vmem_free(b->b_fencev,
				    b->b_fencecap * sizeof (*nf));
			}
			b->b_fencev = nf;
			b->b_fencecap = ncap;
		}
		b->b_fencev[b->b_nblk] = DCT_KEY(e);
	}
	b->b_blk[b->b_inblk] = *e;
	b->b_blk[b->b_inblk].dte_w[2] &= DCT_W2_DISK;
	b->b_inblk++;
	b->b_count++;
	if (b->b_inblk == DCT_PER_BLK) {
		dct_queue(w, b, B_FALSE, b->b_nblk << DCT_BLKSHIFT,
		    DCT_BLKSZ, b->b_blk, DCT_BLKSZ);
		b->b_blk = NULL;
		b->b_inblk = 0;
		b->b_nblk++;
	}
}

static void
dct_bld_finish(dct_writer_t *w, dct_bld_t *b)
{
	if (b == NULL || b->b_done)
		return;
	b->b_done = B_TRUE;
	if (b->b_inblk > 0) {
		dct_queue(w, b, B_FALSE, b->b_nblk << DCT_BLKSHIFT,
		    b->b_inblk * sizeof (dsl_clonedup_tent_t),
		    b->b_blk, DCT_BLKSZ);
		b->b_blk = NULL;
		b->b_inblk = 0;
		b->b_nblk++;
	}
	if (b->b_count > 0) {
		dct_queue(w, b, B_TRUE, 0, b->b_nblk *
		    sizeof (uint64_t), b->b_fencev, b->b_fencecap *
		    sizeof (uint64_t));
		b->b_fencev = NULL;
		b->b_fencecap = 0;
	}
}

/*
 * Bytes a builder of n entries queues, as dct_bld_put() and
 * dct_bld_finish() allocate them: a whole block for each DCT_PER_BLK
 * entries and one for the rest, and the fence at the capacity it grew
 * to.  dct_room() counts the same bytes.
 */
static uint64_t
dct_bld_bytes(uint64_t n)
{
	uint64_t nblk = howmany(n, DCT_PER_BLK);
	uint64_t cap = DCT_FENCE_MIN;

	if (n == 0)
		return (0);
	while (cap < nblk)
		cap *= 2;
	return (nblk * DCT_BLKSZ + cap * sizeof (uint64_t));
}

static void
dct_bld_free_all(dct_writer_t *w)
{
	dct_bld_t *b;

	while ((b = list_remove_head(&w->w_blds)) != NULL)
		dct_bld_rele(b);
	list_destroy(&w->w_blds);
}

/*
 * The install.  It replaces the input records with the new ones,
 * takes the new objects off pending, retires what nothing names any
 * more, and writes the dictionary.  Readers see the old generation
 * or the new one.
 */
typedef struct dct_install {
	dsl_clonedup_t	*di_dcl;
	uint64_t	di_epoch;
	dsl_clonedup_range_t *di_old;
	uint64_t	di_nold;
	dsl_clonedup_range_t *di_new;
	uint64_t	di_nnew;
	uint64_t	*di_retire;
	uint64_t	di_nretire;
	uint64_t	*di_objs;	/* to take off pending */
	uint64_t	di_nobjs;
	int64_t		di_delta[DCT_NSUB];
	uint_t		di_nout;
	uint64_t	di_count;
	dsl_clonedup_tlin_phys_t *di_lins;	/* records to write */
	uint64_t	*di_linidx;	/* and their lineages */
	uint64_t	di_nlins;
	uint64_t	di_nlin;	/* the dictionary's count */
	uint64_t	di_rgen;	/* the view's dtb_rgen */
	uint64_t	di_seq;		/* tw_install_seq to go in */
	/* MERGE's last install, see dct_pm_last_sync() */
	boolean_t	di_last;
	boolean_t	di_tko_swap;	/* put the new list in */
	uint64_t	di_tko_old;	/* the list it replaces */
	uint64_t	di_tko[DCT_TKO_WORDS];	/* the new words */
	uint64_t	di_tko_bytes;
	uint64_t	di_tko_dropped;	/* records it leaves off */
	uint64_t	di_prune_recs;	/* for prune_records */
	uint64_t	di_logseq;	/* batches to retire */
	dct_lholds_t	di_lh;		/* blocks di_lins go into */
} dct_install_t;

static void dct_install_free(dct_install_t *di);
static void dct_pm_last_sync(dct_install_t *di, uint64_t root,
    uint64_t pending, uint64_t freeing, uint64_t gen, dmu_tx_t *tx);
static void dct_log_retire(dsl_clonedup_t *dcl, objset_t *mos,
    uint64_t root, uint64_t below, int sub, dmu_tx_t *tx);

static void
dct_install_sync(void *arg, dmu_tx_t *tx)
{
	dct_install_t *di = arg;
	dsl_clonedup_t *dcl = di->di_dcl;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	hrtime_t start = gethrtime();
	char name[24];
	uint64_t ent[DCT_NSUB];
	uint64_t root;
	uint64_t ranges = 0;
	uint64_t pending = 0;
	uint64_t dict = 0;
	uint64_t nlin = 0;
	uint64_t freeing = 0;
	uint64_t gen = 0;
	boolean_t ok;
	boolean_t off;
	int err = 0;

	if (!dct_epoch_ok(tb, di->di_epoch) ||
	    dct_root_v(dcl, mos, &root) != 0 ||
	    dct_get(mos, root, DCT_ROOT_DISCARD, &err) != 0) {
		dct_install_free(di);
		return;
	}
	ranges = dct_get(mos, root, DCT_ROOT_RANGES, &err);
	pending = dct_get(mos, root, DCT_ROOT_PENDING, &err);
	dict = dct_get(mos, root, DCT_ROOT_DICT, &err);
	nlin = dct_get(mos, root, DCT_ROOT_LINEAGES, &err);
	freeing = dct_get(mos, root, DCT_ROOT_FREEING, &err);
	gen = dct_get(mos, root, DCT_ROOT_GEN, &err);
	dct_entries_get(mos, root, ent, &err);
	if (err != 0) {
		zfs_dbgmsg("clonedup: %s: a run's table install "
		    "cannot read the table, error %d, and was "
		    "dropped", spa_name(dp->dp_spa), err);
		dct_install_free(di);
		return;
	}
	/*
	 * A run that ended meanwhile no longer owns the dictionary's
	 * end, and records changed since the view would be lost.  A
	 * zthr that stopped waiting for this install has given up on
	 * it.  One that goes in says so under dcl_lock, so the zthr
	 * knows which happened.  The records it replaces and its new
	 * objects on pending come off first, see dct_ranges_off() and
	 * dct_objs_off(), and go back if it does not go in.
	 */
	mutex_enter(&tb->dtb_lock);
	ok = tb->dtb_rgen == di->di_rgen;
	mutex_exit(&tb->dtb_lock);
	if (ok) {
		err = dct_ranges_off(mos, ranges, di->di_old,
		    di->di_nold, tx);
	}
	if (ok && err == 0) {
		err = dct_objs_off(mos, pending, di->di_objs,
		    di->di_nobjs, tx);
		if (err != 0) {
			dct_ranges_put(mos, ranges, di->di_old,
			    di->di_nold, tx);
		}
	}
	if (err != 0 && err != EAGAIN) {
		zfs_dbgmsg("clonedup: %s: a run's table install "
		    "cannot read the table, error %d, and was "
		    "dropped", spa_name(dp->dp_spa), err);
		dct_install_free(di);
		return;
	}
	off = ok && err == 0;
	mutex_enter(&dcl->dcl_lock);
	if (off && dct_tw(dcl)->tw_active &&
	    di->di_seq == dct_tw(dcl)->tw_install_seq)
		dct_tw(dcl)->tw_install_ok = B_TRUE;
	else
		ok = B_FALSE;
	mutex_exit(&dcl->dcl_lock);
	if (!ok) {
		if (off) {
			dct_ranges_put(mos, ranges, di->di_old,
			    di->di_nold, tx);
			dct_objs_put(mos, pending, di->di_objs,
			    di->di_nobjs, tx);
		}
		zfs_dbgmsg("clonedup: %s: a run's table install "
		    "found the table changed, and was dropped",
		    spa_name(dp->dp_spa));
		dct_install_free(di);
		return;
	}
	for (uint64_t i = 0; dict != 0 && i < di->di_nlins; i++) {
		dmu_write(mos, dict, di->di_linidx[i] *
		    sizeof (dsl_clonedup_tlin_phys_t),
		    sizeof (dsl_clonedup_tlin_phys_t),
		    &di->di_lins[i], tx, 0);
	}
	if (di->di_nlin > nlin)
		dct_set(mos, root, DCT_ROOT_LINEAGES, di->di_nlin,
		    tx);
	for (uint64_t i = 0; i < di->di_nnew; i++) {
		dct_range_name(di->di_new[i].dcr_lo, name,
		    sizeof (name));
		VERIFY0(zap_update(mos, ranges, name,
		    sizeof (uint64_t), DCT_RANGE_WORDS,
		    &di->di_new[i], tx));
	}
	dct_rgen_bump(tb);
	gen = dct_gen_bump(tb, mos, root, gen, tx);
	for (uint64_t i = 0; i < di->di_nretire; i++)
		dct_retire(mos, freeing, di->di_retire[i], gen, tx);
	if (di->di_nretire > 0) {
		mutex_enter(&tb->dtb_lock);
		tb->dtb_freeing = B_TRUE;
		mutex_exit(&tb->dtb_lock);
	}
	if (di->di_last)
		dct_pm_last_sync(di, root, pending, freeing, gen, tx);
	for (int s = 0; s < DCT_NSUB; s++) {
		if (di->di_delta[s] < 0 &&
		    (uint64_t)-di->di_delta[s] > ent[s])
			ent[s] = 0;
		else
			ent[s] += di->di_delta[s];
	}
	dct_entries_set(mos, root, ent, tx);
	dct_set(mos, root, DCT_ROOT_TXG, tx->tx_txg, tx);
	dct_sync_time(dcl, start);
	dct_install_free(di);
}

/*
 * The TABLE phase.
 */
typedef struct dct_out {
	uint64_t	o_lo;
	uint64_t	o_bits;
	int64_t		o_in;		/* its input record, or -1 */
	boolean_t	o_overlay;	/* an overlay over its base */
	dct_bld_t	*o_bld[DCT_NSUB];	/* made when used */
	uint64_t	o_entries[DCT_NSUB];
	uint64_t	o_rehome;
	/* entries added less entries dropped, per sub-table */
	int64_t		o_delta[DCT_NSUB];
	/* the same for entries with the re-home bit */
	int64_t		o_rdelta;
} dct_out_t;

typedef struct dct_merge {
	dsl_clonedup_t	*m_dcl;
	dsl_clonedup_tw_t *m_tw;
	dct_writer_t	m_w;
	uint64_t	m_lo;		/* the partition */
	uint64_t	m_bits;
	boolean_t	m_overlay;	/* write an overlay */
	boolean_t	m_base;		/* read the base */
	const dsl_clonedup_range_t *m_in;
	uint64_t	m_nin;
	uint64_t	m_cbits;	/* container's bits */
	const dsl_clonedup_tview_t *m_v;	/* for its log */
	uint64_t	m_clo;		/* the keys the inputs hold */
	uint64_t	m_chi;
	dct_out_t	*m_out;
	uint_t		m_nout;
	uint_t		m_ocap;		/* m_out's room */
	int		m_olast;	/* the last key's output */
	/* a record per input record, see dct_route_per() */
	boolean_t	m_per;
	boolean_t	*m_rovl;	/* each input's o_overlay */
	uint64_t	m_ri;		/* the input routed last */
	uint64_t	m_added;
	uint64_t	m_dropped;
	uint64_t	m_set;
	uint64_t	m_moved;
	uint64_t	m_cut;		/* -q's base of dct_ocut() */
	dsl_clonedup_tlk_t *m_lk;	/* dct_merge_base() */
} dct_merge_t;

#define	DJ_DROP		0
#define	DJ_KEEP		1

/*
 * What becomes of entry e of sub-table s.  *subp is where it goes.
 * An entry of a lineage the dictionary lacks goes.
 */
static int
dct_judge(dct_merge_t *m, int s, const dsl_clonedup_tent_t *e,
    dsl_clonedup_tent_t *out, int *subp)
{
	*out = *e;
	*subp = s;
	if (DCT_LINEAGE(e) >= m->m_tw->tw_nlin)
		return (DJ_DROP);
	return (DJ_KEEP);
}

/* A new output at the end of m_out, zeroed. */
static dct_out_t *
dct_out_new(dct_merge_t *m)
{
	dct_out_t *o;

	if (m->m_nout == m->m_ocap) {
		uint_t ncap = MAX(16, m->m_ocap * 2);
		dct_out_t *no = kmem_zalloc(ncap * sizeof (*no),
		    KM_SLEEP);

		if (m->m_out != NULL) {
			memcpy(no, m->m_out,
			    m->m_nout * sizeof (*no));
			kmem_free(m->m_out,
			    m->m_ocap * sizeof (*no));
		}
		m->m_out = no;
		m->m_ocap = ncap;
	}
	o = &m->m_out[m->m_nout++];
	memset(o, 0, sizeof (*o));
	return (o);
}

/*
 * The output of key when each input record keeps its bounds: the
 * record that holds key, or else the largest aligned range in the
 * partition that holds key and no record.  An output is made when
 * its first key comes, and keys come in order, so a key the last
 * output does not hold goes to a new one.  UINT_MAX for a key
 * outside the partition, which no caller passes.
 */
static uint_t
dct_route_per(dct_merge_t *m, uint64_t key)
{
	const dsl_clonedup_range_t *r = m->m_in;
	uint64_t ga = m->m_lo;
	uint64_t gb = dct_hi(m->m_lo, m->m_bits);
	uint64_t lo = key;
	uint64_t bits = 64;
	boolean_t rec;
	dct_out_t *o;

	if (m->m_nout > 0) {
		o = &m->m_out[m->m_nout - 1];
		if (dct_in(key, o->o_lo, o->o_bits))
			return (m->m_nout - 1);
	}
	if (!dct_in(key, m->m_lo, m->m_bits))
		return (UINT_MAX);
	while (m->m_ri < m->m_nin && dct_hi(r[m->m_ri].dcr_lo,
	    r[m->m_ri].dcr_bits) < key)
		m->m_ri++;
	rec = m->m_ri < m->m_nin && r[m->m_ri].dcr_lo <= key;
	if (rec) {
		lo = r[m->m_ri].dcr_lo;
		bits = r[m->m_ri].dcr_bits;
	} else {
		if (m->m_ri > 0) {
			ga = dct_hi(r[m->m_ri - 1].dcr_lo,
			    r[m->m_ri - 1].dcr_bits) + 1;
		}
		if (m->m_ri < m->m_nin)
			gb = r[m->m_ri].dcr_lo - 1;
		while (bits > m->m_bits) {
			uint64_t plo = key &
			    ~(UINT64_MAX >> (bits - 1));

			if (plo < ga || dct_hi(plo, bits - 1) > gb)
				break;
			lo = plo;
			bits--;
		}
	}
	o = dct_out_new(m);
	o->o_lo = lo;
	o->o_bits = bits;
	o->o_in = rec ? (int64_t)m->m_ri : -1;
	o->o_overlay = rec && m->m_rovl[m->m_ri];
	return (m->m_nout - 1);
}

/*
 * Which output record a key goes to.  Each output takes a run of
 * keys, so once a key goes to another one, the builders of the one
 * before are finished, and hold no block while the rest is merged.
 */
static dct_out_t *
dct_route(dct_merge_t *m, uint64_t key)
{
	uint_t i;

	if (m->m_per) {
		i = dct_route_per(m, key);
		if (i == UINT_MAX)
			return (NULL);
	} else if (m->m_nout == 1 ||
	    dct_in(key, m->m_lo, m->m_bits)) {
		i = 0;
	} else {
		/* the first bit that differs names the sibling */
		uint64_t t = 65 - highbit64(key ^ m->m_lo);

		ASSERT3U(t, >, m->m_cbits);
		ASSERT3U(t, <=, m->m_bits);
		i = t - m->m_cbits;
	}
	if (m->m_olast >= 0 && (uint_t)m->m_olast != i) {
		for (int s = 0; s < DCT_NSUB; s++) {
			dct_bld_finish(&m->m_w,
			    m->m_out[m->m_olast].o_bld[s]);
		}
	}
	m->m_olast = i;
	return (&m->m_out[i]);
}

static dct_bld_t *
dct_out_bld(dct_merge_t *m, dct_out_t *o, int s)
{
	if (o->o_bld[s] == NULL) {
		o->o_bld[s] = dct_bld_new(&m->m_w,
		    m->m_tw->tw_policy);
	}
	return (o->o_bld[s]);
}

static void
dct_emit(dct_merge_t *m, dct_out_t *o, int s,
    const dsl_clonedup_tent_t *fin, const dct_kv_t *kv)
{
	dsl_clonedup_tent_t tomb;

	if (o == NULL)
		return;
	if (!o->o_overlay) {
		if (fin == NULL)
			return;
		dct_bld_put(&m->m_w, dct_out_bld(m, o, s), fin);
		o->o_entries[s]++;
		if (fin->dte_w[2] & DCT_W2_REHOME)
			o->o_rehome++;
		return;
	}
	if (fin != NULL) {
		o->o_entries[s]++;
		if (fin->dte_w[2] & DCT_W2_REHOME)
			o->o_rehome++;
	}
	if (m->m_base || (kv != NULL && kv->kv_base_ok)) {
		if (fin != NULL && kv != NULL && kv->kv_base_ok &&
		    dct_eq(fin, &kv->kv_base))
			return;
		if (fin == NULL && (kv == NULL || !kv->kv_base_ok))
			return;
	} else if (fin == NULL && (kv == NULL || (!kv->kv_ovl_ok &&
	    !kv->kv_log_ok))) {
		return;
	}
	if (fin != NULL) {
		dct_bld_put(&m->m_w, dct_out_bld(m, o, s), fin);
		return;
	}
	tomb = kv->kv_base_ok ? kv->kv_base : kv->kv_ovl_ok ?
	    kv->kv_ovl : kv->kv_log;
	tomb.dte_w[2] = DCT_W2_TOMB;
	tomb.dte_w[3] = 0;
	tomb.dte_w[1] &= ~DCT_OBJ_MAX;
	dct_bld_put(&m->m_w, dct_out_bld(m, o, s), &tomb);
}

static boolean_t dct_lq_ends(const dsl_clonedup_tw_t *tw,
    const dsl_clonedup_tent_t *e);

/* The cut of lineage lin outside a run, for -q's TABLE. */
static uint64_t
dct_q_cut(void *arg, uint64_t lin)
{
	const dct_merge_t *m = arg;
	const dsl_clonedup_tw_t *tw = m->m_tw;

	if (lin >= tw->tw_nlin)
		return (m->m_cut);
	return (dct_ocut(m->m_cut, &tw->tw_lin[lin]->dln_phys));
}

/*
 * A merge that writes only overlays does not read the base.  For a
 * key with a pick, a place or a stale mark, a point lookup reads the
 * base of each sub-table where the overlay and the log hold no entry,
 * so the rules of dct_merge_key() see a base entry as the old entry.
 * For -q it also reads the base where they hold none at or before
 * the cut, for kv_old.  kv_base_ok then says what the base holds.
 */
static void
dct_merge_base(dct_merge_t *m, dct_kv_t *kv,
    const dsl_clonedup_tent_t *key)
{
	dsl_clonedup_tw_t *tw = m->m_tw;
	const dsl_clonedup_range_t *r;

	if (m->m_base ||
	    (r = dct_view_range(m->m_v, DCT_KEY(key))) == NULL)
		return;
	for (int s = 0; s < DCT_NSUB; s++) {
		const dsl_clonedup_tlevel_t *lv =
		    &r->dcr_lv[s][DCT_BASE];
		boolean_t top = !kv[s].kv_ovl_ok && !kv[s].kv_log_ok;
		dsl_clonedup_tent_t x;

		if (!top && (tw->tw_walks || kv[s].kv_old_ok))
			continue;
		if (m->m_lk == NULL)
			m->m_lk = dsl_clonedup_tlk_create(m->m_dcl,
			    &tw->tw_rs);
		if (dct_seg_find(m->m_lk, s, lv->dtv_seg,
		    lv->dtv_fence, lv->dtv_count, DCT_KEY(key),
		    DCT_PROP16(key), &x) != 0)
			continue;
		kv[s].kv_base = x;
		kv[s].kv_base_ok = B_TRUE;
		if (top) {
			kv[s].kv_fin = x;
			kv[s].kv_fin_ok = !(x.dte_w[2] & DCT_W2_TOMB);
		}
		if (!tw->tw_walks)
			dct_kv_old(dct_q_cut, m, &kv[s], &x);
	}
}

/*
 * Whether -q writes no pick for a key: in a sub-table the newest
 * entry at or before the cut is live.
 */
static boolean_t
dct_q_keeps(const dsl_clonedup_tw_t *tw, const dct_kv_t *kv)
{
	for (int s = 0; s < DCT_NSUB; s++) {
		if (kv[s].kv_old_ok &&
		    !dct_lq_ends(tw, &kv[s].kv_old))
			return (B_TRUE);
	}
	return (B_FALSE);
}

/*
 * One key in the partition.  A group's pick replaces the old entry
 * unless that one is live, snapshot-held and in a live lineage.  A
 * spilled place adds an entry for a key the table lacks, and moves
 * an unshared entry the BRT now shares into the shared sub-table.
 * An entry LOOKUP found stale, st's mark, gives way to the pick or
 * the place, which then stays in the shared sub-table if the stale
 * entry was there.  With neither it is written with DCT_W2_REHOME,
 * so lookups skip it.  -q writes no pick for a key whose entry at or
 * before the cut is live, so the next default run, which indexes
 * -q's blocks again, finds the older copy.  The old entry may be in
 * a base the merge does not read, see dct_merge_base().
 */
static void
dct_merge_key(dct_merge_t *m, dct_out_t *o, dct_kv_t *kv,
    const dsl_clonedup_tent_t *key, dsl_clonedup_tcand_t *cand,
    dsl_clonedup_tent_t *spill, const dsl_clonedup_tstale_t *st)
{
	dsl_clonedup_tw_t *tw = m->m_tw;
	dsl_clonedup_tent_t out[DCT_NSUB];
	dsl_clonedup_tent_t fin[DCT_NSUB];
	boolean_t have[DCT_NSUB] = { B_FALSE, B_FALSE };
	boolean_t gone[DCT_NSUB] = { B_FALSE, B_FALSE };
	boolean_t had = B_FALSE;
	int sub;

	memset(out, 0, sizeof (out));
	memset(fin, 0, sizeof (fin));

	if (cand != NULL || spill != NULL || st != NULL)
		dct_merge_base(m, kv, key);
	if (cand != NULL && !tw->tw_walks && dct_q_keeps(tw, kv))
		cand = NULL;
	for (int s = 0; s < DCT_NSUB; s++) {
		int r;

		if (kv[s].kv_fin_ok)
			had = B_TRUE;
		if (!kv[s].kv_fin_ok || tw->tw_fresh)
			continue;
		r = dct_judge(m, s, &kv[s].kv_fin, &out[s], &sub);
		if (r != DJ_KEEP)
			continue;
		if (have[sub])
			continue;
		fin[sub] = out[s];
		have[sub] = B_TRUE;
		if (st != NULL && (st->dsk_flags & DSK_STALE(s)))
			gone[sub] = B_TRUE;
	}
	for (int s = 0; s < DCT_NSUB; s++) {
		if (!gone[s])
			continue;
		if (cand != NULL || spill != NULL) {
			have[s] = B_FALSE;
		} else if (!(fin[s].dte_w[2] & DCT_W2_REHOME)) {
			fin[s].dte_w[2] |= DCT_W2_REHOME;
			m->m_set++;
		}
	}

	if (cand != NULL) {
		boolean_t keep = have[DCT_SHARED] &&
		    (fin[DCT_SHARED].dte_w[2] & DCT_W2_SNAPHELD) &&
		    !(fin[DCT_SHARED].dte_w[2] & DCT_W2_REHOME) &&
		    dct_lin_alive(tw, DCT_LINEAGE(&fin[DCT_SHARED]));

		if (!keep)
			fin[DCT_SHARED] = cand->dtc_ent;
		have[DCT_SHARED] = B_TRUE;
		have[DCT_UNSHARED] = B_FALSE;
	} else if (spill != NULL) {
		if (((spill->dte_w[2] & DCT_W2_SHARED) ||
		    gone[DCT_SHARED]) && !have[DCT_SHARED]) {
			if (!have[DCT_UNSHARED] ||
			    (fin[DCT_UNSHARED].dte_w[2] &
			    DCT_W2_REHOME) || gone[DCT_SHARED])
				fin[DCT_SHARED] = *spill;
			else
				fin[DCT_SHARED] = fin[DCT_UNSHARED];
			have[DCT_SHARED] = B_TRUE;
			have[DCT_UNSHARED] = B_FALSE;
		} else if (tw->tw_all && !have[DCT_SHARED] &&
		    !have[DCT_UNSHARED]) {
			fin[DCT_UNSHARED] = *spill;
			have[DCT_UNSHARED] = B_TRUE;
		}
	}
	if (have[DCT_SHARED])
		have[DCT_UNSHARED] = B_FALSE;
	/* a stale entry no place took over stays, re-homed */
	for (int s = 0; s < DCT_NSUB; s++) {
		if (!gone[s] || have[DCT_SHARED] ||
		    have[DCT_UNSHARED])
			continue;
		if (!(fin[s].dte_w[2] & DCT_W2_REHOME))
			m->m_set++;
		fin[s].dte_w[2] |= DCT_W2_REHOME;
		have[s] = B_TRUE;
		break;
	}

	if ((have[DCT_SHARED] || have[DCT_UNSHARED]) && !had)
		m->m_added++;
	if (had && !have[DCT_SHARED] && !have[DCT_UNSHARED])
		m->m_dropped++;
	for (int s = 0; s < DCT_NSUB; s++) {
		o->o_delta[s] += (have[s] ? 1 : 0) -
		    (kv[s].kv_fin_ok ? 1 : 0);
		if (have[s] && (fin[s].dte_w[2] & DCT_W2_REHOME))
			o->o_rdelta++;
		if (kv[s].kv_fin_ok &&
		    (kv[s].kv_fin.dte_w[2] & DCT_W2_REHOME))
			o->o_rdelta--;
		dct_emit(m, o, s, have[s] ? &fin[s] : NULL, &kv[s]);
	}
}

typedef struct dct_mrun {
	dct_cur_t	mr_cu[DCT_NSUB];
	dct_kv_t	mr_head[DCT_NSUB];
	dct_kv_t	mr_kv[DCT_NSUB];
} dct_mrun_t;

static void
dct_merge_run(dct_merge_t *m, zthr_t *zthr)
{
	dsl_clonedup_t *dcl = m->m_dcl;
	dsl_clonedup_tw_t *tw = m->m_tw;
	dct_mrun_t *mr = kmem_alloc(sizeof (*mr), KM_SLEEP);
	dct_cur_t *cu = mr->mr_cu;
	dct_kv_t *head = mr->mr_head;
	boolean_t hv[DCT_NSUB];
	zfs_btree_index_t ci;
	zfs_btree_index_t si;
	zfs_btree_index_t ki;
	zfs_btree_index_t di;
	dsl_clonedup_tcand_t *cand;
	dsl_clonedup_tent_t *spill;
	dsl_clonedup_tstale_t *st;
	dsl_clonedup_tstale_t *sd;
	uint64_t nbad = tw->tw_rs.trs_nbad;
	uint64_t skips = tw->tw_rs.trs_skips;
	uint64_t n = 0;

	for (int s = 0; s < DCT_NSUB; s++) {
		const dsl_clonedup_tview_t *v = m->m_v;

		dct_cur_init(&cu[s], dcl, &tw->tw_rs, s, m->m_in,
		    m->m_nin, m->m_base);
		if (!tw->tw_walks) {
			cu[s].cu_cutf = dct_q_cut;
			cu[s].cu_cuta = m;
		}
		dct_cur_log(&cu[s], v->v_log[s], v->v_nlog[s],
		    v->v_fkey,
		    v->v_fepoch, m->m_clo, m->m_chi);
		hv[s] = dct_cur_next(&cu[s], &head[s]);
	}
	cand = zfs_btree_first(&tw->tw_cand, &ci);
	spill = zfs_btree_first(&tw->tw_spill, &si);
	st = zfs_btree_first(&tw->tw_stale, &ki);
	sd = zfs_btree_first(&tw->tw_stale, &di);

	for (;;) {
		const dsl_clonedup_tent_t *k = NULL;
		dsl_clonedup_tent_t key;
		dsl_clonedup_tent_t sek;
		dct_kv_t *kv = mr->mr_kv;
		dsl_clonedup_tcand_t *c = NULL;
		dsl_clonedup_tent_t *p = NULL;
		dsl_clonedup_tstale_t *sk = NULL;
		dct_out_t *o;

		/* the output would lack a block it passed */
		if (!tw->tw_fresh && (tw->tw_rs.trs_nbad != nbad ||
		    tw->tw_rs.trs_skips != skips)) {
			m->m_w.w_err = SET_ERROR(EIO);
			break;
		}
		if ((++n & 1023) == 0 && dct_stop(dcl, zthr)) {
			m->m_w.w_err = SET_ERROR(EINTR);
			break;
		}
		for (int s = 0; s < DCT_NSUB; s++) {
			if (hv[s] && (k == NULL ||
			    dct_cmp(dct_kv_key(&head[s]), k) < 0))
				k = dct_kv_key(&head[s]);
		}
		if (cand != NULL && (k == NULL ||
		    dct_cmp(&cand->dtc_ent, k) < 0))
			k = &cand->dtc_ent;
		if (spill != NULL && (k == NULL || dct_cmp(spill, k) <
		    0))
			k = spill;
		/* a stale mark's entry may be in a base not read */
		while (sd != NULL && (sd->dsk_key < m->m_lo ||
		    !(sd->dsk_flags & (DSK_STALE(DCT_SHARED) |
		    DSK_STALE(DCT_UNSHARED)))))
			sd = zfs_btree_next(&tw->tw_stale, &di, &di);
		if (sd != NULL &&
		    dct_in(sd->dsk_key, m->m_lo, m->m_bits)) {
			memset(&sek, 0, sizeof (sek));
			sek.dte_w[0] = sd->dsk_key;
			sek.dte_w[1] = (uint64_t)sd->dsk_prop16 <<
			    DCT_OBJ_BITS;
			if (k == NULL || dct_cmp(&sek, k) < 0)
				k = &sek;
		}
		if (k == NULL)
			break;
		/* k points at a head the cursors are about to move */
		key = *k;

		memset(kv, 0, sizeof (mr->mr_kv));
		for (int s = 0; s < DCT_NSUB; s++) {
			if (hv[s] && dct_cmp(dct_kv_key(&head[s]),
			    &key) == 0) {
				kv[s] = head[s];
				hv[s] = dct_cur_next(&cu[s],
				    &head[s]);
			}
		}
		if (cand != NULL && dct_cmp(&cand->dtc_ent, &key) ==
		    0) {
			c = cand;
			cand = zfs_btree_next(&tw->tw_cand, &ci, &ci);
		}
		if (spill != NULL && dct_cmp(spill, &key) == 0) {
			p = spill;
			spill = zfs_btree_next(&tw->tw_spill, &si,
			    &si);
		}
		while (st != NULL && (st->dsk_key < DCT_KEY(&key) ||
		    (st->dsk_key == DCT_KEY(&key) &&
		    st->dsk_prop16 < DCT_PROP16(&key))))
			st = zfs_btree_next(&tw->tw_stale, &ki, &ki);
		if (st != NULL && st->dsk_key == DCT_KEY(&key) &&
		    st->dsk_prop16 == DCT_PROP16(&key))
			sk = st;
		if (sd != NULL && sd->dsk_key == DCT_KEY(&key) &&
		    sd->dsk_prop16 == DCT_PROP16(&key))
			sd = zfs_btree_next(&tw->tw_stale, &di, &di);

		o = dct_route(m, DCT_KEY(&key));
		if (o == NULL)
			continue;
		if (!dct_in(DCT_KEY(&key), m->m_lo, m->m_bits)) {
			/* outside the partition: copied as it is */
			for (int s = 0; s < DCT_NSUB; s++) {
				dct_emit(m, o, s, kv[s].kv_fin_ok ?
				    &kv[s].kv_fin : NULL, &kv[s]);
			}
			continue;
		}
		dct_merge_key(m, o, kv, &key, c, p, sk);
	}
	for (int s = 0; s < DCT_NSUB; s++)
		dct_cur_fini(&cu[s]);
	kmem_free(mr, sizeof (*mr));
}

/*
 * Map each group's dataset to its lineage, DCT_HOLD_BATCH datasets a
 * config lock hold, and take the copy the apply used instead of a
 * pick it found stale.  A dataset destroyed since the walk gives no
 * entry.
 */
typedef struct dct_osmap {
	avl_node_t	om_node;
	uint64_t	om_objset;
	uint64_t	om_lin;
} dct_osmap_t;

static int
dct_osmap_compare(const void *a, const void *b)
{
	return (TREE_CMP(((const dct_osmap_t *)a)->om_objset,
	    ((const dct_osmap_t *)b)->om_objset));
}

/* Point group pick c at src, the copy the apply used instead. */
static void
dct_cand_take(dsl_clonedup_tcand_t *c, const dsl_clonedup_src_t *src)
{
	int64_t lb = (int64_t)src->dcs_birth + src->dcs_lboff;
	dsl_clonedup_tent_t *e = &c->dtc_ent;

	if (src->dcs_lboff == DCE_LBOFF_NONE || lb <= 0 ||
	    (uint64_t)lb > DCT_LBIRTH_MAX ||
	    src->dcs_object > DCT_OBJ_MAX ||
	    src->dcs_blkid > DCT_BLKID_MAX ||
	    (src->dcs_flags & DCE_F_REMOVED))
		return;
	e->dte_w[1] = src->dcs_object |
	    (DCT_PROP16(e) << DCT_OBJ_BITS);
	e->dte_w[2] = src->dcs_blkid;
	if (src->dcs_flags & DCE_F_SNAPHELD)
		e->dte_w[2] |= DCT_W2_SNAPHELD;
	if (!DVA_GET_GANG(&src->dcs_dva))
		e->dte_w[2] |= DCT_W2_NOGANG;
	if (src->dcs_flags & DCE_F_SPECIAL)
		e->dte_w[2] |= DCT_W2_SPECIAL;
	e->dte_w[3] = (uint64_t)lb;
	c->dtc_objset = src->dcs_objset;
	c->dtc_dva = src->dcs_dva;
	c->dtc_birth = src->dcs_birth;
}

/*
 * Give each candidate the lineage of its dataset, and drop the ones
 * whose dataset is gone.  When the zthr stops, a hold may have
 * failed for the stop, so nothing drops, and it returns EINTR.  A
 * hold of a dataset or its head that fails for a read drops nothing
 * either, and its error comes back.
 */
static int
dct_cand_resolve(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_pool_t *dp = dcl->dcl_dp;
	avl_tree_t map;
	zfs_btree_index_t idx;
	dsl_clonedup_tcand_t *c;
	dct_osmap_t *om;
	dct_osmap_t probe;
	void *cookie = NULL;
	uint64_t nmap = 0;
	uint64_t ndrop = 0;
	int rerr = 0;
	int err = 0;

	avl_create(&map, dct_osmap_compare, sizeof (dct_osmap_t),
	    offsetof(dct_osmap_t, om_node));
	for (c = zfs_btree_first(&tw->tw_cand, &idx); c != NULL;
	    c = zfs_btree_next(&tw->tw_cand, &idx, &idx)) {
		dsl_clonedup_src_t src;

		if (dsl_clonedup_table_lost(dcl, DCT_KEY(&c->dtc_ent),
		    c->dtc_prop, &c->dtc_dva, c->dtc_birth, &src))
			dct_cand_take(c, &src);
		probe.om_objset = c->dtc_objset;
		if (avl_find(&map, &probe, NULL) == NULL) {
			om = kmem_zalloc(sizeof (*om), KM_SLEEP);
			om->om_objset = c->dtc_objset;
			om->om_lin = UINT64_MAX;
			avl_add(&map, om);
			nmap++;
		}
	}

	om = avl_first(&map);
	while (om != NULL) {
		dsl_pool_config_enter(dp, FTAG);
		for (int i = 0; i < DCT_HOLD_BATCH && om !=
		    NULL; i++) {
			dsl_dataset_t *ds;
			int herr;

			herr = dsl_dataset_hold_obj(dp, om->om_objset,
			    FTAG, &ds);
			if (herr == 0) {
				om->om_lin = dct_lin_of_ds(dcl, ds,
				    &rerr);
				dsl_dataset_rele(ds, FTAG);
			} else if (dct_read_failed(herr)) {
				rerr = herr;
			}
			om = AVL_NEXT(&map, om);
		}
		dsl_pool_config_exit(dp, FTAG);
	}
	if (dct_stop(dcl, zthr)) {
		err = SET_ERROR(EINTR);
		goto out;
	}
	if (rerr != 0) {
		err = rerr;
		goto out;
	}

	for (c = zfs_btree_first(&tw->tw_cand, &idx); c != NULL;
	    c = zfs_btree_next(&tw->tw_cand, &idx, &idx)) {
		probe.om_objset = c->dtc_objset;
		om = avl_find(&map, &probe, NULL);
		if (om == NULL || om->om_lin > DCT_LINEAGE_MAX) {
			c->dtc_objset = 0;
			ndrop++;
			continue;
		}
		c->dtc_ent.dte_w[3] = DCT_LBIRTH(&c->dtc_ent) |
		    (om->om_lin << DCT_LBIRTH_BITS);
	}
	/* no dataset is object 0, so 0 marks the ones to drop */
	if (ndrop != 0) {
		dsl_clonedup_tent_t *gone = vmem_alloc(ndrop *
		    sizeof (*gone), KM_SLEEP);
		uint64_t k = 0;

		for (c = zfs_btree_first(&tw->tw_cand, &idx); c !=
		    NULL; c = zfs_btree_next(&tw->tw_cand, &idx,
		    &idx)) {
			if (c->dtc_objset == 0 && k < ndrop)
				gone[k++] = c->dtc_ent;
		}
		mutex_enter(&dcl->dcl_lock);
		for (uint64_t i = 0; i < k; i++) {
			dsl_clonedup_tcand_t pr;

			memset(&pr, 0, sizeof (pr));
			pr.dtc_ent = gone[i];
			zfs_btree_remove(&tw->tw_cand, &pr);
		}
		dct_mem_sync(dcl);
		mutex_exit(&dcl->dcl_lock);
		vmem_free(gone, ndrop * sizeof (*gone));
	}
out:
	while ((om = avl_destroy_nodes(&map, &cookie)) != NULL)
		kmem_free(om, sizeof (*om));
	avl_destroy(&map);
	if (ndrop != 0) {
		zfs_dbgmsg("clonedup: %s: %llu of %llu datasets of "
		    "the partition's groups are gone",
		    spa_name(dp->dp_spa), (u_longlong_t)ndrop,
		    (u_longlong_t)nmap);
	}
	return (err);
}

/* Count key against the record of r[] that holds it, if any. */
static void
dct_rec_note(const dsl_clonedup_range_t *r, uint64_t n, uint64_t *ip,
    uint64_t key, uint64_t *chg)
{
	while (*ip < n &&
	    dct_hi(r[*ip].dcr_lo, r[*ip].dcr_bits) < key)
		(*ip)++;
	if (*ip < n && r[*ip].dcr_lo <= key)
		chg[*ip]++;
}

/*
 * Each input record's share of the changes, for its own 1/8 rule:
 * the groups, the places and the marked keys that fall in it, and
 * its share of each batch, one at least.
 */
static void
dct_rec_changes(dct_merge_t *m, uint64_t *chg)
{
	dsl_clonedup_tw_t *tw = m->m_tw;
	const dsl_clonedup_tview_t *v = m->m_v;
	const dsl_clonedup_range_t *r = m->m_in;
	uint64_t n = m->m_nin;
	zfs_btree_index_t idx;
	dsl_clonedup_tcand_t *c;
	dsl_clonedup_tent_t *e;
	dsl_clonedup_tstale_t *st;
	uint64_t i = 0;

	for (c = zfs_btree_first(&tw->tw_cand, &idx); c != NULL;
	    c = zfs_btree_next(&tw->tw_cand, &idx, &idx))
		dct_rec_note(r, n, &i, DCT_KEY(&c->dtc_ent), chg);
	i = 0;
	for (e = zfs_btree_first(&tw->tw_spill, &idx); e != NULL;
	    e = zfs_btree_next(&tw->tw_spill, &idx, &idx))
		dct_rec_note(r, n, &i, DCT_KEY(e), chg);
	i = 0;
	for (st = zfs_btree_first(&tw->tw_stale, &idx); st != NULL;
	    st = zfs_btree_next(&tw->tw_stale, &idx, &idx))
		dct_rec_note(r, n, &i, st->dsk_key, chg);
	for (i = 0; i < n; i++) {
		for (int s = 0; s < DCT_NSUB; s++) {
			for (uint_t b = 0; b < v->v_nlog[s]; b++) {
				chg[i] += MAX(1, dct_shr(
				    v->v_log[s][b].dtg_count,
				    r[i].dcr_bits));
			}
		}
	}
}

/* Entries one txg of w takes.  The zthr splits a larger record. */
static uint64_t
dct_rec_target(const dct_writer_t *w)
{
	return (MAX(DCT_PER_BLK, w->w_limit /
	    sizeof (dsl_clonedup_tent_t)));
}

/*
 * Whether output o changes the records: a new base always does, if
 * it replaces a record, and otherwise where it holds entries.  An
 * overlay does once either the old or the new one holds any.
 */
static boolean_t
dct_out_changed(const dct_out_t *o, const dsl_clonedup_range_t *old)
{
	if (!o->o_overlay && old != NULL)
		return (B_TRUE);
	for (int s = 0; s < DCT_NSUB; s++) {
		if (o->o_bld[s] != NULL && o->o_bld[s]->b_count > 0)
			return (B_TRUE);
		if (o->o_overlay &&
		    old->dcr_lv[s][DCT_OVERLAY].dtv_seg != 0)
			return (B_TRUE);
	}
	return (B_FALSE);
}

/* The record output o becomes, and the objects it names. */
static void
dct_install_out(dct_merge_t *m, dct_install_t *di, dct_out_t *o,
    const dsl_clonedup_range_t *old)
{
	dsl_clonedup_range_t *nr = &di->di_new[di->di_nnew];
	int lv = o->o_overlay ? DCT_OVERLAY : DCT_BASE;

	if (o->o_overlay)
		*nr = *old;
	else
		memset(nr, 0, sizeof (*nr));
	/* without the base, count what the overlay changed */
	if (o->o_overlay && !m->m_base) {
		int64_t rh = (int64_t)old->dcr_rehome + o->o_rdelta;

		for (int s = 0; s < DCT_NSUB; s++) {
			int64_t n = (int64_t)old->dcr_entries[s] +
			    o->o_delta[s];

			o->o_entries[s] = n > 0 ? (uint64_t)n : 0;
		}
		o->o_rehome = rh > 0 ? (uint64_t)rh : 0;
	}
	nr->dcr_lo = o->o_lo;
	nr->dcr_bits = o->o_bits;
	nr->dcr_rehome = o->o_rehome;
	for (int s = 0; s < DCT_NSUB; s++) {
		dct_bld_t *b = o->o_bld[s];
		dsl_clonedup_tlevel_t *v = &nr->dcr_lv[s][lv];

		nr->dcr_entries[s] = o->o_entries[s];
		di->di_delta[s] += o->o_entries[s];
		memset(v, 0, sizeof (*v));
		if (b == NULL || b->b_count == 0 || b->b_seg == 0)
			continue;
		v->dtv_seg = b->b_seg;
		v->dtv_fence = b->b_fence;
		v->dtv_count = b->b_count;
		v->dtv_policy = b->b_policy;
		di->di_objs[di->di_nobjs++] = b->b_seg;
		di->di_objs[di->di_nobjs++] = b->b_fence;
	}
	if (o->o_overlay || nr->dcr_entries[DCT_SHARED] +
	    nr->dcr_entries[DCT_UNSHARED] > 0)
		di->di_nnew++;
}

/* What the old record r gives up to an overlay or a new base. */
static void
dct_install_old(dct_install_t *di, const dsl_clonedup_range_t *r,
    boolean_t overlay)
{
	for (int s = 0; s < DCT_NSUB; s++) {
		di->di_delta[s] -= r->dcr_entries[s];
		for (int l = 0; l < DCT_NLEVEL; l++) {
			const dsl_clonedup_tlevel_t *v =
			    &r->dcr_lv[s][l];

			if ((overlay && l == DCT_BASE) ||
			    v->dtv_seg == 0)
				continue;
			di->di_retire[di->di_nretire++] = v->dtv_seg;
			di->di_retire[di->di_nretire++] =
			    v->dtv_fence;
		}
	}
}

/*
 * Copies of the dictionary records the run changed, so the install
 * writes them without reading the run's state from syncing context.
 * The run writes them again at its end.
 */
static void
dct_install_lins(dsl_clonedup_t *dcl, dct_install_t *di)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	uint64_t n = 0;

	for (uint64_t i = 0; i < tw->tw_nlin; i++) {
		if (tw->tw_lin[i]->dln_run & DLN_DIRTY)
			n++;
	}
	di->di_nlin = tw->tw_nlin;
	di->di_nlins = n;
	if (n == 0)
		return;
	di->di_lins = vmem_alloc(n * sizeof (*di->di_lins), KM_SLEEP);
	di->di_linidx = vmem_alloc(n * sizeof (uint64_t), KM_SLEEP);
	n = 0;
	for (uint64_t i = 0; i < tw->tw_nlin; i++) {
		if (!(tw->tw_lin[i]->dln_run & DLN_DIRTY))
			continue;
		di->di_lins[n] = tw->tw_lin[i]->dln_phys;
		di->di_linidx[n] = i;
		n++;
	}
}

static dct_install_t *
dct_install_new(dct_merge_t *m, const dsl_clonedup_range_t *in,
    uint64_t count)
{
	dct_install_t *di = kmem_zalloc(sizeof (*di), KM_SLEEP);
	uint64_t nold = MAX(1, count);
	uint_t nout = MAX(1, m->m_nout);

	di->di_dcl = m->m_dcl;
	di->di_epoch = m->m_tw->tw_epoch;
	di->di_rgen = m->m_v->v_rgen;
	di->di_nout = nout;
	di->di_count = count;
	di->di_old = kmem_zalloc(nold * sizeof (*in), KM_SLEEP);
	di->di_new = kmem_zalloc(nout * sizeof (*in), KM_SLEEP);
	di->di_retire = kmem_zalloc(nold * DCT_NSUB * DCT_NLEVEL * 2 *
	    sizeof (uint64_t), KM_SLEEP);
	di->di_objs = kmem_zalloc(nout * DCT_NSUB * 2 *
	    sizeof (uint64_t), KM_SLEEP);
	if (!m->m_per) {
		if (count > 0)
			memcpy(di->di_old, in, count * sizeof (*in));
		/* an overlay replaces its record in place */
		di->di_nold = m->m_overlay ? 0 : count;
		for (uint_t i = 0; i < m->m_nout; i++)
			dct_install_out(m, di, &m->m_out[i], in);
		for (uint64_t i = 0; i < count; i++)
			dct_install_old(di, &in[i], m->m_overlay);
	}
	/* each record an output changes, and the new ones */
	for (uint_t i = 0; m->m_per && i < m->m_nout; i++) {
		dct_out_t *o = &m->m_out[i];
		const dsl_clonedup_range_t *old = o->o_in < 0 ? NULL :
		    &in[o->o_in];

		if (!dct_out_changed(o, old))
			continue;
		if (old != NULL) {
			di->di_old[di->di_nold++] = *old;
			dct_install_old(di, old, o->o_overlay);
		}
		dct_install_out(m, di, o, old);
	}
	dct_install_lins(m->m_dcl, di);
	return (di);
}

static void
dct_install_free(dct_install_t *di)
{
	uint64_t nold = MAX(1, di->di_count);
	uint_t nout = di->di_nout;

	kmem_free(di->di_old, nold * sizeof (dsl_clonedup_range_t));
	kmem_free(di->di_new, nout * sizeof (dsl_clonedup_range_t));
	kmem_free(di->di_retire, nold * DCT_NSUB * DCT_NLEVEL * 2 *
	    sizeof (uint64_t));
	kmem_free(di->di_objs, nout * DCT_NSUB * 2 *
	    sizeof (uint64_t));
	if (di->di_nlins > 0) {
		vmem_free(di->di_lins,
		    di->di_nlins * sizeof (*di->di_lins));
		vmem_free(di->di_linidx, di->di_nlins *
		    sizeof (uint64_t));
	}
	dct_lh_rele(&di->di_lh);
	kmem_free(di, sizeof (*di));
}

/*
 * The right to rewrite range records, which a run's TABLE phase and
 * a receive's fold take in turn.  A run waits for a fold, a fold does
 * not wait.
 */
static boolean_t
dct_ranges_enter(dsl_clonedup_t *dcl, zthr_t *zthr, boolean_t wait)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;

	for (;;) {
		mutex_enter(&tb->dtb_lock);
		if (!tb->dtb_ranges_busy) {
			tb->dtb_ranges_busy = B_TRUE;
			mutex_exit(&tb->dtb_lock);
			return (B_TRUE);
		}
		if (!wait) {
			mutex_exit(&tb->dtb_lock);
			return (B_FALSE);
		}
		(void) cv_timedwait(&tb->dtb_cv, &tb->dtb_lock,
		    ddi_get_lbolt() + MSEC_TO_TICK(100));
		mutex_exit(&tb->dtb_lock);
		if (dct_stop(dcl, zthr))
			return (B_FALSE);
	}
}

static void
dct_ranges_exit(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;

	mutex_enter(&tb->dtb_lock);
	tb->dtb_ranges_busy = B_FALSE;
	cv_broadcast(&tb->dtb_cv);
	mutex_exit(&tb->dtb_lock);
}

static boolean_t
dct_cancelled(zthr_t *zthr)
{
	return (zthr != NULL && zthr_iscurthread(zthr) &&
	    zthr_iscancelled(zthr));
}

/*
 * Whether the zthr leaves the phase to come back to it: when it is
 * cancelled, while the pool is suspended, as zpool clear lets the
 * phase run again, see dct_nap(), and while the pool shuts down, as
 * spa_async_suspend() cancels the zthr after it.  The phase does not
 * count as done.
 */
static boolean_t
dct_comeback(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	spa_t *spa = dcl->dcl_dp->dp_spa;

	return (zthr != NULL && zthr_iscurthread(zthr) &&
	    (zthr_iscancelled(zthr) || spa_suspended(spa) ||
	    spa_shutting_down(spa)) && tw->tw_active &&
	    tw->tw_epoch == dcl->dcl_tbl->dtb_epoch);
}

/*
 * While the pool is suspended, work that stopped for it waits in
 * the zthr for zpool clear, so the zthr does not call it again at
 * once.  spa_async_suspend(), which cancels the zthr, ends the wait.
 */
static void
dct_nap(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	spa_t *spa = dcl->dcl_dp->dp_spa;

	while (spa_suspended(spa) && !spa_shutting_down(spa) &&
	    !dct_cancelled(zthr))
		delay(MAX(1, MSEC_TO_TICK(10)));
}

static int dct_discard(dsl_pool_t *dp, uint64_t root, dmu_tx_t *tx);

/*
 * Discard the table under root while dict is its dictionary, in
 * syncing context, see dct_lin_bad().  offp, when not NULL, is the
 * offset of a block whose hold failed in open context.  The pool
 * suspends only once a write of the sync thread fails, so that hold
 * may have failed on a device that has come back since.  The block
 * is held again first, and one that reads keeps the table.
 */
static void
dct_lin_discard(dsl_pool_t *dp, uint64_t root, uint64_t dict,
    const uint64_t *offp, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	int err = 0;

	if (dct_get(mos, root, DCT_ROOT_DISCARD, &err) != 0 ||
	    dct_get(mos, root, DCT_ROOT_DICT, &err) != dict ||
	    err != 0)
		return;
	if (offp != NULL) {
		dmu_buf_t *db;

		err = dmu_buf_hold(mos, dict, *offp, FTAG, &db,
		    DMU_READ_NO_PREFETCH);
		if (err == 0) {
			dmu_buf_rele(db, FTAG);
			zfs_dbgmsg("clonedup: %s: a block of the "
			    "dictionary reads again, and the table "
			    "stays", spa_name(dp->dp_spa));
		}
		if (!dct_read_failed(err))
			return;
	}
	if (dct_discard(dp, root, tx) != 0)
		return;
	zfs_dbgmsg("clonedup: %s: a block of the dictionary does not "
	    "read, discarding the table", spa_name(dp->dp_spa));
}

typedef struct dct_lbad {
	dsl_clonedup_t	*lb_dcl;
	uint64_t	lb_dict;
	uint64_t	lb_off;	/* the block that did not read */
} dct_lbad_t;

static void
dct_lin_bad_sync(void *arg, dmu_tx_t *tx)
{
	dct_lbad_t *lb = arg;
	dsl_clonedup_t *dcl = lb->lb_dcl;
	uint64_t root;

	if (dct_root_v(dcl, dcl->dcl_dp->dp_meta_objset,
	    &root) == 0) {
		dct_lin_discard(dcl->dcl_dp, root, lb->lb_dict,
		    &lb->lb_off, tx);
	}
	kmem_free(lb, sizeof (*lb));
}

/*
 * The block of dictionary dict that record idx is in, which a write
 * of single records covers, does not read, see dct_lholds_t.  The
 * zthr comes back to the phase when dct_comeback() holds.  Otherwise
 * a sync task holds the block again and discards the table, which is
 * never repaired, if that hold fails too, and the zthr waits for it.
 * After a discard the run goes on without the table, and the next
 * run makes a new one.  Returns err.
 */
static int
dct_lin_bad(dsl_clonedup_t *dcl, zthr_t *zthr, uint64_t dict,
    uint64_t idx, const char *who, int err)
{
	dsl_pool_t *dp = dcl->dcl_dp;
	dct_lbad_t *lb;
	uint64_t txg = 0;

	if (dct_comeback(dcl, zthr))
		return (err);
	DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
	zfs_dbgmsg("clonedup: %s: %s cannot read the dictionary, "
	    "error %d", spa_name(dp->dp_spa), who, err);
	lb = kmem_alloc(sizeof (*lb), KM_SLEEP);
	lb->lb_dcl = dcl;
	lb->lb_dict = dict;
	lb->lb_off = idx * sizeof (dsl_clonedup_tlin_phys_t);
	if (dct_dispatch(dp, dct_lin_bad_sync, lb, &txg) != 0)
		kmem_free(lb, sizeof (*lb));
	else if (zthr != NULL)
		(void) dct_wait(dcl, zthr, txg);
	return (err);
}

/*
 * Hold the dictionary blocks the install writes records into, before
 * it goes to sync.  A block that does not read goes to dct_lin_bad().
 */
static int
dct_install_hold(dct_install_t *di, zthr_t *zthr, uint64_t dict,
    const char *who)
{
	dsl_clonedup_t *dcl = di->di_dcl;
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	int err;

	for (uint64_t i = 0; dict != 0 && i < di->di_nlins; i++) {
		err = dct_lh_add(mos, dict, di->di_linidx[i],
		    &di->di_lh);
		if (err != 0) {
			return (dct_lin_bad(dcl, zthr, dict,
			    di->di_linidx[i], who, err));
		}
	}
	return (0);
}

/*
 * Whether tw_stale's record st makes a takeover, and its record.
 * Under a filled scope all it does when LOOKUP found the key's
 * shared entry stale or damage hid the key, and the key has a pick
 * or a place.  The dsize is that of the pick's DVA, or the one the
 * order pass stored for the singleton.
 */
static boolean_t
dct_tko_rec(dsl_clonedup_t *dcl, const dsl_clonedup_tstale_t *st,
    dsl_clonedup_ttake_t *tk)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	spa_t *spa = dcl->dcl_dp->dp_spa;
	dsl_clonedup_tcand_t cp;
	dsl_clonedup_tcand_t *c;

	if (!tw->tw_all || tw->tw_fill || !(st->dsk_flags &
	    (DSK_STALE(DCT_SHARED) | DSK_HIDDEN)))
		return (B_FALSE);
	memset(&cp, 0, sizeof (cp));
	cp.dtc_ent.dte_w[0] = st->dsk_key;
	cp.dtc_ent.dte_w[1] = (uint64_t)st->dsk_prop16 <<
	    DCT_OBJ_BITS;
	tk->dtk_key = st->dsk_key;
	c = zfs_btree_find(&tw->tw_cand, &cp, NULL);
	if (c != NULL) {
		tk->dtk_prop = c->dtc_prop;
		spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
		tk->dtk_dsize = dva_get_dsize_sync(spa, &c->dtc_dva);
		spa_config_exit(spa, SCL_VDEV, FTAG);
		return (B_TRUE);
	}
	if (zfs_btree_find(&tw->tw_spill, &cp.dtc_ent, NULL) == NULL)
		return (B_FALSE);
	tk->dtk_prop = st->dsk_prop;
	tk->dtk_dsize = (st->dsk_flags & DSK_DSIZE) ?
	    st->dsk_dsize : 0;
	return (B_TRUE);
}

/*
 * The takeover list.  TABLE writes its records after the last one
 * counted, with the table writer, and a sync task of its own then
 * counts them, so sync time does not grow with the list.  A crash
 * before the count leaves records past it, which the restart's
 * TABLE writes over.  A TABLE whose records do not all go on the
 * list installs nothing, see dct_table().
 */
typedef struct dct_tkot {
	dsl_clonedup_t	*tt_dcl;
	uint64_t	tt_epoch;
	uint64_t	tt_obj;		/* the list */
	uint64_t	tt_count;	/* what they follow */
	uint64_t	tt_n;		/* records TABLE writes */
	uint64_t	tt_bytes;	/* their dsize */
	uint64_t	tt_run;		/* for DCT_TKO_RUN */
	uint64_t	tt_pos;		/* for DCT_TKO_POS */
} dct_tkot_t;

/* Make the list, put it on "pending" and set "takeover". */
static void
dct_tko_create_sync(void *arg, dmu_tx_t *tx)
{
	dct_tkot_t *tt = arg;
	dsl_clonedup_t *dcl = tt->tt_dcl;
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t tko[DCT_TKO_WORDS];
	uint64_t txg = dmu_tx_get_txg(tx);
	uint64_t root;
	uint64_t pending = 0;
	int err = 0;

	if (dct_epoch_ok(dcl->dcl_tbl, tt->tt_epoch) &&
	    dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_DISCARD, &err) == 0 &&
	    (pending = dct_get(mos, root, DCT_ROOT_PENDING, &err)) !=
	    0 && err == 0 && dct_tko_get(mos, root, tko) == ENOENT) {
		uint64_t obj = dmu_object_alloc(mos,
		    DMU_OTN_UINT64_DATA, DCT_BLKSZ, DMU_OT_NONE, 0,
		    tx);

		tko[DCT_TKO_OBJ] = obj;
		tko[DCT_TKO_TXG] = txg;
		dmu_write(mos, obj, 0, sizeof (txg), &txg, tx, 0);
		VERIFY0(zap_add_int(mos, pending, obj, tx));
		VERIFY0(zap_update(mos, root, DCT_ROOT_TAKEOVER,
		    sizeof (uint64_t), DCT_TKO_WORDS, tko, tx));
	}
	kmem_free(tt, sizeof (*tt));
}

/*
 * Count the records a TABLE wrote, while "takeover" still names the
 * list they went to with the count they follow.
 */
static void
dct_tko_count_sync(void *arg, dmu_tx_t *tx)
{
	dct_tkot_t *tt = arg;
	dsl_clonedup_t *dcl = tt->tt_dcl;
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t tko[DCT_TKO_WORDS];
	uint64_t root;
	uint64_t bytes = 0;
	boolean_t live = B_FALSE;
	int err = 0;
	int terr = 0;

	if (!dct_epoch_ok(dcl->dcl_tbl, tt->tt_epoch)) {
		kmem_free(tt, sizeof (*tt));
		return;
	}
	if ((err = dct_root_v(dcl, mos, &root)) == 0) {
		live = dct_get(mos, root, DCT_ROOT_DISCARD,
		    &err) == 0;
		bytes = dct_get(mos, root, DCT_ROOT_TAKEOVER_BYTES,
		    &err);
		terr = dct_tko_get(mos, root, tko);
		if (dct_read_failed(terr) && err == 0)
			err = terr;
	}
	/* TABLE does not see the count fail, see dct_epoch_move() */
	if (err != 0)
		dct_epoch_move(dcl->dcl_tbl);
	if (live && err == 0 && terr == 0 &&
	    tko[DCT_TKO_OBJ] == tt->tt_obj &&
	    tko[DCT_TKO_COUNT] == tt->tt_count) {
		tko[DCT_TKO_COUNT] += tt->tt_n;
		tko[DCT_TKO_RUN] = tt->tt_run;
		tko[DCT_TKO_POS] = tt->tt_pos;
		VERIFY0(zap_update(mos, root, DCT_ROOT_TAKEOVER,
		    sizeof (uint64_t), DCT_TKO_WORDS, tko, tx));
		dct_set(mos, root, DCT_ROOT_TAKEOVER_BYTES,
		    bytes + tt->tt_bytes, tx);
		DCL_BUMP(dcl, DCK_TABLE_TAKEOVERS, tt->tt_n);
	}
	kmem_free(tt, sizeof (*tt));
}

static int dct_tko_tail(objset_t *mos, const uint64_t *tko,
    uint64_t n, dct_lholds_t *lh);

/*
 * Drop a list whose tail does not read, while "takeover" still names
 * it with the count TABLE read.  table_takeovers_dropped counts its
 * records, and the list goes with the next cleanup.  The tail of
 * tt_n records is held again first, see dct_lin_discard(), and a
 * tail that reads keeps the list.
 */
static void
dct_tko_bad_sync(void *arg, dmu_tx_t *tx)
{
	dct_tkot_t *tt = arg;
	dsl_clonedup_t *dcl = tt->tt_dcl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	dct_lholds_t lh = { 0 };
	uint64_t tko[DCT_TKO_WORDS];
	uint64_t root;
	int err = 0;

	if (!dct_epoch_ok(dcl->dcl_tbl, tt->tt_epoch) ||
	    dct_root_v(dcl, mos, &root) != 0 ||
	    dct_get(mos, root, DCT_ROOT_DISCARD, &err) != 0 ||
	    err != 0 || dct_tko_get(mos, root, tko) != 0 ||
	    tko[DCT_TKO_OBJ] != tt->tt_obj ||
	    tko[DCT_TKO_COUNT] != tt->tt_count)
		goto out;
	err = dct_tko_tail(mos, tko, tt->tt_n, &lh);
	dct_lh_rele(&lh);
	if (err == 0) {
		zfs_dbgmsg("clonedup: %s: the takeover list reads "
		    "again, and TABLE keeps it",
		    spa_name(dp->dp_spa));
	} else if (dct_read_failed(err)) {
		dct_tko_drop(mos, root, tx);
		DCL_BUMP(dcl, DCK_TABLE_TAKEOVERS_DROPPED,
		    tt->tt_count);
		zfs_dbgmsg("clonedup: %s: the takeover list does not "
		    "read, and TABLE drops it with its %llu records",
		    spa_name(dp->dp_spa), (u_longlong_t)tt->tt_count);
	}
out:
	kmem_free(tt, sizeof (*tt));
}

/*
 * The words of "takeover", in open context.  The first TABLE that
 * needs the list makes it and waits for its txg.
 */
static int
dct_tko_list(dsl_clonedup_t *dcl, zthr_t *zthr, uint64_t *tko)
{
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	dct_tkot_t *tt;
	uint64_t root;
	uint64_t txg = 0;
	int err;

	if ((err = dct_root_v(dcl, mos, &root)) != 0)
		return (err);
	err = dct_tko_get(mos, root, tko);
	if (err == ENOENT) {
		tt = kmem_zalloc(sizeof (*tt), KM_SLEEP);
		tt->tt_dcl = dcl;
		tt->tt_epoch = dct_tw(dcl)->tw_epoch;
		err = dct_dispatch(dp, dct_tko_create_sync, tt, &txg);
		if (err != 0) {
			kmem_free(tt, sizeof (*tt));
			return (err);
		}
		if ((err = dct_wait(dcl, zthr, txg)) != 0)
			return (err);
		err = dct_tko_get(mos, root, tko);
	}
	if (err == 0 && tko[DCT_TKO_OBJ] == 0)
		err = SET_ERROR(ENOENT);
	return (err);
}

/* The records being written, a block of the list at a time. */
typedef struct dct_tkow {
	dct_writer_t	kw_w;
	dct_bld_t	*kw_b;
	uint8_t		*kw_buf;	/* the block being filled */
	uint64_t	kw_off;		/* where kw_buf goes */
	uint64_t	kw_len;
} dct_tkow_t;

static void
dct_tko_flush(dct_tkow_t *kw)
{
	if (kw->kw_len == 0)
		return;
	dct_queue(&kw->kw_w, kw->kw_b, B_FALSE, kw->kw_off,
	    kw->kw_len, kw->kw_buf, DCT_BLKSZ);
	kw->kw_off += kw->kw_len;
	kw->kw_len = 0;
	kw->kw_buf = NULL;
}

/* Put one record, which may cross the end of a block. */
static void
dct_tko_put(dct_tkow_t *kw, const dsl_clonedup_ttake_t *tk)
{
	const uint8_t *src = (const uint8_t *)tk;
	uint64_t left = sizeof (*tk);

	while (left > 0) {
		uint64_t end = P2ROUNDUP(kw->kw_off + 1, DCT_BLKSZ);
		uint64_t len = MIN(left,
		    end - kw->kw_off - kw->kw_len);

		if (kw->kw_buf == NULL)
			kw->kw_buf = vmem_alloc(DCT_BLKSZ, KM_SLEEP);
		memcpy(kw->kw_buf + kw->kw_len, src, len);
		kw->kw_len += len;
		src += len;
		left -= len;
		if (kw->kw_off + kw->kw_len == end)
			dct_tko_flush(kw);
	}
}

/*
 * Hold in lh the blocks of the list that n records after its count
 * only partly cover, see dct_lholds_t.  The builder that writes the
 * records lets them go when its last write is done.  A block past the
 * list's end holds as a hole.  A block that does not read leaves lh
 * empty.
 */
static int
dct_tko_tail(objset_t *mos, const uint64_t *tko, uint64_t n,
    dct_lholds_t *lh)
{
	uint64_t off = sizeof (uint64_t) +
	    tko[DCT_TKO_COUNT] * sizeof (dsl_clonedup_ttake_t);
	uint64_t end = off + n * sizeof (dsl_clonedup_ttake_t);
	uint64_t first = P2ALIGN_TYPED(off, DCT_BLKSZ, uint64_t);
	uint64_t last = P2ALIGN_TYPED(end - 1, DCT_BLKSZ, uint64_t);
	int err = 0;

	if (off != first || end < first + DCT_BLKSZ)
		err = dct_lh_hold(mos, tko[DCT_TKO_OBJ], first, lh);
	if (err == 0 && last != first &&
	    P2PHASE(end, DCT_BLKSZ) != 0)
		err = dct_lh_hold(mos, tko[DCT_TKO_OBJ], last, lh);
	if (err != 0)
		dct_lh_rele(lh);
	return (err);
}

/*
 * Drop a list whose tail for n records does not read, and wait for
 * the drop, so TABLE makes a new list.  Holding TABLE back would keep
 * the list, as a held partition takes no prune and only MERGE
 * replaces a list.
 */
static int
dct_tko_bad(dsl_clonedup_t *dcl, zthr_t *zthr, const uint64_t *tko,
    uint64_t n)
{
	dct_tkot_t *tt = kmem_zalloc(sizeof (*tt), KM_SLEEP);
	uint64_t txg = 0;
	int err;

	tt->tt_dcl = dcl;
	tt->tt_epoch = dct_tw(dcl)->tw_epoch;
	tt->tt_obj = tko[DCT_TKO_OBJ];
	tt->tt_count = tko[DCT_TKO_COUNT];
	tt->tt_n = n;
	err = dct_dispatch(dcl->dcl_dp, dct_tko_bad_sync, tt, &txg);
	if (err != 0) {
		kmem_free(tt, sizeof (*tt));
		return (err);
	}
	return (dct_wait(dcl, zthr, txg));
}

static uint64_t dct_part_pos(uint64_t part, uint64_t shift);

/*
 * The keys LOOKUP marked in the partition lo/bits, which a split may
 * have left, and the takeovers among them, which go on the takeover
 * list before the range merge, whether or not it installs, so a
 * restart loses none.  A TABLE at or before the position whose count
 * went in, in the same run, writes none again (DCT_TKO_RUN and
 * DCT_TKO_POS).  A dry run writes none.  A list whose tail does not
 * read is dropped and made again, unless the zthr stops, see
 * dct_tko_bad().  *nstalep gets the marked keys.  Returns B_FALSE
 * when a takeover did not go on the list, or the count of the
 * records written was not seen to sync.
 */
static boolean_t
dct_tko_write(dsl_clonedup_t *dcl, zthr_t *zthr, uint64_t lo,
    uint64_t bits, uint64_t *nstalep)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_pool_t *dp = dcl->dcl_dp;
	dsl_clonedup_tstale_t *st;
	dsl_clonedup_ttake_t tk;
	zfs_btree_index_t ki;
	dct_tkow_t *kw;
	dct_tkot_t *tt;
	dct_lholds_t *lh = NULL;
	uint64_t tko[DCT_TKO_WORDS];
	uint64_t nstale = 0;
	uint64_t n = 0;
	uint64_t bytes = 0;
	uint64_t part;
	uint64_t run;
	uint64_t pos;
	uint64_t txg = 0;
	boolean_t dry;
	boolean_t listed = B_TRUE;
	const char *what = "on the list";
	int err;

	for (st = zfs_btree_first(&tw->tw_stale, &ki); st != NULL;
	    st = zfs_btree_next(&tw->tw_stale, &ki, &ki)) {
		if (!dct_in(st->dsk_key, lo, bits))
			continue;
		nstale++;
		if (dct_tko_rec(dcl, st, &tk)) {
			n++;
			bytes += tk.dtk_dsize;
		}
	}
	*nstalep = nstale;
	if (n == 0)
		return (B_TRUE);

	mutex_enter(&dcl->dcl_lock);
	part = dcl->dcl_phys.dclp_partition;
	run = dcl->dcl_phys.dclp_max_txg;
	pos = dct_part_pos(part + 1,
	    dcl->dcl_phys.dclp_partition_shift);
	dry = (dcl->dcl_phys.dclp_flags & DSF_CLONEDUP_DRYRUN) != 0;
	mutex_exit(&dcl->dcl_lock);

	if (dry) {
		what = "not written in a dry run";
		goto out;
	}
	lh = kmem_zalloc(sizeof (*lh), KM_SLEEP);
	for (int tries = 0; ; tries++) {
		if ((err = dct_tko_list(dcl, zthr, tko)) != 0) {
			what = "not written";
			listed = B_FALSE;
			goto out;
		}
		if (tko[DCT_TKO_RUN] == run &&
		    pos <= tko[DCT_TKO_POS]) {
			what = "on the list already";
			goto out;
		}
		err = dct_tko_tail(dp->dp_meta_objset, tko, n, lh);
		if (err == 0)
			break;
		/* a list that does not read goes for a new one */
		if (tries > 0 || dct_comeback(dcl, zthr) ||
		    dct_tko_bad(dcl, zthr, tko, n) != 0) {
			what = "not written, the list does not read";
			listed = B_FALSE;
			goto out;
		}
	}

	kw = kmem_zalloc(sizeof (*kw), KM_SLEEP);
	kw->kw_w.w_dcl = dcl;
	kw->kw_w.w_zthr = zthr;
	list_create(&kw->kw_w.w_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	dct_wlimits(&kw->kw_w, tw->tw_policy);
	kw->kw_b = dct_bld_new(&kw->kw_w, tw->tw_policy);
	kw->kw_b->b_seg = tko[DCT_TKO_OBJ];
	kw->kw_b->b_list = B_TRUE;
	kw->kw_b->b_lh = lh;
	lh = NULL;
	kw->kw_off = sizeof (uint64_t) +
	    tko[DCT_TKO_COUNT] * sizeof (dsl_clonedup_ttake_t);
	n = 0;
	bytes = 0;
	for (st = zfs_btree_first(&tw->tw_stale, &ki); st != NULL;
	    st = zfs_btree_next(&tw->tw_stale, &ki, &ki)) {
		if (!dct_in(st->dsk_key, lo, bits) ||
		    !dct_tko_rec(dcl, st, &tk))
			continue;
		dct_tko_put(kw, &tk);
		n++;
		bytes += tk.dtk_dsize;
	}
	dct_tko_flush(kw);
	dct_push(&kw->kw_w);
	err = dct_drain(&kw->kw_w);
	/* chunks of a write that stopped sync before TABLE ends */
	if (err != 0 && !dct_cancelled(zthr))
		(void) dct_wait(dcl, zthr, kw->kw_w.w_prev_txg);
	dct_bld_free_all(&kw->kw_w);
	kmem_free(kw, sizeof (*kw));

	/* the next TABLE writes after what this count says */
	if (err == 0) {
		tt = kmem_zalloc(sizeof (*tt), KM_SLEEP);
		tt->tt_dcl = dcl;
		tt->tt_epoch = tw->tw_epoch;
		tt->tt_obj = tko[DCT_TKO_OBJ];
		tt->tt_count = tko[DCT_TKO_COUNT];
		tt->tt_n = n;
		tt->tt_bytes = bytes;
		tt->tt_run = run;
		tt->tt_pos = pos;
		err = dct_dispatch(dp, dct_tko_count_sync, tt, &txg);
		if (err != 0) {
			kmem_free(tt, sizeof (*tt));
		} else if (dct_wait(dcl, zthr, txg) != 0) {
			what = "on the list, count not seen synced";
			listed = B_FALSE;
		}
	}
	if (err != 0) {
		what = "not written";
		listed = B_FALSE;
	}
out:
	if (lh != NULL) {
		dct_lh_rele(lh);
		kmem_free(lh, sizeof (*lh));
	}
	zfs_dbgmsg("clonedup: %s: TABLE of partition %llu: %llu "
	    "takeovers, %llu bytes, %s", spa_name(dp->dp_spa),
	    (u_longlong_t)part, (u_longlong_t)n, (u_longlong_t)bytes,
	    what);
	return (listed);
}

/*
 * The walk's spill.  A walk from txg 0 that prunes or matches puts
 * its records here.  dsl_clonedup_table_spill_start() asks for one
 * in syncing context, and the walk waits until the zthr has made
 * the halves.  B, what the cap leaves and at least an eighth of it,
 * holds the writer's unsynced bytes and two halves for each kind of
 * record.  The walk fills one half while the zthr sorts the other
 * and writes it as a run, an object on "pending" in 16 KiB blocks,
 * zfs_clonedup_table_txg_bytes a txg at most.  With both halves of
 * a kind full the walk waits, see dsl_clonedup_walk_hold().  After
 * the walk the zthr writes what is left and waits until it is on
 * disk, so the halves are gone before the next walk.  A prune walk
 * whose records fit one half writes none, and that half is its run.
 *
 * The run keeps its runs' objects on "pending" through a cleanup,
 * see dct_retire_pending().  No root key names them: a restart
 * begins with none, and LOAD's cleanup retires what the run before
 * left.
 */

/* Records a half takes past full while the walk suspends. */
#define	DCT_SP_SLACK		64

static size_t
dct_sp_size(int kind)
{
	return (kind == DCT_SP_PLACE ? sizeof (dsl_clonedup_tent_t) :
	    sizeof (dsl_clonedup_tsrc_t));
}

static int
dct_src_rec_compare(const void *a, const void *b)
{
	const dsl_clonedup_tsrc_t *x = a;
	const dsl_clonedup_tsrc_t *y = b;
	int c = TREE_CMP(x->dsr_key, y->dsr_key);

	return (c != 0 ? c : TREE_CMP(x->dsr_prop, y->dsr_prop));
}

static uint64_t
dct_sp_half_bytes(const dsl_clonedup_tspk_t *pk, int kind)
{
	return ((pk->spk_cap + DCT_SP_SLACK) * dct_sp_size(kind));
}

/*
 * The walk waits until the halves are there, and while a kind has
 * filled one half and the other is not written yet.  dcl_lock is
 * held.
 */
static void
dct_sp_hold_set(dsl_clonedup_tspill_t *sp)
{
	uint32_t hold = 0;

	if (sp->dsp_on && sp->dsp_err == 0 && !sp->dsp_ended) {
		if (!sp->dsp_ready)
			hold = 1;
		for (int k = 0; k < DCT_SP_NKIND && hold == 0; k++) {
			dsl_clonedup_tspk_t *pk = &sp->dsp_k[k];
			uint_t f = pk->spk_fill;

			if ((sp->dsp_kinds & (1ULL << k)) &&
			    pk->spk_n[f] >= pk->spk_cap &&
			    pk->spk_full[f ^ 1])
				hold = 1;
		}
	}
	atomic_store_32(&sp->dsp_hold, hold);
}

/* Whether the zthr has spill work.  dcl_lock is held. */
static boolean_t
dct_srt_wants(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;
	dsl_clonedup_tspill_t *sp;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_tbl == NULL)
		return (B_FALSE);
	tw = dct_tw(dcl);
	sp = &tw->tw_sp;
	if (!tw->tw_active || !sp->dsp_on)
		return (B_FALSE);
	if (sp->dsp_err != 0)
		return (sp->dsp_ready);
	if (!sp->dsp_ready || (sp->dsp_ended && !sp->dsp_done))
		return (B_TRUE);
	for (int k = 0; k < DCT_SP_NKIND; k++) {
		if (sp->dsp_k[k].spk_full[0] ||
		    sp->dsp_k[k].spk_full[1])
			return (B_TRUE);
	}
	return (B_FALSE);
}

/*
 * Ask for a spill of kinds, 1 << DCT_SP_* each, for the walk that
 * starts in this txg.  With keep the records stay in memory when
 * they fit one half.  B leaves leave bytes of what the cap leaves
 * for the index.  Syncing context.
 */
void
dsl_clonedup_table_spill_start(dsl_clonedup_t *dcl, uint64_t kinds,
    boolean_t keep, uint64_t leave)
{
	dsl_clonedup_tspill_t *sp;

	if (!dsl_clonedup_table_active(dcl))
		return;
	sp = &dct_tw(dcl)->tw_sp;
	mutex_enter(&dcl->dcl_lock);
	ASSERT(!sp->dsp_on || sp->dsp_err != 0);
	ASSERT(!sp->dsp_ready);
	sp->dsp_on = B_TRUE;
	sp->dsp_ended = B_FALSE;
	sp->dsp_done = B_FALSE;
	sp->dsp_keep = keep;
	sp->dsp_leave = leave;
	sp->dsp_err = 0;
	sp->dsp_kinds = kinds;
	sp->dsp_gen++;
	sp->dsp_txg = 0;
	sp->dsp_bad = B_FALSE;
	sp->dsp_bad_hi = 0;
	dct_sp_hold_set(sp);
	mutex_exit(&dcl->dcl_lock);
	dsl_clonedup_apply_wakeup(dcl->dcl_dp->dp_spa);
}

/*
 * Put the walk's record rec of kind kind in its half.  A half that
 * fills goes to the zthr and the walk fills the other.  When that
 * one is not written yet the walk waits, and the records it meets
 * before it suspends take the slack.  Past the slack, or before
 * the halves are there, the spill fails.  Syncing context.
 */
void
dsl_clonedup_table_spill_add(dsl_clonedup_t *dcl, int kind,
    const void *rec)
{
	dsl_clonedup_tspill_t *sp;
	dsl_clonedup_tspk_t *pk;
	size_t size = dct_sp_size(kind);
	boolean_t wake = B_FALSE;
	boolean_t lost = B_FALSE;
	uint_t f;

	ASSERT3S(kind, <, DCT_SP_NKIND);
	if (!dsl_clonedup_table_active(dcl))
		return;
	sp = &dct_tw(dcl)->tw_sp;
	pk = &sp->dsp_k[kind];
	mutex_enter(&dcl->dcl_lock);
	if (!sp->dsp_on || sp->dsp_err != 0 || sp->dsp_ended ||
	    !(sp->dsp_kinds & (1ULL << kind))) {
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	f = pk->spk_fill;
	if (!sp->dsp_ready ||
	    pk->spk_n[f] >= pk->spk_cap + DCT_SP_SLACK) {
		sp->dsp_err = SET_ERROR(EOVERFLOW);
		lost = wake = B_TRUE;
	} else {
		memcpy(pk->spk_half[f] + pk->spk_n[f] * size, rec,
		    size);
		pk->spk_n[f]++;
		pk->spk_recs++;
		if (pk->spk_n[f] >= pk->spk_cap &&
		    !pk->spk_full[f ^ 1]) {
			pk->spk_full[f] = B_TRUE;
			pk->spk_fill = f ^ 1;
			wake = B_TRUE;
		}
	}
	dct_sp_hold_set(sp);
	mutex_exit(&dcl->dcl_lock);
	if (lost) {
		zfs_dbgmsg("clonedup: %s: the walk's spill had no "
		    "room for a record",
		    spa_name(dcl->dcl_dp->dp_spa));
	}
	if (wake)
		dsl_clonedup_apply_wakeup(dcl->dcl_dp->dp_spa);
}

/*
 * The walk ended, in syncing context.  What its halves hold goes to
 * the zthr, but for a spill that keeps its records in memory and
 * never filled a half.  Returns whether the spill holds every record
 * the walk put so far.  The zthr may still fail to write them.
 */
boolean_t
dsl_clonedup_table_spill_end(dsl_clonedup_t *dcl, dmu_tx_t *tx)
{
	dsl_clonedup_tspill_t *sp;
	uint64_t bytes = 0;
	boolean_t ok;

	if (dcl->dcl_tbl == NULL)
		return (B_FALSE);
	sp = &dct_tw(dcl)->tw_sp;
	mutex_enter(&dcl->dcl_lock);
	if (!sp->dsp_on || sp->dsp_ended) {
		mutex_exit(&dcl->dcl_lock);
		return (B_FALSE);
	}
	sp->dsp_ended = B_TRUE;
	sp->dsp_txg = tx->tx_txg;
	for (int k = 0; k < DCT_SP_NKIND; k++) {
		dsl_clonedup_tspk_t *pk = &sp->dsp_k[k];
		uint_t f = pk->spk_fill;

		bytes += pk->spk_recs * dct_sp_size(k);
		if (!sp->dsp_ready || pk->spk_n[f] == 0)
			continue;
		if (sp->dsp_keep && pk->spk_nruns == 0 &&
		    !pk->spk_full[f ^ 1])
			continue;
		pk->spk_full[f] = B_TRUE;
	}
	ok = sp->dsp_err == 0;
	dct_sp_hold_set(sp);
	mutex_exit(&dcl->dcl_lock);
	DCL_BUMP(dcl, DCK_SPILL_BYTES, bytes);
	dsl_clonedup_apply_wakeup(dcl->dcl_dp->dp_spa);
	return (ok);
}

/*
 * A cut MATCH that a prune rode, in syncing context: its spill
 * fails, so the zthr drops it rather than write its runs, and LOAD
 * for the count turns it off, see dct_load_count().  A drop
 * dispatches the cleanup that retires the runs already written.
 * dcl_lock is held.
 */
void
dsl_clonedup_table_spill_drop(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tspill_t *sp;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (!dsl_clonedup_table_active(dcl))
		return;
	sp = &dct_tw(dcl)->tw_sp;
	if (!sp->dsp_on || sp->dsp_err != 0)
		return;
	sp->dsp_err = SET_ERROR(ECANCELED);
	dct_sp_hold_set(sp);
}

/*
 * Whether the walk waits for the zthr, see dsl_clonedup_walk_hold().
 * A table the run does not keep holds no walk.
 */
boolean_t
dsl_clonedup_table_spill_hold(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_active(dcl) &&
	    atomic_load_32(&dct_tw(dcl)->tw_sp.dsp_hold) != 0);
}

/*
 * What the pool has free above slop, less what the root dir uses,
 * as dct_room() measures it.  A spill and a prune may take a
 * quarter.
 */
static uint64_t
dct_space_free(dsl_pool_t *dp)
{
	uint64_t quota = dsl_pool_unreserved_space(dp,
	    ZFS_SPACE_CHECK_NORMAL);
	uint64_t used = dsl_dir_phys(dp->dp_root_dir)->dd_used_bytes;

	return (quota > used ? quota - used : 0);
}

/* Whether a dups run's matching spill of bytes has room. */
boolean_t
dsl_clonedup_table_spill_room(dsl_clonedup_t *dcl, uint64_t bytes)
{
	uint64_t avail = dct_space_free(dcl->dcl_dp);

	zfs_dbgmsg("clonedup: %s: the matching spill needs %llu "
	    "bytes of %llu free", spa_name(dcl->dcl_dp->dp_spa),
	    (u_longlong_t)bytes, (u_longlong_t)avail);
	return (bytes <= avail / 4);
}

/*
 * The spill walk ended, in syncing context.  The zthr writes what
 * its halves hold, and the run waits for that before its first
 * INDEX.  A prune that rode the walk ended the spill already.
 */
void
dsl_clonedup_table_src_end(dsl_clonedup_t *dcl, dmu_tx_t *tx)
{
	dsl_clonedup_tspill_t *sp;
	boolean_t on;

	if (!dsl_clonedup_table_active(dcl))
		return;
	sp = &dct_tw(dcl)->tw_sp;
	mutex_enter(&dcl->dcl_lock);
	on = sp->dsp_on && !sp->dsp_ended;
	mutex_exit(&dcl->dcl_lock);
	if (on && !dsl_clonedup_table_spill_end(dcl, tx)) {
		zfs_dbgmsg("clonedup: %s: the spill walk lost its "
		    "spill", spa_name(dcl->dcl_dp->dp_spa));
	}
}

/*
 * A counted dups run's matching after COUNT.  With spill the spill
 * walk's runs are on disk, and when the spill holds every record
 * each partition's LOOKUP reads its sources there.  Without, the run
 * counted no block and has nothing to match.  Otherwise each
 * partition runs its own MATCH, see dsl_clonedup_table_matched().
 * dcl_lock is held.
 */
void
dsl_clonedup_table_match_set(dsl_clonedup_t *dcl, boolean_t spill)
{
	dsl_clonedup_tw_t *tw;
	dsl_clonedup_tspill_t *sp;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (!dsl_clonedup_table_active(dcl))
		return;
	tw = dct_tw(dcl);
	sp = &tw->tw_sp;
	tw->tw_sp_match = !spill || (sp->dsp_on && sp->dsp_done &&
	    sp->dsp_err == 0 &&
	    (sp->dsp_kinds & (1ULL << DCT_SP_SOURCE)) != 0);
	if (!tw->tw_sp_match) {
		zfs_dbgmsg("clonedup: %s: the spill walk's spill "
		    "failed, each partition matches",
		    spa_name(dcl->dcl_dp->dp_spa));
	}
}

/*
 * Whether a counted dups run's partition needs no MATCH: the run's
 * matching is done, see dsl_clonedup_table_match_set(), and LOOKUP
 * read the partition's span of the spill.
 */
boolean_t
dsl_clonedup_table_matched(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_active(dcl) &&
	    dct_tw(dcl)->tw_sp_match && !dct_tw(dcl)->tw_span_bad);
}

static dct_writer_t *
dct_srt_writer(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dct_writer_t *w = kmem_zalloc(sizeof (*w), KM_SLEEP);

	w->w_dcl = dcl;
	w->w_zthr = zthr;
	w->w_spill = B_TRUE;
	list_create(&w->w_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	dct_wlimits(w, 0);
	return (w);
}

static void
dct_srt_writer_free(dct_writer_t *w)
{
	dct_bld_free_all(w);
	kmem_free(w, sizeof (*w));
}

/*
 * Keep a spill writer's unsynced bytes under max, and its chunk
 * under half of them, but never under the two smallest chunks that
 * dct_wlimits() gives any writer.
 */
static void
dct_srt_wcap(dct_writer_t *w, uint64_t max)
{
	w->w_mem = MIN(w->w_mem, MAX(max, 2 * DCT_CHUNK_MIN));
	w->w_chunk = MIN(w->w_chunk, w->w_mem / 2);
}

/*
 * Make the writer and the halves.  B is what the cap leaves, less
 * what the spill leaves the index, at least an eighth of the cap.
 * The writer's unsynced bytes come off B, and each kind takes an
 * equal part of the rest as two halves.  Where the halves' floor
 * leaves the writer less than dct_wlimits() gave it, it gets what
 * the halves leave of B, see dct_srt_wcap().
 */
static void
dct_srt_setup(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tspill_t *sp = &dct_tw(dcl)->tw_sp;
	dct_writer_t *w = dct_srt_writer(dcl, zthr);
	uint64_t cap = dsl_clonedup_mem_max(dcl);
	uint64_t all;
	uint64_t ext;
	uint64_t b;
	uint64_t half;
	uint64_t bytes = 0;
	uint_t nk = 0;

	dct_mem_free(dcl, &all, &ext);
	b = all > sp->dsp_leave ? all - sp->dsp_leave : 0;
	b = MAX(b, cap / 8);
	for (int k = 0; k < DCT_SP_NKIND; k++) {
		if (sp->dsp_kinds & (1ULL << k))
			nk++;
	}
	half = b > w->w_mem ? (b - w->w_mem) / (2 * MAX(nk, 1)) : 0;
	half = MAX(P2ALIGN_TYPED(half, DCT_BLKSZ, uint64_t),
	    DCT_BLKSZ);
	for (int k = 0; k < DCT_SP_NKIND; k++) {
		dsl_clonedup_tspk_t *pk = &sp->dsp_k[k];

		if (!(sp->dsp_kinds & (1ULL << k)))
			continue;
		pk->spk_cap = half / dct_sp_size(k);
		for (int i = 0; i < 2; i++) {
			pk->spk_half[i] = vmem_alloc(
			    dct_sp_half_bytes(pk, k), KM_SLEEP);
			bytes += dct_sp_half_bytes(pk, k);
		}
	}
	dct_srt_wcap(w, b > bytes ? b - bytes : 0);
	dct_mem_run(dcl, bytes);
	mutex_enter(&dcl->dcl_lock);
	sp->dsp_w = w;
	sp->dsp_bytes = bytes;
	sp->dsp_ready = B_TRUE;
	dct_sp_hold_set(sp);
	mutex_exit(&dcl->dcl_lock);
	zfs_dbgmsg("clonedup: %s: a walk's spill takes %llu bytes, "
	    "halves of %llu", spa_name(dcl->dcl_dp->dp_spa),
	    (u_longlong_t)bytes, (u_longlong_t)half);
}

static void
dct_srt_run_add(dsl_clonedup_tspk_t *pk,
    const dsl_clonedup_trun_t *ru)
{
	if (pk->spk_nruns == pk->spk_runcap) {
		uint64_t ncap = MAX(16, pk->spk_runcap * 2);
		dsl_clonedup_trun_t *nr = kmem_zalloc(ncap *
		    sizeof (*nr), KM_SLEEP);

		if (pk->spk_runs != NULL) {
			memcpy(nr, pk->spk_runs, pk->spk_nruns *
			    sizeof (*nr));
			kmem_free(pk->spk_runs, pk->spk_runcap *
			    sizeof (*nr));
		}
		pk->spk_runs = nr;
		pk->spk_runcap = ncap;
	}
	pk->spk_runs[pk->spk_nruns++] = *ru;
}

/* Sort n records of kind kind. */
static void
dct_srt_sort(int kind, uint8_t *recs, uint64_t n)
{
	qsort(recs, n, dct_sp_size(kind), kind == DCT_SP_PLACE ?
	    dct_ent_compare : dct_src_rec_compare);
}

static int
dct_sp_cmp(int kind, const void *a, const void *b)
{
	return (kind == DCT_SP_PLACE ? dct_cmp(a, b) :
	    dct_src_rec_compare(a, b));
}

/*
 * Two place records of one key and prop16 make one.  The counts add
 * up to 2 and SHARED adds up.  The named place dct_better() prefers
 * wins.  On a riding prune, given cutf, a named place at or before
 * its lineage's cut wins over one above it first, since the apply
 * after the walk may free a block of the run's window.
 */
static void
dct_place_reduce(dsl_clonedup_tent_t *a, const dsl_clonedup_tent_t *b,
    dct_cutf_t cutf, void *arg)
{
	uint64_t n = MIN(2, DCT_W2_PCOUNT(a) + DCT_W2_PCOUNT(b));
	uint64_t shared = (a->dte_w[2] | b->dte_w[2]) & DCT_W2_SHARED;
	boolean_t na = (a->dte_w[2] & DCT_W2_NAMED) != 0;
	boolean_t nb = (b->dte_w[2] & DCT_W2_NAMED) != 0;
	boolean_t take;

	if (na != nb)
		take = nb;
	else if (!na)
		take = B_FALSE;
	else if (cutf != NULL &&
	    dct_late(cutf, arg, a) != dct_late(cutf, arg, b))
		take = dct_late(cutf, arg, a);
	else
		take = dct_better(b, a);
	if (take)
		*a = *b;
	a->dte_w[2] = (a->dte_w[2] &
	    ~(DCT_W2_PCOUNT_MASK | DCT_W2_SHARED)) |
	    (n << DCT_W2_PCOUNT_SHIFT) | shared;
}

/* Whether two sources are one place. */
static boolean_t
dct_src_same(const dsl_clonedup_src_t *a, const dsl_clonedup_src_t *b)
{
	return (DVA_EQUAL(&a->dcs_dva, &b->dcs_dva) &&
	    a->dcs_objset == b->dcs_objset &&
	    a->dcs_object == b->dcs_object &&
	    a->dcs_blkid == b->dcs_blkid);
}

/*
 * Whether x makes a better second source than y beside best: one
 * at another DVA first, then of two at best's DVA a snapshot-held
 * one, then the better by dsl_clonedup_src_better().
 */
static boolean_t
dct_src_second(const dsl_clonedup_src_t *x,
    const dsl_clonedup_src_t *y, const dsl_clonedup_src_t *best)
{
	boolean_t xo = !DVA_EQUAL(&x->dcs_dva, &best->dcs_dva);
	boolean_t yo = !DVA_EQUAL(&y->dcs_dva, &best->dcs_dva);

	if (xo != yo)
		return (xo);
	if (!xo && ((x->dcs_flags ^ y->dcs_flags) & DCE_F_SNAPHELD))
		return ((x->dcs_flags & DCE_F_SNAPHELD) != 0);
	return (dsl_clonedup_src_better(x, y));
}

/*
 * Two source records of one key and prop make one: the best source
 * by dsl_clonedup_src_better(), and the best of the rest at another
 * place, see dct_src_second().  A second source with dcs_birth 0 is
 * none.
 */
static void
dct_src_reduce(dsl_clonedup_tsrc_t *a, const dsl_clonedup_tsrc_t *b)
{
	const dsl_clonedup_src_t *c[4];
	const dsl_clonedup_src_t *best = NULL;
	const dsl_clonedup_src_t *next = NULL;
	dsl_clonedup_src_t s[2];
	uint_t n = 0;

	c[n++] = &a->dsr_src[0];
	if (a->dsr_src[1].dcs_birth != 0)
		c[n++] = &a->dsr_src[1];
	c[n++] = &b->dsr_src[0];
	if (b->dsr_src[1].dcs_birth != 0)
		c[n++] = &b->dsr_src[1];
	for (uint_t i = 0; i < n; i++) {
		if (best == NULL ||
		    dsl_clonedup_src_better(c[i], best))
			best = c[i];
	}
	for (uint_t i = 0; i < n; i++) {
		if (dct_src_same(c[i], best))
			continue;
		if (next == NULL || dct_src_second(c[i], next, best))
			next = c[i];
	}
	memset(s, 0, sizeof (s));
	s[0] = *best;
	if (next != NULL)
		s[1] = *next;
	a->dsr_src[0] = s[0];
	a->dsr_src[1] = s[1];
}

static void
dct_sp_reduce(int kind, void *a, const void *b, dct_cutf_t cutf,
    void *arg)
{
	if (kind == DCT_SP_PLACE)
		dct_place_reduce(a, b, cutf, arg);
	else
		dct_src_reduce(a, b);
}

/*
 * Reduce n sorted records in place to one for each key and prop.
 * Returns how many are left.
 */
static uint64_t
dct_srt_reduce(int kind, uint8_t *recs, uint64_t n, dct_cutf_t cutf,
    void *arg)
{
	size_t size = dct_sp_size(kind);
	uint64_t o = 0;

	if (n == 0)
		return (0);
	for (uint64_t i = 1; i < n; i++) {
		uint8_t *cur = recs + i * size;

		if (dct_sp_cmp(kind, recs + o * size, cur) == 0) {
			dct_sp_reduce(kind, recs + o * size, cur,
			    cutf, arg);
		} else if (++o != i) {
			memcpy(recs + o * size, cur, size);
		}
	}
	return (o + 1);
}

static uint64_t dct_run_cut(void *arg, uint64_t lin);

/* The cut a riding prune's place reduce takes, or none. */
static void
dct_srt_cut(dsl_clonedup_t *dcl, dct_cutf_t *cutfp, void **argp)
{
	boolean_t riding;

	mutex_enter(&dcl->dcl_lock);
	riding = (dcl->dcl_phys.dclp_tflags & DCLP_TF_RIDING) != 0;
	mutex_exit(&dcl->dcl_lock);
	*cutfp = riding ? dct_run_cut : NULL;
	*argp = dct_tw(dcl);
}

/* A run being written, one 16 KiB block at a time. */
typedef struct dct_srtw {
	dct_writer_t	*rw_w;
	dct_bld_t	*rw_b;
	uint8_t		*rw_blk;
	uint64_t	rw_len;
	uint64_t	rw_nblk;
	uint64_t	rw_n;
} dct_srtw_t;

/*
 * Start a run of the spill whose dsp_gen is gen.  Its object comes
 * from the sync task, see dct_item_write().
 */
static void
dct_srtw_open(dct_srtw_t *rw, dct_writer_t *w, uint64_t gen)
{
	memset(rw, 0, sizeof (*rw));
	rw->rw_w = w;
	rw->rw_b = dct_bld_new(w, 0);
	rw->rw_b->b_run = B_TRUE;
	rw->rw_b->b_spgen = gen;
}

static void
dct_srtw_put(dct_srtw_t *rw, size_t size, const void *rec)
{
	if (rw->rw_blk == NULL)
		rw->rw_blk = vmem_alloc(DCT_BLKSZ, KM_SLEEP);
	memcpy(rw->rw_blk + rw->rw_len, rec, size);
	rw->rw_len += size;
	rw->rw_n++;
	if (rw->rw_len == DCT_BLKSZ) {
		dct_queue(rw->rw_w, rw->rw_b, B_FALSE,
		    rw->rw_nblk << DCT_BLKSHIFT, DCT_BLKSZ,
		    rw->rw_blk, DCT_BLKSZ);
		rw->rw_blk = NULL;
		rw->rw_len = 0;
		rw->rw_nblk++;
	}
}

/* Send the run's last block, and add the run to pk. */
static int
dct_srtw_close(dct_srtw_t *rw, dsl_clonedup_tspk_t *pk)
{
	dct_writer_t *w = rw->rw_w;
	dsl_clonedup_trun_t ru;

	if (rw->rw_blk != NULL) {
		dct_queue(w, rw->rw_b, B_FALSE,
		    rw->rw_nblk << DCT_BLKSHIFT, rw->rw_len,
		    rw->rw_blk, DCT_BLKSZ);
		rw->rw_blk = NULL;
	}
	dct_push(w);
	if (w->w_err != 0)
		return (w->w_err);
	if (rw->rw_n == 0)
		return (0);
	memset(&ru, 0, sizeof (ru));
	ru.dru_count = rw->rw_n;
	ru.dru_bld = rw->rw_b;
	atomic_inc_64(&rw->rw_b->b_refs);
	dct_srt_run_add(pk, &ru);
	return (0);
}

/* Write n sorted records of kind kind as a new run of the spill. */
static int
dct_srt_write(dsl_clonedup_t *dcl, int kind, const uint8_t *recs,
    uint64_t n)
{
	dsl_clonedup_tspill_t *sp = &dct_tw(dcl)->tw_sp;
	size_t size = dct_sp_size(kind);
	dct_srtw_t rw;

	dct_srtw_open(&rw, sp->dsp_w, sp->dsp_gen);
	for (uint64_t i = 0; i < n && sp->dsp_w->w_err == 0; i++)
		dct_srtw_put(&rw, size, recs + i * size);
	return (dct_srtw_close(&rw, &sp->dsp_k[kind]));
}

/*
 * Free what the spill holds: its writer, its halves and its runs.
 * The objects stay on "pending" for a cleanup.
 */
static void
dct_srt_free(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tspill_t *sp = &dct_tw(dcl)->tw_sp;
	uint64_t bytes;

	mutex_enter(&dcl->dcl_lock);
	sp->dsp_ready = B_FALSE;
	bytes = sp->dsp_bytes;
	sp->dsp_bytes = 0;
	dct_sp_hold_set(sp);
	mutex_exit(&dcl->dcl_lock);
	for (int k = 0; k < DCT_SP_NKIND; k++) {
		dsl_clonedup_tspk_t *pk = &sp->dsp_k[k];

		for (int i = 0; i < 2; i++) {
			if (pk->spk_half[i] != NULL) {
				vmem_free(pk->spk_half[i],
				    dct_sp_half_bytes(pk, k));
			}
		}
		for (uint64_t i = 0; i < pk->spk_nruns; i++) {
			dsl_clonedup_trun_t *ru = &pk->spk_runs[i];

			if (ru->dru_bld != NULL)
				dct_bld_rele(ru->dru_bld);
			if (ru->dru_mem != NULL)
				vmem_free(ru->dru_mem, ru->dru_memsz);
		}
		if (pk->spk_runs != NULL) {
			kmem_free(pk->spk_runs, pk->spk_runcap *
			    sizeof (dsl_clonedup_trun_t));
		}
		memset(pk, 0, sizeof (*pk));
	}
	if (sp->dsp_w != NULL)
		dct_srt_writer_free(sp->dsp_w);
	sp->dsp_w = NULL;
	dct_mem_run(dcl, -(int64_t)bytes);
}

/*
 * Drop the spill.  A write in flight syncs first, then the run stops
 * keeping the runs' objects and dispatches a cleanup, which retires
 * what "pending" still lists.  The run never retires a run by its
 * number, since a discard may have taken it already.
 */
static void
dct_srt_drop(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tspill_t *sp = &dct_tw(dcl)->tw_sp;
	uint64_t txg = 0;

	if (sp->dsp_w != NULL)
		(void) dct_wait(dcl, zthr, sp->dsp_w->w_prev_txg);
	mutex_enter(&dcl->dcl_lock);
	sp->dsp_gen++;
	zfs_btree_clear(&sp->dsp_objs);
	mutex_exit(&dcl->dcl_lock);
	dct_srt_free(dcl);
	(void) dct_dispatch(dcl->dcl_dp, dct_cleanup_sync, dcl, &txg);
}

/* Drop the spill a walk made, if any, so another can start. */
static void
dct_srt_off(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tspill_t *sp = &dct_tw(dcl)->tw_sp;

	if (!sp->dsp_on)
		return;
	dct_srt_drop(dcl, zthr);
	mutex_enter(&dcl->dcl_lock);
	sp->dsp_on = B_FALSE;
	dct_sp_hold_set(sp);
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Reading a spill.  A cursor reads one run, DCT_RD_BLKS blocks at a
 * time, or walks the records a run keeps in memory.  A heap merges
 * the cursors of many runs into one stream in key order, which the
 * reduce makes one record for each key and prop.  A block that does
 * not read fails the merge, and the spill with it, but in a merge
 * that skips such blocks, see dct_sm_load().
 */
typedef struct dct_sc {
	uint64_t	sc_obj;
	uint64_t	sc_count;
	const uint8_t	*sc_mem;
	size_t		sc_size;
	uint64_t	sc_next;	/* the record sc_rec is */
	uint64_t	sc_first;	/* the record of sc_buf[0] */
	uint64_t	sc_nbuf;	/* records sc_buf holds */
	uint8_t		*sc_buf;
	const void	*sc_rec;	/* or NULL past the end */
	boolean_t	sc_one;		/* reads a block at a time */
	boolean_t	sc_skipped;	/* passed a block over */
	uint64_t	sc_last;	/* key of the last record */
} dct_sc_t;

#define	DCT_SC_BYTES		(DCT_RD_BLKS * DCT_BLKSZ)

/* Point sc_rec at record sc_next, reading its blocks when needed. */
static int
dct_sc_load(dsl_clonedup_t *dcl, dct_sc_t *sc)
{
	uint64_t off;
	uint64_t len;
	int err;

	sc->sc_rec = NULL;
	if (sc->sc_next >= sc->sc_count)
		return (0);
	if (sc->sc_mem != NULL) {
		sc->sc_rec = sc->sc_mem + sc->sc_next * sc->sc_size;
		return (0);
	}
	if (sc->sc_next < sc->sc_first ||
	    sc->sc_next >= sc->sc_first + sc->sc_nbuf) {
		off = P2ALIGN_TYPED(sc->sc_next * sc->sc_size,
		    DCT_BLKSZ, uint64_t);
		len = MIN(sc->sc_one ? DCT_BLKSZ : DCT_SC_BYTES,
		    sc->sc_count * sc->sc_size - off);
		err = dmu_read(dcl->dcl_dp->dp_meta_objset,
		    sc->sc_obj, off, len, sc->sc_buf,
		    DMU_READ_NO_PREFETCH);
		if (err != 0) {
			sc->sc_nbuf = 0;
			return (err);
		}
		sc->sc_first = off / sc->sc_size;
		sc->sc_nbuf = len / sc->sc_size;
	}
	sc->sc_rec = sc->sc_buf +
	    (sc->sc_next - sc->sc_first) * sc->sc_size;
	return (0);
}

/* Merging cursors, with the reduce of their kind. */
typedef struct dct_sm {
	dsl_clonedup_t	*sm_dcl;
	int		sm_kind;
	dct_cutf_t	sm_cutf;	/* a riding prune's cut */
	void		*sm_arg;
	uint_t		sm_n;
	dct_sc_t	*sm_sc;
	uint_t		*sm_heap;	/* cursors with a record */
	uint_t		sm_nheap;
	uint64_t	sm_mem;		/* see dct_sm_mem() */
	int		sm_err;
	/* keys from sm_dlo to sm_dhi skipped blocks may hold */
	boolean_t	sm_skip;	/* skip a block, not fail */
	boolean_t	sm_bad;
	uint64_t	sm_dlo;
	uint64_t	sm_dhi;
} dct_sm_t;

/* Either kind of record begins with its key. */
static uint64_t
dct_sp_key(const void *rec)
{
	return (*(const uint64_t *)rec);
}

/*
 * Load sc's record.  A merge that skips reads a cursor that met an
 * error one block at a time from then on, and passes over a block
 * that does not read.  The block held keys from the cursor's last
 * record to its next one, which sm_dlo and sm_dhi take in.
 */
static void
dct_sm_load(dct_sm_t *sm, dct_sc_t *sc)
{
	uint64_t per = DCT_BLKSZ / sc->sc_size;
	int err;

	while ((err = dct_sc_load(sm->sm_dcl, sc)) != 0) {
		if (!sm->sm_skip) {
			if (sm->sm_err == 0)
				sm->sm_err = err;
			return;
		}
		if (!sc->sc_one) {
			sc->sc_one = B_TRUE;
			continue;
		}
		sc->sc_next = (sc->sc_next / per + 1) * per;
		sc->sc_skipped = B_TRUE;
		if (!sm->sm_bad || sc->sc_last < sm->sm_dlo)
			sm->sm_dlo = sc->sc_last;
		sm->sm_bad = B_TRUE;
	}
	if (sc->sc_skipped) {
		sc->sc_skipped = B_FALSE;
		sm->sm_dhi = MAX(sm->sm_dhi, sc->sc_rec == NULL ?
		    UINT64_MAX : dct_sp_key(sc->sc_rec));
	}
}

static boolean_t
dct_sm_less(const dct_sm_t *sm, uint_t i, uint_t j)
{
	const dct_sc_t *a = &sm->sm_sc[sm->sm_heap[i]];
	const dct_sc_t *b = &sm->sm_sc[sm->sm_heap[j]];

	return (dct_sp_cmp(sm->sm_kind, a->sc_rec, b->sc_rec) < 0);
}

static void
dct_sm_sift(dct_sm_t *sm, uint_t i)
{
	for (;;) {
		uint_t l = 2 * i + 1;
		uint_t m = i;
		uint_t t;

		if (l < sm->sm_nheap && dct_sm_less(sm, l, m))
			m = l;
		if (l + 1 < sm->sm_nheap && dct_sm_less(sm, l + 1, m))
			m = l + 1;
		if (m == i)
			return;
		t = sm->sm_heap[i];
		sm->sm_heap[i] = sm->sm_heap[m];
		sm->sm_heap[m] = t;
		i = m;
	}
}

/* Move the cursor at the top of the heap to its next record. */
static void
dct_sm_adv(dct_sm_t *sm)
{
	dct_sc_t *sc = &sm->sm_sc[sm->sm_heap[0]];

	sc->sc_last = dct_sp_key(sc->sc_rec);
	sc->sc_next++;
	dct_sm_load(sm, sc);
	if (sc->sc_rec == NULL)
		sm->sm_heap[0] = sm->sm_heap[--sm->sm_nheap];
	dct_sm_sift(sm, 0);
}

/*
 * The bytes of a merge's readers.  LOOKUP's merge, the one with
 * skip, counts them with the table's readers, so the two share
 * DCT_IO_RESERVE, see dsl_clonedup_mem_use().  The others count in
 * tw_mem_run.
 */
static void
dct_sm_mem(dct_sm_t *sm, int64_t delta)
{
	if (sm->sm_skip)
		dct_mem_io(sm->sm_dcl, delta);
	else
		dct_mem_run(sm->sm_dcl, delta);
}

/*
 * Open a merge of the n runs at runs, each from its dru_pos.  Each
 * run on disk takes a reader of DCT_SC_BYTES, charged by
 * dct_sm_mem() until the close.  With skip a block that does not
 * read is passed over, see dct_sm_load().
 */
static void
dct_sm_open(dct_sm_t *sm, dsl_clonedup_t *dcl, int kind,
    const dsl_clonedup_trun_t *runs, uint_t n, dct_cutf_t cutf,
    void *arg, boolean_t skip)
{
	memset(sm, 0, sizeof (*sm));
	sm->sm_dcl = dcl;
	sm->sm_kind = kind;
	sm->sm_cutf = cutf;
	sm->sm_arg = arg;
	sm->sm_skip = skip;
	sm->sm_n = n;
	sm->sm_sc = kmem_zalloc(MAX(n, 1) * sizeof (dct_sc_t),
	    KM_SLEEP);
	sm->sm_heap = kmem_zalloc(MAX(n, 1) * sizeof (uint_t),
	    KM_SLEEP);
	for (uint_t i = 0; i < n; i++) {
		dct_sc_t *sc = &sm->sm_sc[i];

		sc->sc_obj = runs[i].dru_obj;
		sc->sc_count = runs[i].dru_count;
		sc->sc_mem = runs[i].dru_mem;
		sc->sc_size = dct_sp_size(kind);
		sc->sc_next = runs[i].dru_pos;
		if (sc->sc_mem == NULL) {
			sc->sc_buf = vmem_alloc(DCT_SC_BYTES,
			    KM_SLEEP);
			sm->sm_mem += DCT_SC_BYTES;
		}
		dct_sm_load(sm, sc);
		if (sc->sc_rec != NULL)
			sm->sm_heap[sm->sm_nheap++] = i;
	}
	dct_sm_mem(sm, sm->sm_mem);
	for (uint_t i = sm->sm_nheap / 2; i > 0; i--)
		dct_sm_sift(sm, i - 1);
}

/*
 * The next record, reduced over every run, into rec.  False at the
 * end or on an error, which sm_err then holds.
 */
static boolean_t
dct_sm_next(dct_sm_t *sm, void *rec)
{
	size_t size = dct_sp_size(sm->sm_kind);

	if (sm->sm_err != 0 || sm->sm_nheap == 0)
		return (B_FALSE);
	memcpy(rec, sm->sm_sc[sm->sm_heap[0]].sc_rec, size);
	dct_sm_adv(sm);
	while (sm->sm_err == 0 && sm->sm_nheap > 0) {
		const void *top = sm->sm_sc[sm->sm_heap[0]].sc_rec;

		if (dct_sp_cmp(sm->sm_kind, rec, top) != 0)
			break;
		dct_sp_reduce(sm->sm_kind, rec, top, sm->sm_cutf,
		    sm->sm_arg);
		dct_sm_adv(sm);
	}
	return (sm->sm_err == 0);
}

/* The record dct_sm_next() gives next, unreduced, or NULL. */
static const void *
dct_sm_peek(const dct_sm_t *sm)
{
	if (sm->sm_err != 0 || sm->sm_nheap == 0)
		return (NULL);
	return (sm->sm_sc[sm->sm_heap[0]].sc_rec);
}

static void
dct_sm_close(dct_sm_t *sm)
{
	for (uint_t i = 0; i < sm->sm_n; i++) {
		if (sm->sm_sc[i].sc_buf != NULL)
			vmem_free(sm->sm_sc[i].sc_buf, DCT_SC_BYTES);
	}
	kmem_free(sm->sm_sc, MAX(sm->sm_n, 1) * sizeof (dct_sc_t));
	kmem_free(sm->sm_heap, MAX(sm->sm_n, 1) * sizeof (uint_t));
	dct_sm_mem(sm, -(int64_t)sm->sm_mem);
	sm->sm_mem = 0;
}

/* Each run of pk whose write has synced takes its object. */
static int
dct_srt_resolve(dsl_clonedup_tspk_t *pk)
{
	int err = 0;

	for (uint64_t i = 0; i < pk->spk_nruns; i++) {
		dsl_clonedup_trun_t *ru = &pk->spk_runs[i];
		dct_bld_t *b = ru->dru_bld;

		if (b == NULL)
			continue;
		ru->dru_obj = b->b_seg;
		ru->dru_bld = NULL;
		dct_bld_rele(b);
		if (ru->dru_obj == 0)
			err = SET_ERROR(EIO);
	}
	return (err);
}

/*
 * How many runs one merge reads: half of what the cap leaves, the
 * rest going to the merge's writer, in readers of DCT_SC_BYTES, at
 * least 2.
 */
static uint64_t
dct_srt_fanin(dsl_clonedup_t *dcl)
{
	uint64_t all;
	uint64_t ext;

	dct_mem_free(dcl, &all, &ext);
	return (MAX(2, all / 2 / DCT_SC_BYTES));
}

/*
 * One pass over the runs of kind: each fan of them merge into one
 * run.  The runs it read leave the spill's keep set, and a cleanup
 * retires them.  On an error the runs stay as they were, and the
 * new ones it wrote wait in the keep set for the spill's drop.
 */
static int
dct_srt_pass(dsl_clonedup_t *dcl, zthr_t *zthr, int kind,
    uint64_t fan)
{
	dsl_clonedup_tspill_t *sp = &dct_tw(dcl)->tw_sp;
	dsl_clonedup_tspk_t *pk = &sp->dsp_k[kind];
	dsl_clonedup_trun_t *old = pk->spk_runs;
	uint64_t nold = pk->spk_nruns;
	uint64_t oldcap = pk->spk_runcap;
	uint64_t moved = UINT64_MAX;
	uint64_t freed = 0;
	uint64_t txg = 0;
	dct_writer_t *w = dct_srt_writer(dcl, zthr);
	dsl_clonedup_tsrc_t rec;
	dct_cutf_t cutf;
	void *arg;
	int err = 0;

	dct_srt_cut(dcl, &cutf, &arg);
	pk->spk_runs = NULL;
	pk->spk_nruns = 0;
	pk->spk_runcap = 0;
	for (uint64_t i = 0; i < nold && err == 0; i += fan) {
		uint64_t m = MIN(fan, nold - i);
		dct_srtw_t rw;
		dct_sm_t sm;

		if (m == 1) {
			dct_srt_run_add(pk, &old[i]);
			moved = i;
			continue;
		}
		dct_sm_open(&sm, dcl, kind, &old[i], m, cutf, arg,
		    B_FALSE);
		dct_srtw_open(&rw, w, sp->dsp_gen);
		while (w->w_err == 0 && dct_sm_next(&sm, &rec))
			dct_srtw_put(&rw, dct_sp_size(kind), &rec);
		err = sm.sm_err;
		dct_sm_close(&sm);
		if (dct_srtw_close(&rw, pk) != 0 && err == 0)
			err = w->w_err;
	}
	if (err == 0)
		err = dct_drain(w);
	if (err == 0)
		err = dct_srt_resolve(pk);
	if (err != 0) {
		(void) dct_wait(dcl, zthr, w->w_prev_txg);
		(void) dct_srt_resolve(pk);
		if (pk->spk_runs != NULL) {
			kmem_free(pk->spk_runs, pk->spk_runcap *
			    sizeof (dsl_clonedup_trun_t));
		}
		pk->spk_runs = old;
		pk->spk_nruns = nold;
		pk->spk_runcap = oldcap;
		dct_srt_writer_free(w);
		return (err);
	}
	mutex_enter(&dcl->dcl_lock);
	for (uint64_t i = 0; i < nold; i++) {
		zfs_btree_index_t where;

		if (i != moved && old[i].dru_obj != 0 &&
		    zfs_btree_find(&sp->dsp_objs, &old[i].dru_obj,
		    &where) != NULL)
			zfs_btree_remove_idx(&sp->dsp_objs, &where);
	}
	mutex_exit(&dcl->dcl_lock);
	for (uint64_t i = 0; i < nold; i++) {
		if (i != moved && old[i].dru_mem != NULL) {
			vmem_free(old[i].dru_mem, old[i].dru_memsz);
			freed += old[i].dru_memsz;
		}
	}
	kmem_free(old, oldcap * sizeof (dsl_clonedup_trun_t));
	dct_srt_writer_free(w);
	if (freed != 0) {
		mutex_enter(&dcl->dcl_lock);
		sp->dsp_bytes -= MIN(sp->dsp_bytes, freed);
		mutex_exit(&dcl->dcl_lock);
		dct_mem_run(dcl, -(int64_t)freed);
	}
	(void) dct_dispatch(dcl->dcl_dp, dct_cleanup_sync, dcl, &txg);
	DCL_BUMP(dcl, DCK_SPILL_PASSES, 1);
	zfs_dbgmsg("clonedup: %s: a spill pass merged %llu runs into "
	    "%llu", spa_name(dcl->dcl_dp->dp_spa), (u_longlong_t)nold,
	    (u_longlong_t)pk->spk_nruns);
	return (0);
}

/*
 * The passes after the walk.  The source runs come down to as many
 * as half of DCT_IO_RESERVE has readers for.  LOOKUP reads them
 * beside a full index, and its readers of the runs and of the table
 * share the reserve, see dct_sm_mem().  The place runs come down to
 * the fan-in MERGE reads with what the cap leaves.  Each pass reads
 * and writes the spill once more, counted in spill_passes.
 */
static int
dct_srt_passes(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tspill_t *sp = &dct_tw(dcl)->tw_sp;

	for (int k = 0; k < DCT_SP_NKIND; k++) {
		dsl_clonedup_tspk_t *pk = &sp->dsp_k[k];
		uint64_t want = k == DCT_SP_SOURCE ?
		    MAX(1, DCT_IO_RESERVE / 2 / DCT_SC_BYTES) :
		    dct_srt_fanin(dcl);

		while (pk->spk_nruns > want) {
			int err;

			if (dct_stop(dcl, zthr))
				return (SET_ERROR(EINTR));
			err = dct_srt_pass(dcl, zthr, k,
			    dct_srt_fanin(dcl));
			if (err != 0)
				return (err);
		}
	}
	return (0);
}

/*
 * After the walk.  The zthr waits until the runs are on disk, and
 * each run takes its object.  A half the spill keeps in memory
 * becomes its run, the other halves go, and the passes bring the
 * runs down to what their readers can read at once.  A cancel comes
 * back here, and what is done already is not done again.
 */
static int
dct_srt_finish(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tspill_t *sp = &dct_tw(dcl)->tw_sp;
	dct_writer_t *w = sp->dsp_w;
	uint64_t freed = 0;
	dct_cutf_t cutf;
	void *arg;
	int err;

	if (w != NULL) {
		dct_push(w);
		if ((err = dct_drain(w)) != 0)
			return (err);
		dct_srt_writer_free(w);
		sp->dsp_w = NULL;
	}
	dct_srt_cut(dcl, &cutf, &arg);
	for (int k = 0; k < DCT_SP_NKIND; k++) {
		dsl_clonedup_tspk_t *pk = &sp->dsp_k[k];
		uint_t f = pk->spk_fill;

		if ((err = dct_srt_resolve(pk)) != 0)
			return (err);
		if (pk->spk_n[f] > 0 && !pk->spk_full[f]) {
			dsl_clonedup_trun_t ru;

			dct_srt_sort(k, pk->spk_half[f],
			    pk->spk_n[f]);
			memset(&ru, 0, sizeof (ru));
			ru.dru_count = dct_srt_reduce(k,
			    pk->spk_half[f], pk->spk_n[f], cutf, arg);
			ru.dru_mem = pk->spk_half[f];
			ru.dru_memsz = dct_sp_half_bytes(pk, k);
			mutex_enter(&dcl->dcl_lock);
			pk->spk_half[f] = NULL;
			pk->spk_n[f] = 0;
			mutex_exit(&dcl->dcl_lock);
			dct_srt_run_add(pk, &ru);
		}
		for (int i = 0; i < 2; i++) {
			if (pk->spk_half[i] == NULL)
				continue;
			vmem_free(pk->spk_half[i],
			    dct_sp_half_bytes(pk, k));
			freed += dct_sp_half_bytes(pk, k);
			mutex_enter(&dcl->dcl_lock);
			pk->spk_half[i] = NULL;
			pk->spk_n[i] = 0;
			mutex_exit(&dcl->dcl_lock);
		}
	}
	if (freed != 0) {
		mutex_enter(&dcl->dcl_lock);
		sp->dsp_bytes -= MIN(sp->dsp_bytes, freed);
		mutex_exit(&dcl->dcl_lock);
		dct_mem_run(dcl, -(int64_t)freed);
	}
	return (dct_srt_passes(dcl, zthr));
}

/*
 * Whether spill work that stopped keeps the spill and comes back to
 * it: after a cancel, while the pool is suspended, see dct_nap(), and
 * once the run has ended, as the zthr then frees the run's state.  A
 * run that lost its table drops the spill.  No phase of it reads the
 * spill, and the zthr would want its work for the rest of the run.
 */
static boolean_t
dct_srt_keep(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	return (dct_cancelled(zthr) || !dct_tw(dcl)->tw_active ||
	    !dct_lost(dcl));
}

/*
 * The zthr's spill work: make the halves, sort, reduce and write
 * each full half, and after the walk finish the runs.  A cancel
 * leaves a half full to write again, with a new writer once the old
 * one's last txg has synced.  A failed write drops the spill, and
 * the walk goes on without it, as does a stop that does not keep it,
 * see dct_srt_keep().
 */
static void
dct_srt_work(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tspill_t *sp = &dct_tw(dcl)->tw_sp;
	dct_cutf_t cutf;
	void *arg;
	boolean_t ended;
	boolean_t ready;
	boolean_t done;
	int err;

	mutex_enter(&dcl->dcl_lock);
	err = sp->dsp_err;
	ready = sp->dsp_ready;
	done = sp->dsp_done;
	mutex_exit(&dcl->dcl_lock);
	if (err != 0)
		goto fail;
	if (done)
		return;
	if (!ready)
		dct_srt_setup(dcl, zthr);
	if (sp->dsp_w != NULL && sp->dsp_w->w_err != 0) {
		uint64_t wmem = sp->dsp_w->w_mem;

		if (dct_stop(dcl, zthr) ||
		    dct_wait(dcl, zthr, sp->dsp_w->w_prev_txg) != 0) {
			if (dct_srt_keep(dcl, zthr))
				return;
			err = SET_ERROR(EINTR);
			goto fail;
		}
		dct_srt_writer_free(sp->dsp_w);
		sp->dsp_w = dct_srt_writer(dcl, zthr);
		dct_srt_wcap(sp->dsp_w, wmem);
	}
	for (;;) {
		dsl_clonedup_tspk_t *pk = NULL;
		uint64_t n;
		int k;
		uint_t h = 0;

		if (dct_stop(dcl, zthr)) {
			if (dct_srt_keep(dcl, zthr))
				return;
			err = SET_ERROR(EINTR);
			goto fail;
		}
		mutex_enter(&dcl->dcl_lock);
		for (k = 0; k < DCT_SP_NKIND && pk == NULL; k++) {
			for (h = 0; h < 2; h++) {
				if (sp->dsp_k[k].spk_full[h]) {
					pk = &sp->dsp_k[k];
					break;
				}
			}
		}
		ended = sp->dsp_ended;
		mutex_exit(&dcl->dcl_lock);
		if (pk == NULL)
			break;
		k--;
		dct_srt_cut(dcl, &cutf, &arg);
		dct_srt_sort(k, pk->spk_half[h], pk->spk_n[h]);
		n = dct_srt_reduce(k, pk->spk_half[h], pk->spk_n[h],
		    cutf, arg);
		/* a stopped write writes only these again */
		mutex_enter(&dcl->dcl_lock);
		pk->spk_n[h] = n;
		mutex_exit(&dcl->dcl_lock);
		err = dct_srt_write(dcl, k, pk->spk_half[h], n);
		if (err != 0)
			break;
		mutex_enter(&dcl->dcl_lock);
		pk->spk_n[h] = 0;
		pk->spk_full[h] = B_FALSE;
		if (!sp->dsp_ended &&
		    pk->spk_n[pk->spk_fill] >= pk->spk_cap) {
			pk->spk_full[pk->spk_fill] = B_TRUE;
			pk->spk_fill = h;
		}
		dct_sp_hold_set(sp);
		mutex_exit(&dcl->dcl_lock);
	}
	if (err == 0 && ended)
		err = dct_srt_finish(dcl, zthr);
	if (err == 0 && ended) {
		mutex_enter(&dcl->dcl_lock);
		sp->dsp_done = B_TRUE;
		mutex_exit(&dcl->dcl_lock);
	}
	if (err == 0 || (dct_stop(dcl, zthr) &&
	    dct_srt_keep(dcl, zthr)))
		return;
fail:
	mutex_enter(&dcl->dcl_lock);
	if (sp->dsp_err == 0)
		sp->dsp_err = err;
	dct_sp_hold_set(sp);
	mutex_exit(&dcl->dcl_lock);
	zfs_dbgmsg("clonedup: %s: the walk's spill failed, error %d",
	    spa_name(dcl->dcl_dp->dp_spa), sp->dsp_err);
	dct_srt_drop(dcl, zthr);
}

/*
 * A seeding run's TABLE cannot read the view, as LOAD could not, in
 * syncing context.  A view that stays unreadable would make every run
 * seed and install nothing, so the table goes, and the next run
 * builds a new one.  The objects a range record or a batch names
 * leak when their ZAP does not read, see dct_discard().
 */
static void
dct_view_bad_sync(void *arg, dmu_tx_t *tx)
{
	dsl_clonedup_t *dcl = arg;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t root;
	int err = 0;

	if (dct_root_v(dcl, mos, &root) != 0 ||
	    dct_get(mos, root, DCT_ROOT_DISCARD, &err) != 0 ||
	    err != 0 || dct_discard(dp, root, tx) != 0)
		return;
	zfs_dbgmsg("clonedup: %s: TABLE cannot read the table, which "
	    "LOAD could not read either, discarding the table",
	    spa_name(dp->dp_spa));
}

/*
 * Whether a reader of the run gave a sub-table up, see dct_bad_add().
 * Its readers then give TABLE none of that sub-table's entries, so
 * a merge would drop them.  -f keeps no old entry and loses none.
 */
static boolean_t
dct_gave_up(const dsl_clonedup_tw_t *tw)
{
	return (!tw->tw_fresh && (tw->tw_rs.trs_abandon[DCT_SHARED] ||
	    tw->tw_rs.trs_abandon[DCT_UNSHARED]));
}

/*
 * Whether a reader of the partition met an entry block that does not
 * read: LOOKUP's or an earlier try of TABLE's, for a block the run
 * listed before too.  TABLE's merge would stop at it, see
 * dct_merge_run(), so TABLE starts none.  -f keeps no old entry and
 * loses none.
 */
static boolean_t
dct_lk_listed(const dsl_clonedup_tw_t *tw)
{
	return (!tw->tw_fresh && tw->tw_rs.trs_ent_bad);
}

/*
 * TABLE held its partition back.  The run takes no prune walk, and
 * the prune stays due, see dsl_clonedup_table_prunes().
 */
static void
dct_hold(dsl_clonedup_t *dcl)
{
	mutex_enter(&dcl->dcl_lock);
	dcl->dcl_phys.dclp_tflags |= DCLP_TF_HELD;
	mutex_exit(&dcl->dcl_lock);
}

static void
dct_table(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	dsl_clonedup_tview_t *v = NULL;
	dsl_clonedup_range_t *r;
	dct_install_t *di = NULL;
	dct_merge_t *m;
	uint64_t first = 0;
	uint64_t count = 0;
	uint64_t root;
	uint64_t txg = 0;
	uint64_t changes;
	uint64_t logest = 0;
	uint64_t basecount = 0;
	uint64_t ovlcount = 0;
	uint64_t nstale;
	uint64_t nbad;
	uint64_t skips;
	boolean_t stale = B_FALSE;
	boolean_t unchanged;
	boolean_t container;
	boolean_t listed;
	int err;

	if (dct_comeback(dcl, zthr))
		return;
	/* a dry run writes nothing: TABLE only frees the partition */
	if (tw->tw_dry)
		goto done;
	/*
	 * Under a filled scope all, a partition whose LOOKUP did not
	 * finish installs nothing, and the run does not prune.  The
	 * next run looks its groups up again.  A MERGE could name a
	 * group's new copy as its key's place, and that run would
	 * then find the copy itself.
	 */
	if (tw->tw_lk_short) {
		zfs_dbgmsg("clonedup: %s: TABLE of partition %llu "
		    "installs nothing, its LOOKUP did not finish",
		    spa_name(dp->dp_spa),
		    (u_longlong_t)dcl->dcl_phys.dclp_partition);
		dct_hold(dcl);
		goto failed;
	}
	/*
	 * A partition left out leaves the log's part out too.  It
	 * wrote no takeover list, so the run does not prune, as
	 * below, unless the zthr comes back to it.
	 */
	if (!tw->tw_active || dct_stop(dcl, zthr) ||
	    dct_root_v(dcl, mos, &root) != 0 ||
	    !dct_ranges_enter(dcl, zthr, B_TRUE)) {
		if (dct_comeback(dcl, zthr))
			return;
		dct_hold(dcl);
		goto failed;
	}

	m = kmem_zalloc(sizeof (*m), KM_SLEEP);
	m->m_dcl = dcl;
	m->m_tw = tw;
	dct_span(dcl, &m->m_lo, &m->m_bits);
	if (dct_cand_resolve(dcl, zthr) != 0) {
		kmem_free(m, sizeof (*m));
		dct_ranges_exit(dcl);
		if (dct_comeback(dcl, zthr))
			return;
		dct_hold(dcl);
		goto failed;
	}
	/* a marked entry gives way to its key's pick or place */
	listed = dct_tko_write(dcl, zthr, m->m_lo, m->m_bits,
	    &nstale);
	/*
	 * Unless every takeover is on the list, the partition
	 * installs nothing and keeps its stale entries, and the run
	 * does not prune.  The next run indexes from where the table
	 * was last current, finds the entries stale again and makes
	 * the takeovers again.
	 */
	if (!listed) {
		kmem_free(m, sizeof (*m));
		dct_ranges_exit(dcl);
		if (dct_comeback(dcl, zthr))
			return;
		zfs_dbgmsg("clonedup: %s: TABLE of partition %llu "
		    "installs nothing, its takeovers are not on the "
		    "list", spa_name(dp->dp_spa),
		    (u_longlong_t)dcl->dcl_phys.dclp_partition);
		dct_hold(dcl);
		goto failed;
	}

	/* the run's own pin keeps what the view names */
	v = kmem_alloc(sizeof (*v), KM_SLEEP);
	err = dct_view_read(dcl, v, B_FALSE, zthr);
	if (err == 0 && !tw->tw_walks &&
	    (err = dct_ocut_base(dcl, root, &m->m_cut)) != 0) {
		if (!dct_comeback(dcl, zthr))
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
		dct_view_free(v);
	}
	if (err != 0) {
		kmem_free(v, sizeof (*v));
		kmem_free(m, sizeof (*m));
		dct_ranges_exit(dcl);
		if (dct_comeback(dcl, zthr))
			return;
		/* LOAD could not read the view either */
		if (tw->tw_seed && err != ENOENT && dct_dispatch(dp,
		    dct_view_bad_sync, dcl, &txg) == 0)
			(void) dct_wait(dcl, zthr, txg);
		goto failed;
	}
	r = v->v_r;
	dct_inputs(r, v->v_nr, m->m_lo, m->m_bits, &first, &count);
	m->m_in = &r[first];
	m->m_nin = count;
	m->m_v = v;
	container = count == 1 && r[first].dcr_bits < m->m_bits;
	m->m_cbits = container ? r[first].dcr_bits : m->m_bits;
	m->m_clo = container ? r[first].dcr_lo : m->m_lo;
	m->m_chi = dct_hi(m->m_clo, m->m_cbits);
	for (uint64_t i = first; i < first + count; i++) {
		for (int s = 0; s < DCT_NSUB; s++) {
			for (int l = 0; l < DCT_NLEVEL; l++) {
				const dsl_clonedup_tlevel_t *lv =
				    &r[i].dcr_lv[s][l];

				if (lv->dtv_seg != 0 &&
				    lv->dtv_policy != tw->tw_policy)
					stale = B_TRUE;
			}
			basecount +=
			    r[i].dcr_lv[s][DCT_BASE].dtv_count;
			ovlcount +=
			    r[i].dcr_lv[s][DCT_OVERLAY].dtv_count;
		}
	}
	/* the log's entries in the partition, at least one each */
	for (int s = 0; s < DCT_NSUB; s++) {
		for (uint_t i = 0; i < v->v_nlog[s]; i++)
			logest += MAX(1,
			    dct_shr(v->v_log[s][i].dtg_count,
			    m->m_cbits));
	}

	changes = zfs_btree_numnodes(&tw->tw_cand) +
	    zfs_btree_numnodes(&tw->tw_spill) + nstale + logest;
	m->m_w.w_dcl = dcl;
	m->m_w.w_zthr = zthr;
	dct_wlimits(&m->m_w, tw->tw_policy);
	/*
	 * Records inside the partition, such as the parts of a record
	 * the zthr split, keep their bounds.  Each takes an overlay
	 * of its own while its own 1/8 rule allows, and a new base
	 * otherwise, and one that no key changes stays as it is.  A
	 * key that no record holds goes to a new record, the largest
	 * aligned range in the partition that holds it and no record.
	 * Records join into one only when together they hold no more
	 * than a txg takes.  The zthr splits a record only until each
	 * part holds about half of that or more, so the parts of a
	 * split never join again.  No record crosses the partition's
	 * edge, as aligned ranges nest: a record holds the partition,
	 * the container case, or lies inside it.
	 */
	m->m_per = !container && count > 0 && (count > 1 ||
	    r[first].dcr_bits > m->m_bits) && basecount + ovlcount +
	    changes > dct_rec_target(&m->m_w);
	if (changes == 0 && !stale && !tw->tw_rs.trs_damaged &&
	    !tw->tw_fresh && !container && (count <= 1 ||
	    !tw->tw_walks || m->m_per)) {
		dct_view_free(v);
		kmem_free(v, sizeof (*v));
		kmem_free(m, sizeof (*m));
		dct_ranges_exit(dcl);
		goto done;
	}
	if (count == 1 && !container && !stale &&
	    !tw->tw_rs.trs_damaged && !tw->tw_fresh &&
	    r[first].dcr_bits == m->m_bits)
		m->m_overlay = (ovlcount + changes) * 8 <= basecount;
	/* an overlay needs no base */
	m->m_base = !m->m_overlay;
	if (m->m_per) {
		uint64_t *chg = kmem_zalloc(count * sizeof (uint64_t),
		    KM_SLEEP);

		m->m_rovl = kmem_zalloc(count * sizeof (boolean_t),
		    KM_SLEEP);
		dct_rec_changes(m, chg);
		m->m_base = B_FALSE;
		for (uint64_t i = 0; i < count; i++) {
			const dsl_clonedup_range_t *ri = &m->m_in[i];
			boolean_t st = tw->tw_rs.trs_damaged ||
			    tw->tw_fresh;
			uint64_t b = 0;
			uint64_t o = 0;

			for (int s = 0; s < DCT_NSUB; s++) {
				const dsl_clonedup_tlevel_t *lv =
				    ri->dcr_lv[s];

				for (int l = 0; l < DCT_NLEVEL; l++) {
					if (lv[l].dtv_seg != 0 &&
					    lv[l].dtv_policy !=
					    tw->tw_policy)
						st = B_TRUE;
				}
				b += lv[DCT_BASE].dtv_count;
				o += lv[DCT_OVERLAY].dtv_count;
			}
			/*
			 * A new base where it is stale or the run
			 * listed a fence block, which the merge then
			 * passes and counts nothing for.  An entry
			 * block that did not read stops TABLE, see
			 * dct_lk_listed(), and so does a fence block
			 * the merge itself cannot read, see
			 * dct_merge_run().
			 */
			m->m_rovl[i] = !st && (o + chg[i]) * 8 <= b;
			if (!m->m_rovl[i])
				m->m_base = B_TRUE;
		}
		kmem_free(chg, count * sizeof (uint64_t));
	}

	list_create(&m->m_w.w_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	m->m_olast = -1;
	/* each record's outputs are made as their keys come */
	m->m_nout = m->m_per ? 0 : container ? 1 + m->m_bits -
	    m->m_cbits : 1;
	m->m_ocap = m->m_nout;
	m->m_out = m->m_nout == 0 ? NULL :
	    kmem_zalloc(m->m_nout * sizeof (dct_out_t), KM_SLEEP);
	for (uint_t i = 0; i < m->m_nout; i++) {
		dct_out_t *o = &m->m_out[i];

		o->o_in = -1;
		o->o_overlay = m->m_overlay;
		if (i == 0) {
			o->o_lo = m->m_lo;
			o->o_bits = m->m_bits;
		} else {
			uint64_t t = m->m_cbits + i;
			uint64_t mask = t >= 64 ? UINT64_MAX :
			    ~(UINT64_MAX >> t);

			o->o_lo = (m->m_lo & mask) ^ (1ULL << (64 -
			    t));
			o->o_bits = t;
		}
	}

	/* objects a stopped write left behind go first */
	err = dct_dispatch(dp, dct_cleanup_sync, dcl, &txg);
	nbad = tw->tw_rs.trs_nbad;
	skips = tw->tw_rs.trs_skips;
	if (err == 0 && !dct_gave_up(tw) && !dct_lk_listed(tw)) {
		dct_merge_run(m, zthr);
		for (uint_t i = 0; i < m->m_nout; i++) {
			for (int s = 0; s < DCT_NSUB; s++)
				dct_bld_finish(&m->m_w,
				    m->m_out[i].o_bld[s]);
		}
		dct_push(&m->m_w);
		err = dct_drain(&m->m_w);
	}
	/*
	 * After a reader gave a sub-table up, or met an entry block
	 * of the partition that does not read, TABLE starts no
	 * merge.  The partition installs nothing and keeps its old
	 * records.  The next prune is due, on disk at once and at the
	 * run's end, and that prune rebuilds the table.
	 */
	if (err == 0 && (dct_gave_up(tw) || dct_lk_listed(tw))) {
		zfs_dbgmsg("clonedup: %s: TABLE of partition %llu "
		    "installs nothing, %s", spa_name(dp->dp_spa),
		    (u_longlong_t)dcl->dcl_phys.dclp_partition,
		    dct_gave_up(tw) ? "a reader gave up on the "
		    "table" : "an entry block of the partition does "
		    "not read");
		tw->tw_damage_due = B_TRUE;
		if (!dct_comeback(dcl, zthr))
			dct_due_hand(dcl);
		err = SET_ERROR(EIO);
	}
	/*
	 * So does a merge that passed a block it could not read, or
	 * listed one.  It stops there with EIO, see dct_merge_run(),
	 * as what it wrote lacks that block's entries.  -f keeps no
	 * old entry, see dct_gave_up().
	 */
	if ((err == 0 || err == EIO) && !tw->tw_fresh &&
	    (tw->tw_rs.trs_nbad != nbad ||
	    tw->tw_rs.trs_skips != skips)) {
		zfs_dbgmsg("clonedup: %s: TABLE of partition %llu "
		    "installs nothing, its merge met a block that "
		    "does not read", spa_name(dp->dp_spa),
		    (u_longlong_t)dcl->dcl_phys.dclp_partition);
		tw->tw_damage_due = B_TRUE;
		if (!dct_comeback(dcl, zthr))
			dct_due_hand(dcl);
		err = SET_ERROR(EIO);
	}
	/* a partition whose records all stay needs no install */
	unchanged = m->m_per;
	for (uint_t i = 0; unchanged && i < m->m_nout; i++) {
		dct_out_t *o = &m->m_out[i];

		if (dct_out_changed(o, o->o_in < 0 ? NULL :
		    &r[first + o->o_in]))
			unchanged = B_FALSE;
	}

	if (err == 0 && !unchanged) {
		/* the install's sync task frees di */
		di = dct_install_new(m, &r[first], count);
		mutex_enter(&dcl->dcl_lock);
		tw->tw_install_ok = B_FALSE;
		di->di_seq = ++tw->tw_install_seq;
		mutex_exit(&dcl->dcl_lock);
		err = dct_install_hold(di, zthr, v->v_dict, "TABLE");
		if (err == 0) {
			err = dct_dispatch(dp, dct_install_sync, di,
			    &txg);
		}
		if (err != 0) {
			dct_install_free(di);
		} else {
			err = dct_wait(dcl, zthr, txg);
			/*
			 * An install that has not gone in by now, the
			 * wait done or not, never will.
			 */
			mutex_enter(&dcl->dcl_lock);
			if (tw->tw_install_ok) {
				err = 0;
			} else {
				tw->tw_install_seq++;
				if (err == 0)
					err = SET_ERROR(EAGAIN);
			}
			mutex_exit(&dcl->dcl_lock);
		}
		if (err == 0) {
			/* the install wrote every changed record */
			for (uint64_t i = 0; i < tw->tw_nlin; i++)
				tw->tw_lin[i]->dln_run &= ~DLN_DIRTY;
			DCL_BUMP(dcl, DCK_TABLE_ADDED, m->m_added);
			DCL_BUMP(dcl, DCK_TABLE_DROPPED,
			    m->m_dropped);
			DCL_BUMP(dcl, DCK_TABLE_REHOME_SET, m->m_set);
			DCL_BUMP(dcl, DCK_TABLE_REHOME_MOVED,
			    m->m_moved);
		}
	}
	/*
	 * A write that stopped early may have chunks in txgs that
	 * have not synced.  They sync before the phase ends, so none
	 * gives its bytes back after the next partition's index has
	 * started over.  An export does not wait, and a suspended
	 * pool ends the wait, which tw_mem_fly covers.
	 */
	if (err != 0 && !dct_cancelled(zthr))
		(void) dct_wait(dcl, zthr, m->m_w.w_prev_txg);
	dct_bld_free_all(&m->m_w);
	dsl_clonedup_tlk_destroy(m->m_lk);
	if (m->m_out != NULL)
		kmem_free(m->m_out, m->m_ocap * sizeof (dct_out_t));
	if (m->m_rovl != NULL)
		kmem_free(m->m_rovl, count * sizeof (boolean_t));
	kmem_free(m, sizeof (*m));
	dct_view_free(v);
	kmem_free(v, sizeof (*v));
	dct_ranges_exit(dcl);
	if (err != 0 && dct_comeback(dcl, zthr))
		return;
	if (err == 0)
		goto done;
failed:
	tw->tw_log_ok = B_FALSE;
	tw->tw_seed_ok = B_FALSE;
done:
	dct_part_free(dcl);
	mutex_enter(&dcl->dcl_lock);
	tw->tw_done = B_TRUE;
	mutex_exit(&dcl->dcl_lock);
}

/*
 * LOOKUP, in the zthr after a default run's index walk.  Each group
 * of the partition is looked up in the shared sub-table, and under a
 * filled scope all in the unshared one too, by point lookups or by
 * reading the partition's span beside the index, whichever reads
 * less.  In a sub-table the newest entry at or before the cut of its
 * lineage is resolved first, and the newest entry past its cut only
 * when that gives no source.  A tombstone, an entry with the re-home
 * bit and one whose lineage is dead end the search there.  A source
 * goes on the group as the matching walk puts one there.  A key
 * whose entry is stale, or that damage hid, goes in tw_stale for
 * TABLE.  In a dups run that took the spill walk, the group's
 * record in the spill gives a source too, checked first, and the
 * group keeps the better one.
 */

/* Keys of one sub-table merge mode holds for one key. */
#define	DCT_LQ_KEYS		4

/* One sub-table's reader in merge mode. */
typedef struct dct_lqs {
	dsl_clonedup_titer_t *qs_it;
	boolean_t	qs_have;	/* qs_head is read */
	boolean_t	qs_end;
	dct_kv_t	qs_head;
	boolean_t	qs_key_ok;	/* qs_kv holds qs_key's */
	uint64_t	qs_key;
	uint_t		qs_nkv;
	dct_kv_t	qs_kv[DCT_LQ_KEYS];
	/* keys from qs_dlo to qs_dhi a skipped block may hold */
	uint64_t	qs_last;
	boolean_t	qs_dmg;
	boolean_t	qs_dopen;	/* qs_dhi is the next key */
	uint64_t	qs_dlo;
	uint64_t	qs_dhi;
} dct_lqs_t;

typedef struct dct_lq {
	dsl_clonedup_t	*lq_dcl;
	dsl_clonedup_tw_t *lq_tw;
	dsl_clonedup_tview_t *lq_v;
	dsl_clonedup_tlk_t *lq_lk;	/* point mode */
	dsl_clonedup_tres_t *lq_tr;
	int		lq_nsub;
	uint64_t	lq_mem;		/* lq_tr's in tw_mem_look */
	uint64_t	lq_loaded;
	uint64_t	lq_matches;
	uint64_t	lq_stale;
	/* stale counts of the groups left without a source */
	uint64_t	lq_restale;
	uint64_t	lq_sp_restale;
	/* the matches a split at each shift drops, from lq_shift */
	uint64_t	lq_shift;
	uint64_t	lq_drop[DCL_MAX_PARTITION_SHIFT + 1];
	dct_lqs_t	lq_s[DCT_NSUB];
	/* the spill's sources for the span, see dct_lq_sp_open() */
	boolean_t	lq_sp;
	dct_sm_t	lq_sm;
	boolean_t	lq_sp_have;	/* lq_sp_rec is read */
	dsl_clonedup_tsrc_t lq_sp_rec;
	uint64_t	lq_sp_lo;
	uint64_t	lq_sp_hi;
	uint64_t	lq_sp_shift;	/* the shift at the open */
	uint64_t	lq_sp_stale;	/* checks that failed */
} dct_lq_t;

/*
 * The cut of lineage lin inside the run: tw_from, or the lineage's
 * dlp_from below it when the run did not leave the lineage out.
 */
static uint64_t
dct_run_cut(void *arg, uint64_t lin)
{
	const dsl_clonedup_tw_t *tw = arg;
	const dsl_clonedup_tlin_t *l;

	if (lin >= tw->tw_nlin)
		return (tw->tw_from);
	l = tw->tw_lin[lin];
	if (!(l->dln_run & (DLN_SKIPPED | DLN_LEFT_OUT)) &&
	    (l->dln_phys.dlp_flags & DLP_F_FROM) &&
	    l->dln_phys.dlp_from < tw->tw_from)
		return (l->dln_phys.dlp_from);
	return (tw->tw_from);
}

/*
 * Whether e ends the search in its sub-table: a tombstone, the
 * re-home bit, or a lineage that is dead or unknown.
 */
static boolean_t
dct_lq_ends(const dsl_clonedup_tw_t *tw, const dsl_clonedup_tent_t *e)
{
	uint64_t lin = DCT_LINEAGE(e);

	return ((e->dte_w[2] & (DCT_W2_TOMB | DCT_W2_REHOME)) != 0 ||
	    lin >= tw->tw_nlin ||
	    (tw->tw_lin[lin]->dln_phys.dlp_flags & DLP_F_DEAD) != 0);
}

/*
 * A point lookup of (key, prop16) in sub that reads on: kv_fin is the
 * newest entry, and kv_old the newest at or before its cut.  The
 * levels are read newest first, and the lookup stops at kv_old.
 * Returns whether any level holds the key.
 */
static boolean_t
dct_lq_point(dct_lq_t *lq, int sub, uint64_t key, uint64_t p16,
    dct_kv_t *kv)
{
	dsl_clonedup_tview_t *v = lq->lq_v;
	const dsl_clonedup_range_t *r;
	dsl_clonedup_tent_t e;
	boolean_t any = B_FALSE;
	int i = (int)v->v_nlog[sub] + DCT_NLEVEL;

	memset(kv, 0, sizeof (*kv));
	while (i-- > 0 && !kv->kv_old_ok) {
		const dsl_clonedup_tlevel_t *lv;
		const dsl_clonedup_tbatch_t *b;
		int err;

		if (i >= DCT_NLEVEL) {
			b = &v->v_log[sub][i - DCT_NLEVEL];
			if (!dct_vis(b, v->v_fkey, v->v_fepoch, key))
				continue;
			err = dct_seg_find(lq->lq_lk, sub, b->dtg_seg,
			    b->dtg_fence, b->dtg_count, key, p16, &e);
		} else {
			if ((r = dct_view_range(v, key)) == NULL)
				break;
			lv = &r->dcr_lv[sub][i == DCT_NLEVEL - 1 ?
			    DCT_OVERLAY : DCT_BASE];
			err = dct_seg_find(lq->lq_lk, sub,
			    lv->dtv_seg, lv->dtv_fence, lv->dtv_count,
			    key, p16, &e);
			/* a tombstone in a base is damage */
			if (err == 0 && i != DCT_NLEVEL - 1 &&
			    (e.dte_w[2] & DCT_W2_TOMB))
				err = SET_ERROR(ENOENT);
		}
		if (err != 0)
			continue;
		lq->lq_loaded++;
		if (!any) {
			kv->kv_fin = e;
			kv->kv_fin_ok = !(e.dte_w[2] & DCT_W2_TOMB);
			any = B_TRUE;
		}
		dct_kv_old(dct_run_cut, lq->lq_tw, kv, &e);
	}
	return (any);
}

/*
 * The next key of a merge-mode reader, tombstones too.  A block the
 * read passed over may hold any key from the last one read to the one
 * after the next, as the cursor reads ahead.
 */
static void
dct_lq_pull(dct_lq_t *lq, dct_lqs_t *qs)
{
	dsl_clonedup_titer_t *it = qs->qs_it;
	dsl_clonedup_trs_t *rs = &lq->lq_tw->tw_rs;
	uint64_t skips = rs->trs_skips;
	uint64_t key = UINT64_MAX;

	qs->qs_have = B_FALSE;
	while (dct_cur_next(&it->it_cu, &qs->qs_head)) {
		key = DCT_KEY(dct_kv_key(&qs->qs_head));
		if (key < it->it_lo)
			continue;
		if (key > it->it_hi) {
			key = UINT64_MAX;
			break;
		}
		qs->qs_have = B_TRUE;
		lq->lq_loaded++;
		break;
	}
	qs->qs_end = !qs->qs_have;
	if (qs->qs_dopen) {
		qs->qs_dhi = key;
		qs->qs_dopen = rs->trs_skips != skips;
	} else if (rs->trs_skips != skips) {
		qs->qs_dmg = B_TRUE;
		qs->qs_dopen = B_TRUE;
		qs->qs_dlo = qs->qs_last;
		qs->qs_dhi = key;
	}
	if (qs->qs_have)
		qs->qs_last = key;
}

/* Read the entries of key into qs_kv, the reader's next key on. */
static void
dct_lq_fill(dct_lq_t *lq, dct_lqs_t *qs, uint64_t key)
{
	if (qs->qs_key_ok && qs->qs_key == key)
		return;
	qs->qs_key_ok = B_TRUE;
	qs->qs_key = key;
	qs->qs_nkv = 0;
	for (;;) {
		uint64_t k;

		if (!qs->qs_have) {
			if (qs->qs_end)
				return;
			dct_lq_pull(lq, qs);
			continue;
		}
		k = DCT_KEY(dct_kv_key(&qs->qs_head));
		if (k > key)
			return;
		if (k == key && qs->qs_nkv < DCT_LQ_KEYS)
			qs->qs_kv[qs->qs_nkv++] = qs->qs_head;
		qs->qs_have = B_FALSE;
	}
}

/* Resolve e for the group of (key, prop). */
static int
dct_lq_resolve(dct_lq_t *lq, const dsl_clonedup_tent_t *e,
    uint64_t prop, dsl_clonedup_src_t *src)
{
	dsl_clonedup_tw_t *tw = lq->lq_tw;
	uint64_t lin = DCT_LINEAGE(e);
	int res;

	res = dsl_clonedup_tres_find(lq->lq_tr,
	    &tw->tw_lin[lin]->dln_phys, e, prop, dct_run_cut(tw, lin),
	    src);
	if (res == DCH_RES_STALE)
		lq->lq_stale++;
	return (res);
}

/*
 * One sub-table's answer for the group of (key, prop): a source, a
 * stale entry, or none.  *hiddenp says damage may hide its entry.
 */
static int
dct_lq_sub(dct_lq_t *lq, int sub, uint64_t key, uint64_t prop,
    dsl_clonedup_src_t *src, boolean_t *hiddenp)
{
	dsl_clonedup_tw_t *tw = lq->lq_tw;
	dsl_clonedup_trs_t *rs = &tw->tw_rs;
	uint64_t p16 = dsl_clonedup_tprop16(prop);
	uint64_t skips = rs->trs_skips;
	const dct_kv_t *kv = NULL;
	dct_kv_t pkv;
	boolean_t stale = B_FALSE;
	int res;

	if (lq->lq_lk != NULL) {
		if (!rs->trs_abandon[sub] &&
		    dct_lq_point(lq, sub, key, p16, &pkv))
			kv = &pkv;
		*hiddenp = rs->trs_skips != skips;
	} else {
		dct_lqs_t *qs = &lq->lq_s[sub];

		dct_lq_fill(lq, qs, key);
		for (uint_t i = 0; i < qs->qs_nkv; i++) {
			const dct_kv_t *x = &qs->qs_kv[i];

			if (DCT_PROP16(dct_kv_key(x)) == p16)
				kv = x;
		}
		*hiddenp = qs->qs_dmg && key >= qs->qs_dlo &&
		    (qs->qs_dopen || key <= qs->qs_dhi);
	}
	/* the prune an abandon made due rebuilds the sub-table */
	if (rs->trs_abandon[sub])
		*hiddenp = B_FALSE;
	if (kv == NULL || dct_lq_ends(tw, &kv->kv_fin))
		return (DCH_RES_NONE);
	if (!dct_late(dct_run_cut, tw, &kv->kv_fin))
		return (dct_lq_resolve(lq, &kv->kv_fin, prop, src));
	/* read on past an entry in the window */
	if (kv->kv_old_ok && !dct_lq_ends(tw, &kv->kv_old)) {
		res = dct_lq_resolve(lq, &kv->kv_old, prop, src);
		if (res == DCH_RES_SOURCE)
			return (res);
		stale = res == DCH_RES_STALE;
	}
	res = dct_lq_resolve(lq, &kv->kv_fin, prop, src);
	return (res == DCH_RES_NONE && stale ? DCH_RES_STALE : res);
}

/* Keep key in tw_stale until TABLE, its bytes in tw_mem_look. */
static void
dct_stale_add(dsl_clonedup_t *dcl, uint64_t key, uint64_t prop,
    uint32_t flags)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_tstale_t k;
	dsl_clonedup_tstale_t *old;
	zfs_btree_index_t where;
	uint64_t nodes = tw->tw_stale.bt_num_nodes;
	int64_t d;

	memset(&k, 0, sizeof (k));
	k.dsk_key = key;
	k.dsk_prop16 = (uint32_t)dct_prop16(prop);
	k.dsk_flags = flags;
	k.dsk_prop = prop;
	old = zfs_btree_find(&tw->tw_stale, &k, &where);
	if (old != NULL) {
		old->dsk_flags |= flags;
		return;
	}
	zfs_btree_add_idx(&tw->tw_stale, &k, &where);
	d = (tw->tw_stale.bt_num_nodes - nodes) * BTREE_LEAF_SIZE;
	if (d != 0) {
		tw->tw_stale_mem += d;
		dct_mem_look(dcl, d);
	}
}

/*
 * In a counted dups run whose spill walk served the partitions,
 * LOOKUP reads the spill's source records of the partition's span
 * beside the index, each run from where the span began.  A span that
 * begins at or below a key a block that did not read may have held
 * fails, see dct_lq_sp_close().
 */
static void
dct_lq_sp_open(dct_lq_t *lq)
{
	dsl_clonedup_t *dcl = lq->lq_dcl;
	dsl_clonedup_tw_t *tw = lq->lq_tw;
	dsl_clonedup_tspill_t *sp = &tw->tw_sp;
	dsl_clonedup_tspk_t *pk = &sp->dsp_k[DCT_SP_SOURCE];
	uint64_t bits;
	boolean_t on;

	mutex_enter(&dcl->dcl_lock);
	on = tw->tw_sp_match && sp->dsp_on && sp->dsp_done &&
	    sp->dsp_err == 0 &&
	    (sp->dsp_kinds & (1ULL << DCT_SP_SOURCE)) != 0;
	mutex_exit(&dcl->dcl_lock);
	if (!on)
		return;
	dct_span(dcl, &lq->lq_sp_lo, &bits);
	lq->lq_sp_hi = dct_hi(lq->lq_sp_lo, bits);
	lq->lq_sp_shift = bits;
	if (sp->dsp_bad && lq->lq_sp_lo <= sp->dsp_bad_hi)
		tw->tw_span_bad = B_TRUE;
	dct_sm_open(&lq->lq_sm, dcl, DCT_SP_SOURCE, pk->spk_runs,
	    (uint_t)pk->spk_nruns, NULL, NULL, B_TRUE);
	lq->lq_sp = B_TRUE;
}

/*
 * The spill's source for the group of (key, prop), whose record the
 * cursor reaches in key order: the record's first source that still
 * holds its block, see dsl_clonedup_tres_check(), or else its
 * second.  Each one that fails counts in spill_stale.
 */
static boolean_t
dct_lq_sp_find(dct_lq_t *lq, uint64_t key, uint64_t prop,
    dsl_clonedup_src_t *src)
{
	dsl_clonedup_tsrc_t *r = &lq->lq_sp_rec;
	const dsl_clonedup_tsrc_t *top;
	uint64_t txg = lq->lq_tw->tw_sp.dsp_txg;

	if (!lq->lq_sp)
		return (B_FALSE);
	for (;;) {
		if (!lq->lq_sp_have) {
			top = dct_sm_peek(&lq->lq_sm);
			if (top == NULL ||
			    top->dsr_key > lq->lq_sp_hi)
				return (B_FALSE);
			(void) dct_sm_next(&lq->lq_sm, r);
			lq->lq_sp_have = B_TRUE;
		}
		if (r->dsr_key > key ||
		    (r->dsr_key == key && r->dsr_prop >= prop))
			break;
		lq->lq_sp_have = B_FALSE;
	}
	if (r->dsr_key != key || r->dsr_prop != prop)
		return (B_FALSE);
	lq->lq_sp_have = B_FALSE;
	for (int i = 0; i < 2; i++) {
		if (r->dsr_src[i].dcs_birth == 0)
			break;
		if (dsl_clonedup_tres_check(lq->lq_tr, &r->dsr_src[i],
		    txg) == DCH_RES_SOURCE) {
			*src = r->dsr_src[i];
			return (B_TRUE);
		}
		lq->lq_sp_stale++;
	}
	return (B_FALSE);
}

/*
 * The end of LOOKUP's read of the span.  A LOOKUP that finished with
 * no split reads the span's last records, so each run's cursor stops
 * where the next span begins.  After a split the cursors stay where
 * the span began, and the next partition passes over the records
 * below its own span.  A block that did not read fails this span
 * when it may have held keys of it, and each later span that begins
 * at or below the key read after it.  A LOOKUP that comes back reads
 * the span again, so its blocks that did not read fail no span.
 */
static void
dct_lq_sp_close(dct_lq_t *lq, boolean_t done, boolean_t back)
{
	dsl_clonedup_t *dcl = lq->lq_dcl;
	dsl_clonedup_tw_t *tw = lq->lq_tw;
	dsl_clonedup_tspill_t *sp = &tw->tw_sp;
	dsl_clonedup_tspk_t *pk = &sp->dsp_k[DCT_SP_SOURCE];
	dct_sm_t *sm = &lq->lq_sm;
	const dsl_clonedup_tsrc_t *top;
	dsl_clonedup_tsrc_t rec;
	boolean_t split;

	if (!lq->lq_sp)
		return;
	mutex_enter(&dcl->dcl_lock);
	split = dcl->dcl_phys.dclp_partition_shift != lq->lq_sp_shift;
	mutex_exit(&dcl->dcl_lock);
	if (done && !split) {
		while ((top = dct_sm_peek(sm)) != NULL &&
		    top->dsr_key <= lq->lq_sp_hi)
			(void) dct_sm_next(sm, &rec);
		for (uint_t i = 0; i < sm->sm_n; i++) {
			pk->spk_runs[i].dru_pos =
			    sm->sm_sc[i].sc_next;
		}
	}
	if (sm->sm_bad && !back) {
		if (sm->sm_dlo <= lq->lq_sp_hi &&
		    sm->sm_dhi >= lq->lq_sp_lo)
			tw->tw_span_bad = B_TRUE;
		sp->dsp_bad_hi = sp->dsp_bad ?
		    MAX(sp->dsp_bad_hi, sm->sm_dhi) : sm->sm_dhi;
		sp->dsp_bad = B_TRUE;
	}
	dct_sm_close(sm);
	lq->lq_sp = B_FALSE;
	DCL_BUMP(dcl, DCK_SPILL_STALE, lq->lq_sp_stale);
	zfs_dbgmsg("clonedup: %s: LOOKUP read the spill's span, %llu "
	    "sources failed their check%s",
	    spa_name(dcl->dcl_dp->dp_spa),
	    (u_longlong_t)lq->lq_sp_stale,
	    tw->tw_span_bad ? ", the span did not read" : "");
}

/*
 * Count a group the table served at shift, and take back the ones a
 * split dropped since, which a later partition looks up again.  A
 * split keeps the lower half of the span, so a key leaves at the
 * first shift past the span's at which its bit is one.
 */
static void
dct_lq_served(dct_lq_t *lq, uint64_t shift, boolean_t served,
    uint64_t key)
{
	uint64_t x = key << shift;
	uint64_t at;

	for (; lq->lq_shift < shift; lq->lq_shift++) {
		lq->lq_matches -= lq->lq_drop[lq->lq_shift + 1];
		lq->lq_drop[lq->lq_shift + 1] = 0;
	}
	if (!served)
		return;
	lq->lq_matches++;
	if (x == 0)
		return;
	at = shift + 65 - highbit64(x);
	if (at <= DCL_MAX_PARTITION_SHIFT)
		lq->lq_drop[at]++;
}

/*
 * Look up one group, which has no source yet, in the spill and in
 * the table, and attach the better source.  table_matches counts a
 * group whose source came from the table.  Damage marks a group
 * only when no sub-table served it.  The stale counts of a group
 * left without a source go in lq_restale and lq_sp_restale too, see
 * dct_lookup().
 */
static void
dct_lq_group(dct_lq_t *lq, uint64_t key, uint64_t prop)
{
	dsl_clonedup_t *dcl = lq->lq_dcl;
	dsl_clonedup_tw_t *tw = lq->lq_tw;
	dsl_clonedup_src_t src;
	dsl_clonedup_src_t ssrc;
	uint32_t flags = 0;
	uint32_t hflags = 0;
	boolean_t hidden = B_FALSE;
	boolean_t mark = B_FALSE;
	boolean_t found = B_FALSE;
	boolean_t served = B_FALSE;
	boolean_t spilled;
	uint64_t stale = lq->lq_stale;
	uint64_t sp_stale = lq->lq_sp_stale;
	uint64_t shift;
	int64_t d;

	spilled = dct_lq_sp_find(lq, key, prop, &ssrc);
	for (int s = 0; s < lq->lq_nsub && !found; s++) {
		int res = dct_lq_sub(lq, s, key, prop, &src, &hidden);

		found = res == DCH_RES_SOURCE;
		if (res == DCH_RES_STALE) {
			mark = B_TRUE;
			flags |= DSK_STALE(s);
			if (s == DCT_SHARED)
				flags |= DSK_SHARED;
		}
		if (hidden && !found) {
			hflags |= DSK_HIDDEN;
			if (s == DCT_SHARED)
				hflags |= DSK_SHARED;
		}
	}
	if (!found && hflags != 0) {
		mark = B_TRUE;
		flags |= hflags;
	}
	if (mark)
		dct_stale_add(dcl, key, prop, flags);
	if (spilled &&
	    (!found || dsl_clonedup_src_better(&ssrc, &src))) {
		src = ssrc;
		found = B_FALSE;
	}
	if (!found && !spilled) {
		lq->lq_restale += lq->lq_stale - stale;
		lq->lq_sp_restale += lq->lq_sp_stale - sp_stale;
	}
	mutex_enter(&dcl->dcl_lock);
	if (!found && !spilled)
		tw->tw_unserved++;
	else if (dsl_clonedup_attach(dcl, key, prop, &src) && found)
		served = B_TRUE;
	shift = dcl->dcl_phys.dclp_partition_shift;
	mutex_exit(&dcl->dcl_lock);
	dct_lq_served(lq, shift, served, key);
	/* the resolve's caches */
	d = dsl_clonedup_tres_bytes(lq->lq_tr) - lq->lq_mem;
	if (d != 0) {
		lq->lq_mem += d;
		dct_mem_look(dcl, d);
	}
}

/* The first group at or after (key, prop).  dcl_lock is held. */
static dsl_clonedup_entry_t *
dct_lq_seek(dsl_clonedup_t *dcl, uint64_t key, uint64_t prop)
{
	dsl_clonedup_entry_t probe;
	dsl_clonedup_entry_t *e;
	avl_index_t where;

	memset(&probe, 0, sizeof (probe));
	probe.dce_key = key;
	probe.dce_prop = prop;
	e = avl_find(&dcl->dcl_index, &probe, &where);
	return (e != NULL ? e : avl_nearest(&dcl->dcl_index, where,
	    AVL_AFTER));
}

static void
dct_lookup(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_trs_t *rs = &tw->tw_rs;
	uint64_t nbad;
	uint64_t skips;
	int abandon = 0;
	dsl_clonedup_entry_t *e;
	dct_lq_t *lq;
	uint64_t lo;
	uint64_t bits;
	uint64_t c;
	uint64_t t = 0;
	uint64_t l = 0;
	boolean_t merge;
	boolean_t done = B_FALSE;
	boolean_t back;

	if (dct_comeback(dcl, zthr))
		return;
	/* a prune that rides MATCH under dups needs its key filter */
	if ((dcl->dcl_phys.dclp_tflags & DCLP_TF_RIDING) &&
	    tw->tw_active && !tw->tw_all &&
	    dct_kf_build(dcl, zthr) != 0 && dct_comeback(dcl, zthr))
		return;
	nbad = rs->trs_nbad;
	skips = rs->trs_skips;
	/* a LOOKUP that does not finish leaves the walk to match */
	tw->tw_unserved = 1;
	tw->tw_span_bad = B_FALSE;
	if (!tw->tw_active || dct_stop(dcl, zthr)) {
		if (dct_comeback(dcl, zthr))
			return;
		goto out;
	}
	lq = kmem_zalloc(sizeof (*lq), KM_SLEEP);
	lq->lq_dcl = dcl;
	lq->lq_tw = tw;
	lq->lq_v = kmem_alloc(sizeof (*lq->lq_v), KM_SLEEP);
	if (dct_view_read(dcl, lq->lq_v, B_FALSE, zthr) != 0) {
		zfs_dbgmsg("clonedup: %s: LOOKUP cannot read the "
		    "table", spa_name(dcl->dcl_dp->dp_spa));
		/* a run that matched by its spill walk walks too */
		tw->tw_span_bad = B_TRUE;
		kmem_free(lq->lq_v, sizeof (*lq->lq_v));
		kmem_free(lq, sizeof (*lq));
		if (dct_comeback(dcl, zthr))
			return;
		goto out;
	}
	for (int s = 0; s < DCT_NSUB; s++)
		abandon += rs->trs_abandon[s];
	lq->lq_nsub = tw->tw_all && !tw->tw_fill ? DCT_NSUB : 1;
	dct_span(dcl, &lo, &bits);
	for (int s = 0; s < lq->lq_nsub; s++) {
		t += dsl_clonedup_tview_span_bytes(lq->lq_v, s, lo,
		    bits);
		l += dsl_clonedup_tview_levels(lq->lq_v, s);
	}
	mutex_enter(&dcl->dcl_lock);
	c = dcl->dcl_ngroups;
	lq->lq_shift = dcl->dcl_phys.dclp_partition_shift;
	mutex_exit(&dcl->dcl_lock);
	merge = c * l * DCT_BLKSZ >= t;
	for (int s = 0; merge && s < lq->lq_nsub; s++) {
		dsl_clonedup_titer_t *it;

		it = dsl_clonedup_titer_open(dcl, rs, lq->lq_v, s, lo,
		    bits);
		it->it_cu.cu_cutf = dct_run_cut;
		it->it_cu.cu_cuta = tw;
		lq->lq_s[s].qs_it = it;
	}
	if (!merge)
		lq->lq_lk = dsl_clonedup_tlk_create(dcl, rs);
	lq->lq_tr = dsl_clonedup_tres_create(dcl->dcl_dp);
	dct_lq_sp_open(lq);

	tw->tw_unserved = 0;
	mutex_enter(&dcl->dcl_lock);
	e = avl_first(&dcl->dcl_index);
	while (e != NULL) {
		uint64_t key = e->dce_key;
		uint64_t prop = e->dce_prop;
		boolean_t served = e->dce_src != NULL;
		dsl_clonedup_entry_t *n = e;
		uint64_t nkey;
		uint64_t nprop;

		while (n != NULL && n->dce_key == key &&
		    n->dce_prop == prop)
			n = AVL_NEXT(&dcl->dcl_index, n);
		nkey = n != NULL ? n->dce_key : 0;
		nprop = n != NULL ? n->dce_prop : 0;
		mutex_exit(&dcl->dcl_lock);
		if (dct_stop(dcl, zthr))
			break;
		if (!served)
			dct_lq_group(lq, key, prop);
		mutex_enter(&dcl->dcl_lock);
		/*
		 * A split frees entries, so seek again.  A cut ends
		 * LOOKUP, and the run counts.
		 */
		e = n == NULL || dcl->dcl_cut ? NULL :
		    dct_lq_seek(dcl, nkey, nprop);
	}
	if (e == NULL) {
		done = !dcl->dcl_cut;
		mutex_exit(&dcl->dcl_lock);
	}
	/*
	 * The next try looks up again the groups this one left
	 * without a source, and their stale entries count then.  The
	 * damage of this try stays, as no later try reads those
	 * blocks.
	 */
	back = !done && dct_comeback(dcl, zthr);
	if (back) {
		lq->lq_stale -= lq->lq_restale;
		lq->lq_sp_stale -= lq->lq_sp_restale;
	}
	dct_lq_sp_close(lq, done, back);

	for (int s = 0; s < DCT_NSUB; s++)
		abandon -= rs->trs_abandon[s];
	tw->tw_lk_damaged = tw->tw_lk_damaged ||
	    rs->trs_nbad != nbad || rs->trs_skips != skips ||
	    abandon != 0;
	zfs_dbgmsg("clonedup: %s: LOOKUP of partition %llu by %s, "
	    "%llu groups, %llu served, %llu stale, %llu left%s",
	    spa_name(dcl->dcl_dp->dp_spa),
	    (u_longlong_t)dcl->dcl_phys.dclp_partition,
	    merge ? "merge" : "point lookups", (u_longlong_t)c,
	    (u_longlong_t)lq->lq_matches, (u_longlong_t)lq->lq_stale,
	    (u_longlong_t)tw->tw_unserved,
	    tw->tw_lk_damaged ? ", damage" : "");
	DCL_BUMP(dcl, DCK_TABLE_LOADED, lq->lq_loaded);
	DCL_BUMP(dcl, DCK_TABLE_MATCHES, lq->lq_matches);
	DCL_BUMP(dcl, DCK_TABLE_MATCH_STALE, lq->lq_stale);
	for (int s = 0; s < DCT_NSUB; s++)
		dsl_clonedup_titer_close(lq->lq_s[s].qs_it);
	dsl_clonedup_tlk_destroy(lq->lq_lk);
	dsl_clonedup_tres_destroy(lq->lq_tr);
	dct_mem_look(dcl, -(int64_t)lq->lq_mem);
	dct_view_free(lq->lq_v);
	kmem_free(lq->lq_v, sizeof (*lq->lq_v));
	kmem_free(lq, sizeof (*lq));
	if (!done) {
		tw->tw_unserved = 1;
		if (back)
			return;
	}
out:
	/* scope all has no matching walk to serve what LOOKUP left */
	tw->tw_lk_short = !done && tw->tw_all && !tw->tw_fill;
	mutex_enter(&dcl->dcl_lock);
	tw->tw_done = B_TRUE;
	mutex_exit(&dcl->dcl_lock);
}

/*
 * LOOKUP's end, in syncing context.  Damage it met makes the next
 * prune due: prune_due goes in the root in this txg, and run end
 * keeps it.
 * The due decision came before LOOKUP, so this run does not prune
 * for it.  A dry run writes nothing.
 */
void
dsl_clonedup_table_lookup_done(dsl_clonedup_t *dcl, dmu_tx_t *tx)
{
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	dsl_clonedup_tw_t *tw;
	uint64_t root;
	int err = 0;

	if (!dsl_clonedup_table_active(dcl))
		return;
	tw = dct_tw(dcl);
	if (!tw->tw_lk_damaged)
		return;
	tw->tw_lk_damaged = B_FALSE;
	if (dcl->dcl_phys.dclp_flags & DSF_CLONEDUP_DRYRUN)
		return;
	tw->tw_damage_due = B_TRUE;
	zfs_dbgmsg("clonedup: %s: LOOKUP met damage, the next prune "
	    "is due", spa_name(dcl->dcl_dp->dp_spa));
	if (dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_DISCARD, &err) == 0 &&
	    err == 0)
		dct_set(mos, root, DCT_ROOT_PRUNE_DUE, 1, tx);
}

/* Whether LOOKUP left a group of the partition without a source. */
boolean_t
dsl_clonedup_table_unserved(dsl_clonedup_t *dcl)
{
	return (dcl->dcl_tbl != NULL &&
	    dct_tw(dcl)->tw_unserved != 0);
}

/*
 * The prune.  After its last TABLE a default run whose prune is due
 * and has room walks the pool from txg 0, see dct_visit_prune().
 * The zthr first builds what that walk needs, see dct_prune_prep().
 * Under scope all the walk also indexes each place of a takeover
 * key, and an APPLY over that index, the takeover APPLY, clones the
 * places of each key together.  MERGE follows, in the zthr.  Under
 * dups, and in a fill, the prune rides the run's matching walk when
 * it has one, see dsl_clonedup_table_ride_start(), and MERGE follows
 * the last TABLE.
 */

/* Slots of the dups key filter for each entry, and the fewest. */
#define	DCT_KF_SLOTS		16
#define	DCT_KF_MIN_SHIFT	10

static void
dct_kf_free(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	uint64_t bytes;
	uint8_t *kf;

	mutex_enter(&dcl->dcl_lock);
	kf = tw->tw_kf;
	bytes = tw->tw_kf_bytes;
	tw->tw_kf = NULL;
	tw->tw_kf_bytes = 0;
	mutex_exit(&dcl->dcl_lock);
	if (kf == NULL)
		return;
	vmem_free(kf, bytes);
	dct_mem_run(dcl, -(int64_t)bytes);
}

/*
 * The bytes of the dups key filter: a bit a slot, DCT_KF_SLOTS slots
 * for each entry of the shared sub-table by the root's count, halved
 * until the filter fits a quarter of the cap.  A count that does not
 * read gives the fewest bytes and the error.
 */
static int
dct_kf_size(dsl_clonedup_t *dcl, uint64_t *bytesp)
{
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t room = dsl_clonedup_mem_max(dcl) / 4;
	uint64_t ents[DCT_NSUB] = { 0, 0 };
	uint_t shift = DCT_KF_MIN_SHIFT;
	uint64_t root;
	int err = 0;

	if (dct_root_v(dcl, mos, &root) == 0)
		dct_entries_get(mos, root, ents, &err);
	while (err == 0 && shift < 62 &&
	    (1ULL << shift) / DCT_KF_SLOTS < ents[DCT_SHARED])
		shift++;
	while (shift > DCT_KF_MIN_SHIFT &&
	    (1ULL << shift) / NBBY > room)
		shift--;
	*bytesp = (1ULL << shift) / NBBY;
	return (err);
}

/*
 * Build the dups key filter, in the zthr, a slot for each key of the
 * shared sub-table, see dct_kf_size().  Its bytes count in
 * tw_mem_run while it lives, so the index and a spill take less.  A
 * block the stream cannot read leaves its keys out, and a table or a
 * count that does not read leaves the filter empty.  Returns EINTR
 * when the zthr stops, also at the end, as a read may have failed
 * for it.
 */
static int
dct_kf_build(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_tview_t *v;
	dsl_clonedup_titer_t *it;
	dsl_clonedup_tent_t e;
	uint64_t bytes;
	uint64_t n = 0;
	uint8_t *kf;
	int err = 0;
	int serr;

	if (tw->tw_kf != NULL)
		return (0);
	serr = dct_kf_size(dcl, &bytes);
	if (serr != 0 && !dct_comeback(dcl, zthr))
		DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
	kf = vmem_zalloc(bytes, KM_SLEEP);
	v = kmem_alloc(sizeof (*v), KM_SLEEP);
	if (serr == 0 && dct_view_read(dcl, v, B_FALSE, zthr) == 0) {
		it = dsl_clonedup_titer_open(dcl, &tw->tw_prs, v,
		    DCT_SHARED, 0, 0);
		while (dsl_clonedup_titer_next(it, &e)) {
			uint64_t slot = DCT_KEY(&e) &
			    (bytes * NBBY - 1);

			kf[slot / NBBY] |= 1 << (slot % NBBY);
			if ((++n & 1023) == 0 &&
			    dct_stop(dcl, zthr)) {
				err = SET_ERROR(EINTR);
				break;
			}
		}
		dsl_clonedup_titer_close(it);
		dct_view_free(v);
	} else {
		zfs_dbgmsg("clonedup: %s: the dups key filter cannot "
		    "read the table", spa_name(dcl->dcl_dp->dp_spa));
	}
	kmem_free(v, sizeof (*v));
	if (err == 0 && dct_stop(dcl, zthr))
		err = SET_ERROR(EINTR);
	if (err != 0) {
		vmem_free(kf, bytes);
		return (err);
	}
	mutex_enter(&dcl->dcl_lock);
	tw->tw_kf = kf;
	tw->tw_kf_bytes = bytes;
	mutex_exit(&dcl->dcl_lock);
	dct_mem_run(dcl, bytes);
	zfs_dbgmsg("clonedup: %s: the dups key filter took %llu keys "
	    "in %llu bytes", spa_name(dcl->dcl_dp->dp_spa),
	    (u_longlong_t)n, (u_longlong_t)bytes);
	return (0);
}

/*
 * What the dups key filter of a prune that rides will take, in
 * syncing context, see dct_kf_size(): 0 under scope all, which has
 * none, and once the filter is built, since tw_mem_run counts it
 * then.  A count that does not read gives the most the filter can
 * take.
 */
uint64_t
dsl_clonedup_table_kf_bytes(dsl_clonedup_t *dcl)
{
	boolean_t built;
	uint64_t bytes;

	if (!dsl_clonedup_table_active(dcl) || dct_tw(dcl)->tw_all)
		return (0);
	mutex_enter(&dcl->dcl_lock);
	built = dct_tw(dcl)->tw_kf != NULL;
	mutex_exit(&dcl->dcl_lock);
	if (built)
		return (0);
	if (dct_kf_size(dcl, &bytes) != 0) {
		bytes = MAX(dsl_clonedup_mem_max(dcl) / 4,
		    (1ULL << DCT_KF_MIN_SHIFT) / NBBY);
	}
	return (bytes);
}

static int
dct_tkey_compare(const void *a, const void *b)
{
	const dsl_clonedup_tkey_t *x = a;
	const dsl_clonedup_tkey_t *y = b;
	int c = TREE_CMP(x->dtq_key, y->dtq_key);

	return (c != 0 ? c : TREE_CMP(x->dtq_prop, y->dtq_prop));
}

static void
dct_tko_free(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	uint64_t mem;

	mutex_enter(&dcl->dcl_lock);
	zfs_btree_clear(&tw->tw_tko);
	mem = tw->tw_tko_mem;
	tw->tw_tko_mem = 0;
	tw->tw_tko_ready = B_FALSE;
	tw->tw_tko_loaded = 0;
	tw->tw_tko_room = 0;
	tw->tw_tko_left = 0;
	mutex_exit(&dcl->dcl_lock);
	dct_mem_run(dcl, -(int64_t)mem);
}

/*
 * Load the takeover set, in the zthr before a prune walk under scope
 * all: the key and prop of each counted record of the list.  The
 * set and the index the walk makes of their places share a quarter
 * of the cap.  The set takes at most an eighth of that, or one leaf
 * where the eighth is less, below a cap of 128 KiB.  So each prune
 * reads at least a leaf of the list, and records past the set wait
 * for the next prune.  A key's places can take the index more bytes
 * than the set's share leaves it a key, so the index may let go of
 * keys, whose records wait too, see dsl_clonedup_tko_insert().  The
 * index gets the quarter less the set's bytes, and never less than
 * the quarter less the eighth.  A block of the list that does not
 * read ends the set there.  Returns EINTR when the zthr stops, also
 * at the end, as a read may have failed for it.
 */
static int
dct_tko_load(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t quarter = dsl_clonedup_mem_max(dcl) / 4;
	uint64_t eighth = quarter / 8;
	uint64_t budget = MAX(eighth, BTREE_LEAF_SIZE);
	uint64_t per = DCT_BLKSZ / sizeof (dsl_clonedup_ttake_t);
	uint64_t tko[DCT_TKO_WORDS];
	dsl_clonedup_ttake_t *buf;
	boolean_t full = B_FALSE;
	uint64_t root;
	uint64_t keys;
	uint64_t mem;
	uint64_t i = 0;
	int err = 0;

	if (tw->tw_tko_ready)
		return (0);
	memset(tko, 0, sizeof (tko));
	if (dct_root_v(dcl, mos, &root) != 0 ||
	    dct_tko_get(mos, root, tko) != 0 || tko[DCT_TKO_OBJ] == 0)
		tko[DCT_TKO_COUNT] = 0;
	buf = kmem_alloc(per * sizeof (*buf), KM_SLEEP);
	while (i < tko[DCT_TKO_COUNT] && !full) {
		uint64_t n = MIN(per, tko[DCT_TKO_COUNT] - i);
		uint64_t j;

		if (dct_stop(dcl, zthr)) {
			err = SET_ERROR(EINTR);
			break;
		}
		err = dmu_read(mos, tko[DCT_TKO_OBJ],
		    sizeof (uint64_t) + i * sizeof (*buf),
		    n * sizeof (*buf), buf, DMU_READ_PREFETCH);
		if (err != 0)
			break;
		mutex_enter(&dcl->dcl_lock);
		for (j = 0; j < n; j++) {
			dsl_clonedup_tkey_t k;
			zfs_btree_index_t where;

			k.dtq_key = buf[j].dtk_key;
			k.dtq_prop = buf[j].dtk_prop;
			k.dtq_flags = 0;
			if (zfs_btree_find(&tw->tw_tko, &k,
			    &where) != NULL)
				continue;
			if ((tw->tw_tko.bt_num_nodes +
			    dsl_clonedup_bt_nodes(&tw->tw_tko,
			    &where)) * BTREE_LEAF_SIZE > budget) {
				full = B_TRUE;
				break;
			}
			zfs_btree_add_idx(&tw->tw_tko, &k, &where);
		}
		mutex_exit(&dcl->dcl_lock);
		i += j;
	}
	kmem_free(buf, per * sizeof (*buf));
	if (err != EINTR && dct_stop(dcl, zthr))
		err = SET_ERROR(EINTR);
	mutex_enter(&dcl->dcl_lock);
	if (err == EINTR)
		zfs_btree_clear(&tw->tw_tko);
	keys = zfs_btree_numnodes(&tw->tw_tko);
	mem = tw->tw_tko.bt_num_nodes * BTREE_LEAF_SIZE;
	if (err != EINTR) {
		tw->tw_tko_ready = B_TRUE;
		tw->tw_tko_loaded = i;
		tw->tw_tko_mem = mem;
		tw->tw_tko_room = keys == 0 ? 0 :
		    quarter - MIN(mem, eighth);
		tw->tw_tko_left = 0;
	}
	mutex_exit(&dcl->dcl_lock);
	if (err == EINTR)
		return (err);
	dct_mem_run(dcl, mem);
	zfs_dbgmsg("clonedup: %s: the takeover set holds %llu of "
	    "%llu records, %llu keys in %llu bytes, error %d",
	    spa_name(dcl->dcl_dp->dp_spa), (u_longlong_t)i,
	    (u_longlong_t)tko[DCT_TKO_COUNT], (u_longlong_t)keys,
	    (u_longlong_t)mem, err);
	return (0);
}

/*
 * Whether the takeover set holds key and prop, and has not dropped
 * them.  Only the walk's thread changes the set while it walks.
 */
boolean_t
dsl_clonedup_table_tko_has(dsl_clonedup_t *dcl, uint64_t key,
    uint64_t prop)
{
	dsl_clonedup_tkey_t k;
	dsl_clonedup_tkey_t *t;

	if (dcl->dcl_tbl == NULL || !dct_tw(dcl)->tw_tko_ready)
		return (B_FALSE);
	k.dtq_key = key;
	k.dtq_prop = prop;
	k.dtq_flags = 0;
	t = zfs_btree_find(&dct_tw(dcl)->tw_tko, &k, NULL);
	return (t != NULL && !(t->dtq_flags & DTQ_DROPPED));
}

/*
 * A takeover key whose places would take the index past its budget
 * leaves the set for this prune.  With wait its records stay on the
 * list for the next prune.  Without it MERGE leaves them off the new
 * list, and its last install counts them in table_takeovers_dropped,
 * see dct_pm_tko().  dcl_lock is held.
 */
void
dsl_clonedup_table_tko_drop(dsl_clonedup_t *dcl, uint64_t key,
    uint64_t prop, boolean_t wait)
{
	dsl_clonedup_tkey_t k;
	dsl_clonedup_tkey_t *t;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_tbl == NULL)
		return;
	k.dtq_key = key;
	k.dtq_prop = prop;
	k.dtq_flags = 0;
	t = zfs_btree_find(&dct_tw(dcl)->tw_tko, &k, NULL);
	if (t == NULL || (t->dtq_flags & DTQ_DROPPED))
		return;
	t->dtq_flags |= DTQ_DROPPED | (wait ? DTQ_WAIT : 0);
	dct_tw(dcl)->tw_tko_left++;
}

/* The takeover index's budget, 0 when the prune has no set. */
uint64_t
dsl_clonedup_table_tko_room(dsl_clonedup_t *dcl)
{
	if (!dsl_clonedup_table_active(dcl))
		return (0);
	return (dct_tw(dcl)->tw_tko_room);
}

/*
 * The blocks a prune puts in its spill: the table's entries, ents,
 * under a filled scope all, and the place records of the last prune
 * otherwise.  With no prune yet dsl_clonedup_blocks_estimate() gives
 * them, for the whole pool.
 */
static uint64_t
dct_prune_blocks(dsl_clonedup_t *dcl, const uint64_t *ents)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);

	if (tw->tw_all && !tw->tw_fill)
		return (ents[DCT_SHARED] + ents[DCT_UNSHARED]);
	if (tw->tw_pr.dpr_prune_records != 0)
		return (tw->tw_pr.dpr_prune_records);
	return (dsl_clonedup_blocks_estimate(dcl, 0));
}

/*
 * Whether a due prune has room, in syncing context or in a restart's
 * LOAD: its peak, 32 bytes a block for the spill, see
 * dct_prune_blocks(), and the table's bytes for each copy MERGE
 * writes beside the old table, fits a quarter of the free space
 * above slop.  The table's bytes are its entries.  A root or a count
 * that does not read gives no room and the error.
 */
static int
dct_prune_room(dsl_clonedup_t *dcl, boolean_t *roomp)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t ents[DCT_NSUB] = { 0, 0 };
	uint64_t root;
	uint64_t blocks;
	uint64_t copies;
	uint64_t avail;
	uint64_t peak;
	int err;

	*roomp = B_FALSE;
	if ((err = dct_root_v(dcl, mos, &root)) == 0)
		dct_entries_get(mos, root, ents, &err);
	if (err != 0) {
		zfs_dbgmsg("clonedup: %s: the prune's room test "
		    "cannot read the table, error %d",
		    spa_name(dp->dp_spa), err);
		return (err);
	}
	blocks = dct_prune_blocks(dcl, ents);
	copies = (tw->tw_policy & DCT_POLICY_FULL) ?
	    spa_max_replication(dp->dp_spa) : 1;
	peak = (blocks + (ents[DCT_SHARED] + ents[DCT_UNSHARED]) *
	    copies) * sizeof (dsl_clonedup_tent_t);
	avail = dct_space_free(dp);
	zfs_dbgmsg("clonedup: %s: the prune needs %llu bytes of %llu "
	    "free, %llu blocks", spa_name(dp->dp_spa),
	    (u_longlong_t)peak, (u_longlong_t)avail,
	    (u_longlong_t)blocks);
	*roomp = peak <= avail / 4;
	return (0);
}

/*
 * Whether the run prunes after its last TABLE: a default run whose
 * prune is due and has room, does not ride the run's matching walk,
 * whose MERGE has not ended before a restart, and none of whose
 * TABLEs held its partition back, see dct_table().  The prune then
 * stays due for the next run.  dcl_lock is held.
 */
boolean_t
dsl_clonedup_table_prunes(dsl_clonedup_t *dcl)
{
	uint64_t f = dcl->dcl_phys.dclp_tflags;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	return (dsl_clonedup_table_active(dcl) &&
	    dct_default_run(dcl) && (f & DCLP_TF_DUE) &&
	    !(f & (DCLP_TF_RIDING | DCLP_TF_MERGED)) &&
	    !(f & DCLP_TF_HELD) && dct_tw(dcl)->tw_prune_room);
}

/*
 * Whether the due prune rode the run's matching walk, so MERGE
 * follows the last TABLE, see dsl_clonedup_ride().  dcl_lock is
 * held.
 */
boolean_t
dsl_clonedup_table_rode(dsl_clonedup_t *dcl)
{
	uint64_t f = dcl->dcl_phys.dclp_tflags;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	return (dsl_clonedup_table_active(dcl) &&
	    dct_default_run(dcl) && (f & DCLP_TF_DUE) &&
	    (f & DCLP_TF_RIDING) && !(f & DCLP_TF_MERGED));
}

/*
 * The bytes a prune that rides adds to the matching spill, a place
 * record for each block, see dct_prune_blocks().  It rides only
 * under dups or in a fill, so the table's entries do not count.
 * dcl_lock is held.
 */
uint64_t
dsl_clonedup_table_ride_bytes(dsl_clonedup_t *dcl)
{
	static const uint64_t none[DCT_NSUB] = { 0, 0 };

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (!dsl_clonedup_table_active(dcl) ||
	    !(dcl->dcl_phys.dclp_tflags & DCLP_TF_RIDING))
		return (0);
	return (dct_prune_blocks(dcl, none) *
	    sizeof (dsl_clonedup_tent_t));
}

/*
 * Before the prune walk, in the zthr: under dups the dups key
 * filter, under scope all the takeover set.  Both count in
 * tw_mem_run before the walk's spill takes B.  The spill a dups
 * run's partitions read goes first.
 */
static void
dct_prune_prep(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	int err = 0;

	if (dct_comeback(dcl, zthr))
		return;
	dct_srt_off(dcl, zthr);
	if (tw->tw_active && !dct_stop(dcl, zthr)) {
		err = tw->tw_all ? dct_tko_load(dcl, zthr) :
		    dct_kf_build(dcl, zthr);
	} else {
		err = SET_ERROR(EINTR);
	}
	if (err != 0 && dct_comeback(dcl, zthr))
		return;
	mutex_enter(&dcl->dcl_lock);
	tw->tw_done = B_TRUE;
	mutex_exit(&dcl->dcl_lock);
}

/*
 * The prune walk starts, in syncing context.  Its places go to a
 * spill that leaves the takeover index its budget, the prune's hook
 * runs, and the walk counts in table_walks.
 */
void
dsl_clonedup_table_prune_start(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;

	if (!dsl_clonedup_table_active(dcl))
		return;
	tw = dct_tw(dcl);
	dsl_clonedup_table_spill_start(dcl, 1ULL << DCT_SP_PLACE,
	    B_TRUE, tw->tw_tko_room);
	tw->tw_pruning = B_TRUE;
	DCL_BUMP(dcl, DCK_TABLE_WALKS, 1);
}

/*
 * Whether the zthr builds a riding prune's key filter before the
 * spill walk: under dups, when it is not there yet.  A fill puts
 * every block in the spill and needs none.  dcl_lock is held.
 */
boolean_t
dsl_clonedup_table_ride_prep(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (!dsl_clonedup_table_active(dcl))
		return (B_FALSE);
	tw = dct_tw(dcl);
	if (tw->tw_all || tw->tw_kf != NULL)
		return (B_FALSE);
	tw->tw_done = B_FALSE;
	return (B_TRUE);
}

/*
 * The step before a spill walk the prune rides, in the zthr: the
 * dups key filter.  A filter that does not build passes only the
 * blocks the BRT shares, and MERGE then drops no entry for want of
 * a record.
 */
static void
dct_ride_prep(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	boolean_t step;
	int err = 0;

	if (dct_comeback(dcl, zthr))
		return;
	mutex_enter(&dcl->dcl_lock);
	step = dcl->dcl_spill_prep && !tw->tw_done;
	mutex_exit(&dcl->dcl_lock);
	if (!step)
		return;
	if (tw->tw_active && !dct_stop(dcl, zthr))
		err = dct_kf_build(dcl, zthr);
	else
		err = SET_ERROR(EINTR);
	if (err != 0 && dct_comeback(dcl, zthr))
		return;
	mutex_enter(&dcl->dcl_lock);
	tw->tw_done = B_TRUE;
	mutex_exit(&dcl->dcl_lock);
}

/*
 * A matching walk the due prune rides starts, in syncing context:
 * the spill walk of a run that counted, whose spill holds kinds
 * besides the places, or a one-partition MATCH.  B leaves leave
 * bytes of what the cap leaves for the index, and with keep the
 * places stay in memory when they fit one half.  The prune's hook
 * runs on the walk, and the walk counts in table_walks.
 */
void
dsl_clonedup_table_ride_start(dsl_clonedup_t *dcl, uint64_t kinds,
    boolean_t keep, uint64_t leave)
{
	dsl_clonedup_tw_t *tw;

	if (!dsl_clonedup_table_active(dcl))
		return;
	tw = dct_tw(dcl);
	dsl_clonedup_table_spill_start(dcl,
	    kinds | 1ULL << DCT_SP_PLACE, keep, leave);
	tw->tw_pruning = B_TRUE;
	DCL_BUMP(dcl, DCK_TABLE_WALKS, 1);
	zfs_dbgmsg("clonedup: %s: the prune rides the %s",
	    spa_name(dcl->dcl_dp->dp_spa),
	    kinds != 0 ? "spill walk" : "match walk");
}

/*
 * A walk ended, in syncing context.  When it pruned, the zthr writes
 * what the spill holds, and after the prune's own walk the APPLY
 * that follows is the takeover APPLY.
 */
void
dsl_clonedup_table_prune_end(dsl_clonedup_t *dcl, dmu_tx_t *tx)
{
	dsl_clonedup_tw_t *tw;

	if (!dsl_clonedup_table_active(dcl))
		return;
	tw = dct_tw(dcl);
	if (!tw->tw_pruning)
		return;
	tw->tw_pruning = B_FALSE;
	if (dcl->dcl_phys.dclp_phase == POOL_CLONEDUP_PRUNE)
		tw->tw_prune_walked = B_TRUE;
	if (!dsl_clonedup_table_spill_end(dcl, tx)) {
		zfs_dbgmsg("clonedup: %s: the prune walk lost its "
		    "spill", spa_name(dcl->dcl_dp->dp_spa));
	}
}

/* Whether the prune's own walk ended, see prune_end. */
boolean_t
dsl_clonedup_table_prune_walked(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_active(dcl) &&
	    dct_tw(dcl)->tw_prune_walked);
}

/*
 * Free what the prune held: its spill, which a cleanup retires, the
 * dups key filter, the takeover set and the takeover APPLY's picks.
 */
static void
dct_prune_free(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dct_srt_off(dcl, zthr);
	dct_kf_free(dcl);
	dct_tko_free(dcl);
	dct_part_free(dcl);
}

/*
 * MERGE.  It holds the right to the range records from start to end,
 * so receives fold nothing meanwhile, and streams the table in key
 * order against the prune's place records, a few records a step.
 * Each step writes a new base for each record it covers and a record
 * of its own for keys in a gap, and installs them.  The step that
 * reaches the last key first writes the takeover records the prune
 * did not handle to a new list, and its install puts the list in.
 */

/* Txgs of writes, at zfs_clonedup_table_txg_bytes, a step takes. */
#define	DCT_PM_TXGS		8

typedef struct dct_pm {
	dsl_clonedup_t	*pm_dcl;
	dct_sm_t	pm_sm;		/* the place records */
	boolean_t	pm_have;	/* pm_rec is the next one */
	dsl_clonedup_tent_t pm_rec;
	uint64_t	pm_recs;	/* records read */
	dsl_clonedup_tcand_t *pm_cand;	/* the next pick */
	zfs_btree_index_t pm_ci;
	dct_cutf_t	pm_cutf;	/* a riding prune's cut */
	void		*pm_cuta;
	uint64_t	pm_max_txg;
	uint64_t	pm_loaded;	/* entries read */
	/* each sub-table's batches a step reads */
	dsl_clonedup_tbatch_t pm_log[DCT_NSUB][DCT_LOG_SLOTS];
	uint_t		pm_nlog[DCT_NSUB];
	/* the takeover list the last install puts in */
	boolean_t	pm_tko_swap;
	uint64_t	pm_tko_old;
	uint64_t	pm_tko[DCT_TKO_WORDS];
	uint64_t	pm_tko_bytes;
	uint64_t	pm_tko_dropped;
} dct_pm_t;

static void
dct_pm_adv(dct_pm_t *pm)
{
	pm->pm_have = dct_sm_next(&pm->pm_sm, &pm->pm_rec);
	if (pm->pm_have)
		pm->pm_recs++;
}

/*
 * Whether place record rec names a better place than entry e, by
 * dct_better() over the bits an entry keeps on disk.
 */
static boolean_t
dct_pm_better(const dsl_clonedup_tent_t *rec,
    const dsl_clonedup_tent_t *e)
{
	dsl_clonedup_tent_t d = *rec;

	d.dte_w[2] &= DCT_W2_DISK;
	return (dct_better(&d, e));
}

/*
 * One key of MERGE, by its rules in this order.  kv holds what the
 * table holds, cand the takeover APPLY's pick and rec the reduced
 * place record.
 * 1. An entry born after dclp_max_txg stays, as the walk could not
 *    see its block.
 * 2. Under scope all a pick replaces the key's entry.
 * 3. With a named record the entry stays unless it has the re-home
 *    bit or dct_better() prefers the record, and then the record
 *    replaces it.  On a riding prune a record past its lineage's cut
 *    replaces nothing.  Two places or SHARED put the key in the
 *    shared sub-table, one place in the unshared one under all and
 *    nowhere under dups.
 * 4. With records and no named one the entry stays.
 * 5. With no record the entry goes when the walk recorded every
 *    place of its key: under all, and under dups when the dups key
 *    filter holds the key.
 * 6. A named record and no entry give the key one, as rule 3 puts
 *    it.
 */
static void
dct_pm_key(dct_pm_t *pm, dct_merge_t *m, dct_out_t *o, dct_kv_t *kv,
    const dsl_clonedup_tent_t *key, const dsl_clonedup_tcand_t *cand,
    const dsl_clonedup_tent_t *rec)
{
	dsl_clonedup_tw_t *tw = m->m_tw;
	dsl_clonedup_tent_t ent[DCT_NSUB];
	dsl_clonedup_tent_t fin;
	boolean_t have[DCT_NSUB] = { B_FALSE, B_FALSE };
	boolean_t keep = B_FALSE;
	boolean_t had = B_FALSE;
	int es = -1;
	int out = -1;
	int sub;

	memset(ent, 0, sizeof (ent));
	memset(&fin, 0, sizeof (fin));
	for (int s = 0; s < DCT_NSUB; s++) {
		if (!kv[s].kv_fin_ok)
			continue;
		had = B_TRUE;
		pm->pm_loaded++;
		if (dct_judge(m, s, &kv[s].kv_fin, &ent[s], &sub) !=
		    DJ_KEEP)
			continue;
		have[s] = B_TRUE;
		if (es < 0)
			es = s;
		if (DCT_LBIRTH(&ent[s]) > pm->pm_max_txg)
			keep = B_TRUE;
	}

	if (keep) {
		/* rule 1 */
	} else if (tw->tw_all && cand != NULL) {
		fin = cand->dtc_ent;
		out = DCT_SHARED;
	} else if (rec != NULL && (rec->dte_w[2] & DCT_W2_NAMED)) {
		boolean_t take = es < 0;

		if (es >= 0 && (pm->pm_cutf == NULL ||
		    !dct_late(pm->pm_cutf, pm->pm_cuta, rec))) {
			take = (ent[es].dte_w[2] & DCT_W2_REHOME) ||
			    dct_pm_better(rec, &ent[es]);
		}
		if (take) {
			fin = *rec;
			fin.dte_w[2] &= DCT_W2_DISK;
		} else {
			fin = ent[es];
		}
		if (DCT_W2_PCOUNT(rec) >= 2 ||
		    (rec->dte_w[2] & DCT_W2_SHARED))
			out = DCT_SHARED;
		else if (tw->tw_all)
			out = DCT_UNSHARED;
	} else if (rec != NULL || (es >= 0 && !tw->tw_all &&
	    !dct_kf_has(tw, DCT_KEY(key)))) {
		/* rule 4, and rule 5 for a key the filter lacks */
		keep = B_TRUE;
	}

	if (keep) {
		for (int s = 0; s < DCT_NSUB; s++) {
			dct_emit(m, o, s, have[s] ? &ent[s] : NULL,
			    &kv[s]);
		}
		if (had && es < 0)
			m->m_dropped++;
		return;
	}
	if (out >= 0 && !had)
		m->m_added++;
	if (out < 0 && had)
		m->m_dropped++;
	if (out >= 0 && es >= 0 && (fin.dte_w[1] !=
	    ent[es].dte_w[1] || DCT_BLKID(&fin) !=
	    DCT_BLKID(&ent[es]) || fin.dte_w[3] != ent[es].dte_w[3]))
		m->m_moved++;
	for (int s = 0; s < DCT_NSUB; s++)
		dct_emit(m, o, s, s == out ? &fin : NULL, &kv[s]);
}

/*
 * The batches a step reads.  Once every TABLE of the run took the
 * log, the records hold what the batches from before the run held,
 * and a batch's entry would hide a pick TABLE wrote over it, so a
 * step reads only the batches receives added since.
 */
static void
dct_pm_log(dct_pm_t *pm, const dsl_clonedup_tview_t *v,
    const dsl_clonedup_tw_t *tw)
{
	for (int s = 0; s < DCT_NSUB; s++) {
		pm->pm_nlog[s] = 0;
		for (uint_t i = 0; i < v->v_nlog[s]; i++) {
			const dsl_clonedup_tbatch_t *b =
			    &v->v_log[s][i];

			if (tw->tw_log_ok &&
			    b->dtg_seq < tw->tw_logseq)
				continue;
			pm->pm_log[s][pm->pm_nlog[s]++] = *b;
		}
	}
}

/*
 * The keys of one step: the records m_in[f] to m_in[l - 1], the
 * log's batches over m_clo to m_chi, and the picks and the place
 * records up to m_chi.  A place record that does not read fails the
 * step.
 */
static void
dct_pm_run(dct_pm_t *pm, dct_merge_t *m, zthr_t *zthr, uint64_t f,
    uint64_t l)
{
	dsl_clonedup_t *dcl = m->m_dcl;
	dsl_clonedup_tw_t *tw = m->m_tw;
	const dsl_clonedup_tview_t *v = m->m_v;
	dct_mrun_t *mr = kmem_alloc(sizeof (*mr), KM_SLEEP);
	dct_cur_t *cu = mr->mr_cu;
	dct_kv_t *head = mr->mr_head;
	boolean_t hv[DCT_NSUB];
	uint64_t n = 0;

	for (int s = 0; s < DCT_NSUB; s++) {
		dct_cur_init(&cu[s], dcl, &tw->tw_prs, s, &m->m_in[f],
		    l - f, B_TRUE);
		dct_cur_log(&cu[s], pm->pm_log[s], pm->pm_nlog[s],
		    v->v_fkey, v->v_fepoch, m->m_clo, m->m_chi);
		hv[s] = dct_cur_next(&cu[s], &head[s]);
	}
	for (;;) {
		const dsl_clonedup_tent_t *k = NULL;
		const dsl_clonedup_tcand_t *c = NULL;
		dsl_clonedup_tcand_t *pc = pm->pm_cand;
		dsl_clonedup_tent_t key;
		dsl_clonedup_tent_t rec;
		dct_kv_t *kv = mr->mr_kv;
		boolean_t hr = B_FALSE;

		if ((++n & 1023) == 0 && dct_stop(dcl, zthr)) {
			m->m_w.w_err = SET_ERROR(EINTR);
			break;
		}
		for (int s = 0; s < DCT_NSUB; s++) {
			if (hv[s] && (k == NULL ||
			    dct_cmp(dct_kv_key(&head[s]), k) < 0))
				k = dct_kv_key(&head[s]);
		}
		if (pc != NULL && DCT_KEY(&pc->dtc_ent) <= m->m_chi &&
		    (k == NULL || dct_cmp(&pc->dtc_ent, k) < 0))
			k = &pc->dtc_ent;
		if (pm->pm_have && DCT_KEY(&pm->pm_rec) <= m->m_chi &&
		    (k == NULL || dct_cmp(&pm->pm_rec, k) < 0))
			k = &pm->pm_rec;
		if (k == NULL)
			break;
		/* k points at a head the cursors are about to move */
		key = *k;

		memset(kv, 0, sizeof (mr->mr_kv));
		for (int s = 0; s < DCT_NSUB; s++) {
			if (hv[s] && dct_cmp(dct_kv_key(&head[s]),
			    &key) == 0) {
				kv[s] = head[s];
				hv[s] = dct_cur_next(&cu[s],
				    &head[s]);
			}
		}
		if (pc != NULL && dct_cmp(&pc->dtc_ent, &key) == 0) {
			c = pc;
			pm->pm_cand = zfs_btree_next(&tw->tw_cand,
			    &pm->pm_ci, &pm->pm_ci);
		}
		if (pm->pm_have && dct_cmp(&pm->pm_rec, &key) == 0) {
			rec = pm->pm_rec;
			hr = B_TRUE;
			dct_pm_adv(pm);
			if (pm->pm_sm.sm_err != 0) {
				m->m_w.w_err = SET_ERROR(EIO);
				break;
			}
		}
		dct_pm_key(pm, m, dct_route(m, DCT_KEY(&key)), kv,
		    &key, c, hr ? &rec : NULL);
	}
	for (int s = 0; s < DCT_NSUB; s++)
		dct_cur_fini(&cu[s]);
	kmem_free(mr, sizeof (*mr));
}

/*
 * A record of the step that no key came to holds nothing that reads.
 * It gets an empty output, so the install drops it and retires its
 * segments.  The outputs before are in key order.
 */
static void
dct_pm_rest(dct_merge_t *m, uint64_t f, uint64_t l)
{
	uint_t nout = m->m_nout;
	uint_t j = 0;

	for (uint64_t i = f; i < l; i++) {
		dct_out_t *o;

		while (j < nout && m->m_out[j].o_in < (int64_t)i)
			j++;
		if (j < nout && m->m_out[j].o_in == (int64_t)i)
			continue;
		o = dct_out_new(m);
		o->o_lo = m->m_in[i].dcr_lo;
		o->o_bits = m->m_in[i].dcr_bits;
		o->o_in = (int64_t)i;
	}
}

/*
 * Whether a record the takeover set read in goes on the new list:
 * its key waits, see dsl_clonedup_table_tko_drop(), and it adds to
 * *waitp.  A record of a key the index dropped adds to *gonep.
 */
static boolean_t
dct_tko_waits(dsl_clonedup_t *dcl, const dsl_clonedup_ttake_t *tk,
    uint64_t *waitp, uint64_t *gonep)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_tkey_t k;
	dsl_clonedup_tkey_t *t;
	uint64_t f;

	k.dtq_key = tk->dtk_key;
	k.dtq_prop = tk->dtk_prop;
	k.dtq_flags = 0;
	mutex_enter(&dcl->dcl_lock);
	ASSERT(tw->tw_tko_ready);
	t = zfs_btree_find(&tw->tw_tko, &k, NULL);
	f = t != NULL ? t->dtq_flags : 0;
	mutex_exit(&dcl->dcl_lock);
	if (f & DTQ_WAIT) {
		(*waitp)++;
		return (B_TRUE);
	}
	if (f & DTQ_DROPPED)
		(*gonep)++;
	return (B_FALSE);
}

/*
 * The takeover records the prune did not handle go to a new list
 * before the last install, which puts it in.  They are the records
 * of the keys the index let go whose own places fit its budget
 * (DTQ_WAIT), which come first, and the ones past those the
 * takeover set read in.  A key the set held otherwise went through
 * the takeover APPLY when the walk found it, or has no places left
 * when the walk did not.  The records of a key whose own places
 * passed the budget, and those of a block past the set that does
 * not read, leave the list, and the install counts them in
 * table_takeovers_dropped.  A block the set read in that does not
 * read a second time, or a new list that cannot be written, leaves
 * the old list in place.  Returns EINTR when the zthr stops.
 */
static int
dct_pm_tko(dct_pm_t *pm, zthr_t *zthr)
{
	dsl_clonedup_t *dcl = pm->pm_dcl;
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t per = DCT_BLKSZ / sizeof (dsl_clonedup_ttake_t);
	uint64_t tko[DCT_TKO_WORDS];
	dsl_clonedup_ttake_t *buf;
	dct_tkow_t *kw;
	uint64_t root;
	uint64_t i;
	uint64_t set;
	uint64_t n = 0;
	uint64_t wait = 0;
	uint64_t gone = 0;
	uint64_t lost = 0;
	uint64_t bytes = 0;
	uint64_t obj;
	uint64_t txg;
	boolean_t keep = B_FALSE;
	int err = 0;

	pm->pm_tko_swap = B_FALSE;
	if ((err = dct_root_v(dcl, mos, &root)) == 0)
		err = dct_tko_get(mos, root, tko);
	if (err != 0 && err != ENOENT && dct_stop(dcl, zthr))
		return (SET_ERROR(EINTR));
	if (err != 0 || tko[DCT_TKO_OBJ] == 0)
		return (0);
	/* the guard words stay, see dct_tko_write() */
	pm->pm_tko_old = tko[DCT_TKO_OBJ];
	memcpy(pm->pm_tko, tko, sizeof (tko));
	pm->pm_tko[DCT_TKO_OBJ] = 0;
	pm->pm_tko[DCT_TKO_TXG] = 0;
	pm->pm_tko[DCT_TKO_COUNT] = 0;
	pm->pm_tko_bytes = 0;
	pm->pm_tko_dropped = 0;
	i = tw->tw_tko_ready ? tw->tw_tko_loaded : 0;
	set = i;
	/* the set's records again, for the keys the index let go */
	if (tw->tw_tko_ready && tw->tw_tko_left > 0)
		i = 0;
	if (i >= tko[DCT_TKO_COUNT]) {
		pm->pm_tko_swap = B_TRUE;
		return (0);
	}

	kw = kmem_zalloc(sizeof (*kw), KM_SLEEP);
	kw->kw_w.w_dcl = dcl;
	kw->kw_w.w_zthr = zthr;
	list_create(&kw->kw_w.w_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	dct_wlimits(&kw->kw_w, tw->tw_policy);
	kw->kw_b = dct_bld_new(&kw->kw_w, tw->tw_policy);
	kw->kw_b->b_list = B_TRUE;
	kw->kw_b->b_run = B_TRUE;
	mutex_enter(&dcl->dcl_lock);
	kw->kw_b->b_spgen = tw->tw_sp.dsp_gen;
	mutex_exit(&dcl->dcl_lock);
	kw->kw_off = sizeof (uint64_t);
	buf = kmem_alloc(per * sizeof (*buf), KM_SLEEP);
	while (i < tko[DCT_TKO_COUNT]) {
		uint64_t k = MIN(per, tko[DCT_TKO_COUNT] - i);

		if (dct_stop(dcl, zthr)) {
			kw->kw_w.w_err = SET_ERROR(EINTR);
			break;
		}
		if (dmu_read(mos, tko[DCT_TKO_OBJ],
		    sizeof (uint64_t) + i * sizeof (*buf),
		    k * sizeof (*buf), buf, DMU_READ_PREFETCH) != 0) {
			/* one that failed for the stop loses none */
			if (dct_stop(dcl, zthr)) {
				kw->kw_w.w_err = SET_ERROR(EINTR);
				break;
			}
			if (i < set) {
				keep = B_TRUE;
				break;
			}
			lost += k;
		} else {
			for (uint64_t j = 0; j < k; j++) {
				if (i + j < set && !dct_tko_waits(dcl,
				    &buf[j], &wait, &gone))
					continue;
				dct_tko_put(kw, &buf[j]);
				bytes += buf[j].dtk_dsize;
				n++;
			}
		}
		i += k;
	}
	kmem_free(buf, per * sizeof (*buf));
	dct_tko_flush(kw);
	dct_push(&kw->kw_w);
	err = dct_drain(&kw->kw_w);
	if (err != 0 && !dct_cancelled(zthr))
		(void) dct_wait(dcl, zthr, kw->kw_w.w_prev_txg);
	obj = kw->kw_b->b_seg;
	txg = kw->kw_b->b_txg;
	dct_bld_free_all(&kw->kw_w);
	kmem_free(kw, sizeof (*kw));

	if (err == 0 && !keep && (n == 0 || (obj != 0 &&
	    dct_srt_kept(dcl, obj)))) {
		pm->pm_tko_swap = B_TRUE;
		pm->pm_tko[DCT_TKO_OBJ] = n == 0 ? 0 : obj;
		pm->pm_tko[DCT_TKO_TXG] = n == 0 ? 0 : txg;
		pm->pm_tko[DCT_TKO_COUNT] = n;
		pm->pm_tko_bytes = bytes;
		pm->pm_tko_dropped = gone + lost;
	}
	zfs_dbgmsg("clonedup: %s: MERGE leaves %llu takeover "
	    "records, %llu bytes, %llu of them waiting from the set, "
	    "%llu dropped, %llu lost to read errors, %s",
	    spa_name(dcl->dcl_dp->dp_spa), (u_longlong_t)n,
	    (u_longlong_t)bytes, (u_longlong_t)wait,
	    (u_longlong_t)gone, (u_longlong_t)lost,
	    pm->pm_tko_swap ? "on a new list" : "the old list stays");
	if (err != 0 && dct_cancelled(zthr))
		return (err);
	return (0);
}

/*
 * In the last install's sync task.  While "takeover" still names the
 * list MERGE read, it goes to the new list, or away when nothing is
 * left, the old list retires, and table_takeovers_dropped counts the
 * records MERGE left off unjoined.  prune_records gets the place
 * records MERGE read.  The log's batches from before the run retire,
 * since the new bases hold what they held.
 */
static void
dct_pm_last_sync(dct_install_t *di, uint64_t root, uint64_t pending,
    uint64_t freeing, uint64_t gen, dmu_tx_t *tx)
{
	dsl_clonedup_t *dcl = di->di_dcl;
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t tko[DCT_TKO_WORDS];
	uint64_t old = di->di_tko_old;
	uint64_t nobj = di->di_tko[DCT_TKO_OBJ];

	if (di->di_tko_swap && dct_tko_get(mos, root, tko) == 0 &&
	    tko[DCT_TKO_OBJ] == old && (nobj == 0 ||
	    dct_srt_kept(dcl, nobj))) {
		if (nobj == 0) {
			dct_tko_drop(mos, root, tx);
		} else {
			VERIFY0(zap_update(mos, root,
			    DCT_ROOT_TAKEOVER, sizeof (uint64_t),
			    DCT_TKO_WORDS, di->di_tko, tx));
			dct_set(mos, root, DCT_ROOT_TAKEOVER_BYTES,
			    di->di_tko_bytes, tx);
		}
		DCL_BUMP(dcl, DCK_TABLE_TAKEOVERS_DROPPED,
		    di->di_tko_dropped);
		if (pending != 0 &&
		    zap_lookup_int(mos, pending, old) == 0) {
			VERIFY0(zap_remove_int(mos, pending, old,
			    tx));
			dct_retire(mos, freeing, old, gen, tx);
			mutex_enter(&dcl->dcl_tbl->dtb_lock);
			dcl->dcl_tbl->dtb_freeing = B_TRUE;
			mutex_exit(&dcl->dcl_tbl->dtb_lock);
		}
	}
	dct_set(mos, root, DCT_ROOT_PRUNE_RECORDS, di->di_prune_recs,
	    tx);
	dct_log_retire(dcl, mos, root, di->di_logseq, -1, tx);
}

/*
 * One step of MERGE from key *posp: the records from the first one
 * at or past it, as many as DCT_PM_TXGS txgs of writes take and one
 * at least, and the keys up to the next record.  The step reads the
 * view again, since the install before changed it.  Its readers
 * pass a block that does not read and never give a sub-table up,
 * see dct_bad_add().
 */
static int
dct_pm_step(dct_pm_t *pm, zthr_t *zthr, uint64_t *posp,
    boolean_t *lastp)
{
	dsl_clonedup_t *dcl = pm->pm_dcl;
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_pool_t *dp = dcl->dcl_dp;
	dsl_clonedup_tview_t *v;
	dsl_clonedup_range_t *r;
	dct_install_t *di;
	dct_merge_t *m;
	uint64_t budget;
	uint64_t ents = 0;
	uint64_t txg = 0;
	uint64_t f = 0;
	uint64_t l;
	uint64_t nr;
	int err;

	v = kmem_alloc(sizeof (*v), KM_SLEEP);
	if ((err = dct_view_read(dcl, v, B_FALSE, zthr)) != 0) {
		kmem_free(v, sizeof (*v));
		return (err);
	}
	r = v->v_r;
	nr = v->v_nr;
	while (f < nr && dct_hi(r[f].dcr_lo, r[f].dcr_bits) < *posp)
		f++;
	m = kmem_zalloc(sizeof (*m), KM_SLEEP);
	m->m_dcl = dcl;
	m->m_tw = tw;
	m->m_w.w_dcl = dcl;
	m->m_w.w_zthr = zthr;
	dct_wlimits(&m->m_w, tw->tw_policy);
	budget = DCT_PM_TXGS * dct_rec_target(&m->m_w);
	for (l = f; l < nr; l++) {
		uint64_t e = r[l].dcr_entries[DCT_SHARED] +
		    r[l].dcr_entries[DCT_UNSHARED];

		if (l > f && ents + e > budget)
			break;
		ents += e;
	}
	*lastp = l == nr;
	m->m_in = r;
	m->m_nin = nr;
	m->m_v = v;
	m->m_base = B_TRUE;
	m->m_per = B_TRUE;
	m->m_ri = f;
	m->m_rovl = kmem_zalloc(MAX(nr, 1) * sizeof (boolean_t),
	    KM_SLEEP);
	m->m_clo = *posp;
	m->m_chi = *lastp ? UINT64_MAX : r[l].dcr_lo - 1;
	m->m_olast = -1;
	list_create(&m->m_w.w_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	dct_pm_log(pm, v, tw);

	/* objects a stopped write left behind go first */
	err = dct_dispatch(dp, dct_cleanup_sync, dcl, &txg);
	if (err == 0 && pm->pm_sm.sm_err != 0)
		err = SET_ERROR(EIO);
	if (err == 0) {
		dct_pm_run(pm, m, zthr, f, l);
		for (uint_t i = 0; i < m->m_nout; i++) {
			for (int s = 0; s < DCT_NSUB; s++)
				dct_bld_finish(&m->m_w,
				    m->m_out[i].o_bld[s]);
		}
		dct_pm_rest(m, f, l);
		dct_push(&m->m_w);
		err = dct_drain(&m->m_w);
	}
	if (err == 0 && *lastp)
		err = dct_pm_tko(pm, zthr);

	if (err == 0) {
		/* the install's sync task frees di */
		di = dct_install_new(m, r, nr);
		if (*lastp) {
			di->di_last = B_TRUE;
			di->di_tko_swap = pm->pm_tko_swap;
			di->di_tko_old = pm->pm_tko_old;
			memcpy(di->di_tko, pm->pm_tko,
			    sizeof (di->di_tko));
			di->di_tko_bytes = pm->pm_tko_bytes;
			di->di_tko_dropped = pm->pm_tko_dropped;
			di->di_prune_recs = pm->pm_recs;
			di->di_logseq = tw->tw_logseq;
		}
		mutex_enter(&dcl->dcl_lock);
		tw->tw_install_ok = B_FALSE;
		di->di_seq = ++tw->tw_install_seq;
		mutex_exit(&dcl->dcl_lock);
		err = dct_install_hold(di, zthr, v->v_dict, "MERGE");
		if (err == 0) {
			err = dct_dispatch(dp, dct_install_sync, di,
			    &txg);
		}
		if (err != 0) {
			dct_install_free(di);
		} else {
			err = dct_wait(dcl, zthr, txg);
			/* as for TABLE's install */
			mutex_enter(&dcl->dcl_lock);
			if (tw->tw_install_ok) {
				err = 0;
			} else {
				tw->tw_install_seq++;
				if (err == 0)
					err = SET_ERROR(EAGAIN);
			}
			mutex_exit(&dcl->dcl_lock);
		}
	}
	if (err == 0) {
		for (uint64_t i = 0; i < tw->tw_nlin; i++)
			tw->tw_lin[i]->dln_run &= ~DLN_DIRTY;
		DCL_BUMP(dcl, DCK_TABLE_ADDED, m->m_added);
		DCL_BUMP(dcl, DCK_TABLE_DROPPED, m->m_dropped);
		DCL_BUMP(dcl, DCK_TABLE_REHOME_MOVED, m->m_moved);
	}
	/* chunks of a write that stopped sync before the next step */
	if (err != 0 && !dct_cancelled(zthr))
		(void) dct_wait(dcl, zthr, m->m_w.w_prev_txg);
	*posp = m->m_chi + 1;
	dct_bld_free_all(&m->m_w);
	dsl_clonedup_tlk_destroy(m->m_lk);
	if (m->m_out != NULL)
		kmem_free(m->m_out, m->m_ocap * sizeof (dct_out_t));
	kmem_free(m->m_rovl, MAX(nr, 1) * sizeof (boolean_t));
	kmem_free(m, sizeof (*m));
	dct_view_free(v);
	kmem_free(v, sizeof (*v));
	return (err);
}

/*
 * MERGE's work, under the right to the range records.  Returns 0
 * once the last install went in, and sets tw_merged then.  A place
 * record that does not read loses the spill, and sets *badp.
 */
static int
dct_prune_merge(dsl_clonedup_t *dcl, zthr_t *zthr, boolean_t *badp)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_tspk_t *pk = &tw->tw_sp.dsp_k[DCT_SP_PLACE];
	boolean_t last = B_FALSE;
	uint64_t pos = 0;
	dct_pm_t *pm;
	int err = 0;

	if (!dct_ranges_enter(dcl, zthr, B_TRUE))
		return (SET_ERROR(EINTR));
	pm = kmem_zalloc(sizeof (*pm), KM_SLEEP);
	pm->pm_dcl = dcl;
	mutex_enter(&dcl->dcl_lock);
	pm->pm_max_txg = dcl->dcl_phys.dclp_max_txg;
	mutex_exit(&dcl->dcl_lock);
	dct_srt_cut(dcl, &pm->pm_cutf, &pm->pm_cuta);
	if (dct_cand_resolve(dcl, zthr) != 0) {
		kmem_free(pm, sizeof (*pm));
		dct_ranges_exit(dcl);
		return (SET_ERROR(EINTR));
	}
	pm->pm_cand = zfs_btree_first(&tw->tw_cand, &pm->pm_ci);
	dct_sm_open(&pm->pm_sm, dcl, DCT_SP_PLACE, pk->spk_runs,
	    pk->spk_nruns, pm->pm_cutf, pm->pm_cuta, B_FALSE);
	dct_pm_adv(pm);
	while (err == 0 && !last)
		err = dct_pm_step(pm, zthr, &pos, &last);
	DCL_BUMP(dcl, DCK_TABLE_LOADED, pm->pm_loaded);
	*badp = pm->pm_sm.sm_err != 0;
	if (err == 0) {
		mutex_enter(&dcl->dcl_lock);
		tw->tw_merged = B_TRUE;
		mutex_exit(&dcl->dcl_lock);
	}
	zfs_dbgmsg("clonedup: %s: MERGE read %llu place records and "
	    "%llu entries, error %d, spill error %d",
	    spa_name(dcl->dcl_dp->dp_spa), (u_longlong_t)pm->pm_recs,
	    (u_longlong_t)pm->pm_loaded, err, pm->pm_sm.sm_err);
	dct_sm_close(&pm->pm_sm);
	kmem_free(pm, sizeof (*pm));
	dct_ranges_exit(dcl);
	return (err);
}

/*
 * MERGE, in the zthr, once the prune's records are on disk or in
 * memory.  A prune whose spill failed is counted in
 * table_prunes_deferred and merges nothing.  So is a spill MERGE
 * could not read, unless MERGE comes back to read it again.  A MERGE
 * that does not end leaves the prune due.  Either way MERGE frees
 * what the prune held.
 */
static void
dct_merge(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_tspill_t *sp = &tw->tw_sp;
	boolean_t lost;
	boolean_t bad = B_FALSE;
	uint64_t recs;
	int err = 0;

	if (dct_comeback(dcl, zthr))
		return;
	mutex_enter(&dcl->dcl_lock);
	lost = !sp->dsp_on || sp->dsp_err != 0;
	recs = sp->dsp_k[DCT_SP_PLACE].spk_recs;
	mutex_exit(&dcl->dcl_lock);
	if (lost) {
		DCL_BUMP(dcl, DCK_TABLE_PRUNES_DEFERRED, 1);
	} else if (!tw->tw_merged) {
		if (tw->tw_active && !dct_stop(dcl, zthr))
			err = dct_prune_merge(dcl, zthr, &bad);
		else
			err = SET_ERROR(EINTR);
	}
	if (err != 0 && dct_comeback(dcl, zthr))
		return;
	if (bad)
		DCL_BUMP(dcl, DCK_TABLE_PRUNES_DEFERRED, 1);
	zfs_dbgmsg("clonedup: %s: MERGE of %llu place records%s; the "
	    "prune %s", spa_name(dcl->dcl_dp->dp_spa),
	    (u_longlong_t)recs, lost ? ", the spill lost" : "",
	    tw->tw_merged ? "is done" : "stays due");
	dct_prune_free(dcl, zthr);
	mutex_enter(&dcl->dcl_lock);
	tw->tw_done = B_TRUE;
	mutex_exit(&dcl->dcl_lock);
}

/* Whether the run's MERGE installed every range, see dct_merge(). */
boolean_t
dsl_clonedup_table_merged(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_active(dcl) &&
	    dct_tw(dcl)->tw_merged);
}

/*
 * A receive's additions.  The pass collects them, and they go in
 * once dmu_recv_end() has taken the snapshot that holds them.
 */
void
dsl_clonedup_tapp_init(dsl_clonedup_tapp_t *ap, uint64_t max)
{
	memset(ap, 0, sizeof (*ap));
	for (int s = 0; s < DCT_NSUB; s++) {
		zfs_btree_create(&ap->tap_ents[s], dct_ent_compare,
		    NULL,
		    sizeof (dsl_clonedup_tent_t));
	}
	ap->tap_max = max;
	ap->tap_nheads = 1;
}

void
dsl_clonedup_tapp_fini(dsl_clonedup_t *dcl, dsl_clonedup_tapp_t *ap)
{
	for (int s = 0; s < DCT_NSUB; s++) {
		zfs_btree_clear(&ap->tap_ents[s]);
		zfs_btree_destroy(&ap->tap_ents[s]);
	}
	if (ap->tap_bytes != 0 && dcl != NULL)
		dsl_clonedup_table_mem(dcl, -(int64_t)ap->tap_bytes);
	ap->tap_bytes = 0;
}

/* The index of a head other than the one received into, or -1. */
int
dsl_clonedup_tapp_head(dsl_clonedup_tapp_t *ap, uint64_t head,
    uint64_t guid)
{
	for (uint_t i = 1; i < ap->tap_nheads; i++) {
		if (ap->tap_heads[i][0] == head &&
		    ap->tap_heads[i][1] == guid)
			return (i);
	}
	if (ap->tap_nheads == DCT_APP_HEADS)
		return (-1);
	ap->tap_heads[ap->tap_nheads][0] = head;
	ap->tap_heads[ap->tap_nheads][1] = guid;
	return (ap->tap_nheads++);
}

/* Note the head e names.  A tombstone names none. */
static void
dct_app_used(dsl_clonedup_tapp_t *ap, const dsl_clonedup_tent_t *e)
{
	if (!(e->dte_w[2] & DCT_W2_TOMB) &&
	    DCT_LINEAGE(e) < DCT_APP_HEADS)
		ap->tap_used |= 1ULL << DCT_LINEAGE(e);
}

/*
 * Add e to sub.  An entry already there for its key stays, but a
 * tombstone gives way to an entry.  An entry over the receive's
 * share, or over what the cap leaves, is lost and counted.
 */
void
dsl_clonedup_tapp_add(dsl_clonedup_t *dcl, dsl_clonedup_tapp_t *ap,
    int sub, const dsl_clonedup_tent_t *e)
{
	zfs_btree_index_t where;
	dsl_clonedup_tent_t *old;

	old = zfs_btree_find(&ap->tap_ents[sub], e, &where);
	if (old != NULL) {
		if ((old->dte_w[2] & DCT_W2_TOMB) &&
		    !(e->dte_w[2] & DCT_W2_TOMB)) {
			*old = *e;
			dct_app_used(ap, e);
		}
		return;
	}
	if (ap->tap_bytes + sizeof (*e) > ap->tap_max ||
	    dsl_clonedup_table_mem_left(dcl) < sizeof (*e)) {
		ap->tap_lost++;
		return;
	}
	dct_app_used(ap, e);
	zfs_btree_add_idx(&ap->tap_ents[sub], e, &where);
	ap->tap_bytes += sizeof (*e);
	dsl_clonedup_table_mem(dcl, sizeof (*e));
}

/*
 * The install of a receive's write.  The write hands it to sync
 * without waiting, after the chunks it names, so it runs after them
 * and finds their objects in the builders.  It writes the dictionary
 * records of new lineages, takes out the batches a merge joined or
 * the fold cursor passed, adds the new batches, puts the folded
 * ranges in, and moves the cursor.  A new batch takes its number and
 * records the cursor when the install runs, so an install that only
 * adds batches goes in over whatever went in since its view.  What a
 * merge or the fold read must still be there, and new lineages must
 * start at the dictionary's end, or the install changes nothing.
 */
typedef struct dct_fout {
	uint64_t	fo_lo;
	uint64_t	fo_bits;
	boolean_t	fo_had;		/* a record held the range */
	dsl_clonedup_range_t fo_old;
	boolean_t	fo_overlay[DCT_NSUB];
	dct_bld_t	*fo_bld[DCT_NSUB];
	uint64_t	fo_ents[DCT_NSUB];	/* a new base's */
	/* entries the step adds less those it drops */
	int64_t		fo_delta[DCT_NSUB];
	/* the same for re-homed entries, both sub-tables */
	int64_t		fo_rdelta;
} dct_fout_t;

/* records one receive's fold takes at most */
#define	DCT_FOLD_MAX		4

typedef struct dct_ladd {
	dsl_clonedup_tbatch_t la_b;
	dct_bld_t	*la_bld;
	boolean_t	la_new;		/* numbered when it goes in */
} dct_ladd_t;

#define	DCT_LDROP		((DCT_NSUB + 1) * DCT_LOG_SLOTS)

typedef struct dct_lins {
	dsl_clonedup_t	*li_dcl;
	uint64_t	li_epoch;
	uint64_t	li_nlin;	/* where new lineages go */
	uint64_t	li_need;	/* dictionary end it names */
	dsl_clonedup_tlin_phys_t li_lins[DCT_APP_HEADS];
	uint_t		li_nlins;
	dct_ladd_t	li_add[DCT_NSUB * (DCT_LOG_SLOTS + 1)];
	uint_t		li_nadd;
	uint64_t	li_adds[DCT_NSUB];	/* new batches */
	uint64_t	li_drop[DCT_LDROP];
	uint_t		li_ndrop;
	dsl_clonedup_range_t *li_old;	/* records replaced */
	uint64_t	li_nold;
	dsl_clonedup_range_t *li_new;
	uint64_t	li_nnew;
	uint64_t	li_rcap;
	dct_fout_t	*li_fo;		/* the fold's steps */
	uint_t		li_nfo;
	dct_bld_t	*li_base[DCT_NSUB];	/* an empty table's */
	boolean_t	li_asbase;
	boolean_t	li_fold;
	uint64_t	li_vfkey;	/* the cursor it read */
	uint64_t	li_vfepoch;
	uint64_t	li_fkey;	/* and where it moves it */
	uint64_t	li_fepoch;
	boolean_t	li_struct;	/* it drops or rewrites */
	boolean_t	li_ranges;	/* it holds dtb_ranges_busy */
	boolean_t	li_counted;	/* it is in dtb_app_pend */
	int64_t		li_delta[DCT_NSUB];
	uint64_t	*li_ret;	/* to retire */
	uint64_t	li_nret;
	uint64_t	li_retcap;
	list_t		li_blds;	/* every builder, held */
	uint64_t	li_merges;
	uint64_t	li_folds;
	uint64_t	li_rgen;	/* the view's dtb_rgen */
	uint64_t	li_seq;		/* dtb_app_seq at the hand */
	boolean_t	li_bg;		/* the zthr's merges */
	uint64_t	li_lgen;	/* the view's dtb_lgen */
	dct_lholds_t	li_lh;		/* blocks li_lins go into */
} dct_lins_t;

/* A lineage an install in flight adds, for the writes after it. */
typedef struct dct_plin {
	list_node_t	pl_node;
	uint64_t	pl_head;
	uint64_t	pl_guid;
	uint64_t	pl_lin;
	uint64_t	pl_seq;		/* li_seq of that install */
} dct_plin_t;

static void
dct_u64_push(uint64_t **ap, uint64_t *np, uint64_t *capp, uint64_t v)
{
	if (v == 0)
		return;
	if (*np == *capp) {
		uint64_t ncap = MAX(64, *capp * 2);
		uint64_t *na = kmem_alloc(ncap * sizeof (*na),
		    KM_SLEEP);

		if (*ap != NULL) {
			memcpy(na, *ap, *np * sizeof (*na));
			kmem_free(*ap, *capp * sizeof (*na));
		}
		*ap = na;
		*capp = ncap;
	}
	(*ap)[(*np)++] = v;
}

static dct_lins_t *
dct_lins_new(dsl_clonedup_t *dcl)
{
	dct_lins_t *li = kmem_zalloc(sizeof (*li), KM_SLEEP);

	li->li_dcl = dcl;
	list_create(&li->li_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	return (li);
}

static void
dct_lins_free(dct_lins_t *li)
{
	dct_bld_t *b;

	if (li->li_old != NULL) {
		kmem_free(li->li_old,
		    li->li_rcap * sizeof (*li->li_old));
		kmem_free(li->li_new,
		    li->li_rcap * sizeof (*li->li_new));
	}
	if (li->li_fo != NULL)
		kmem_free(li->li_fo,
		    DCT_FOLD_MAX * sizeof (dct_fout_t));
	if (li->li_ret != NULL)
		kmem_free(li->li_ret,
		    li->li_retcap * sizeof (uint64_t));
	while ((b = list_remove_head(&li->li_blds)) != NULL)
		dct_bld_rele(b);
	list_destroy(&li->li_blds);
	dct_lh_rele(&li->li_lh);
	kmem_free(li, sizeof (*li));
}

/*
 * An install that never goes in gives back the lineages it took, and
 * the dictionary's end the writes after it number from is the one the
 * installs still in flight leave.
 */
static void
dct_lins_unreserve(dct_lins_t *li)
{
	dsl_clonedup_tbl_t *tb = li->li_dcl->dcl_tbl;
	dct_plin_t *pl;
	dct_plin_t *next;
	uint64_t end = 0;

	mutex_enter(&tb->dtb_lock);
	for (pl = list_head(&tb->dtb_app_lins); pl != NULL;
	    pl = next) {
		next = list_next(&tb->dtb_app_lins, pl);
		if (pl->pl_seq == li->li_seq) {
			list_remove(&tb->dtb_app_lins, pl);
			kmem_free(pl, sizeof (*pl));
		} else {
			end = MAX(end, pl->pl_lin + 1);
		}
	}
	tb->dtb_app_nlin = end;
	mutex_exit(&tb->dtb_lock);
}

/* The install has run, or never will: its counts and right go. */
static void
dct_lins_release(dct_lins_t *li)
{
	dsl_clonedup_tbl_t *tb = li->li_dcl->dcl_tbl;

	if (li->li_counted) {
		mutex_enter(&tb->dtb_lock);
		ASSERT3U(tb->dtb_app_pend, >, 0);
		tb->dtb_app_pend--;
		if (li->li_struct)
			tb->dtb_app_spend--;
		for (int s = 0; s < DCT_NSUB; s++)
			tb->dtb_app_nadd[s] -= li->li_adds[s];
		/* a write may wait for room on the log */
		cv_broadcast(&tb->dtb_cv);
		mutex_exit(&tb->dtb_lock);
		li->li_counted = B_FALSE;
	}
	if (li->li_ranges) {
		dct_ranges_exit(li->li_dcl);
		li->li_ranges = B_FALSE;
	}
	/* receives merge and fold again */
	if (li->li_bg) {
		mutex_enter(&tb->dtb_lock);
		tb->dtb_merging = B_FALSE;
		cv_broadcast(&tb->dtb_cv);
		mutex_exit(&tb->dtb_lock);
		li->li_bg = B_FALSE;
	}
}

/*
 * Take the objects of the builders on blds that wrote off zobj, see
 * dct_objs_off().  When one does not come off, those of the builders
 * before it go back.
 */
static int
dct_blds_off(objset_t *mos, uint64_t zobj, list_t *blds, dmu_tx_t *tx)
{
	dct_bld_t *b;
	dct_bld_t *p;
	uint64_t o[2];
	int err = 0;

	for (b = list_head(blds); b != NULL; b = list_next(blds, b)) {
		o[0] = b->b_seg;
		o[1] = b->b_fence;
		if (b->b_seg != 0 &&
		    (err = dct_objs_off(mos, zobj, o, 2, tx)) != 0)
			break;
	}
	for (p = list_head(blds); err != 0 && p != b;
	    p = list_next(blds, p)) {
		o[0] = p->b_seg;
		o[1] = p->b_fence;
		if (p->b_seg != 0)
			dct_objs_put(mos, zobj, o, 2, tx);
	}
	return (err);
}

/* The level builder b wrote, or B_FALSE if its chunks did not. */
static boolean_t
dct_lins_level(const dct_bld_t *b, dsl_clonedup_tlevel_t *lv)
{
	memset(lv, 0, sizeof (*lv));
	if (b == NULL || b->b_count == 0)
		return (B_TRUE);
	if (b->b_seg == 0)
		return (B_FALSE);
	lv->dtv_seg = b->b_seg;
	lv->dtv_fence = b->b_fence;
	lv->dtv_count = b->b_count;
	lv->dtv_policy = b->b_policy;
	return (B_TRUE);
}

/*
 * Whether record r waits for the zthr to rewrite its base: the
 * overlay of a sub-table has passed 1/8 of its base.  A receive's
 * fold leaves such a record alone, so its overlay grows no more.
 */
static boolean_t
dct_rw_due(const dsl_clonedup_range_t *r)
{
	for (int s = 0; r != NULL && s < DCT_NSUB; s++) {
		uint64_t o = r->dcr_lv[s][DCT_OVERLAY].dtv_count;

		if (o > 0 && o * 8 > r->dcr_lv[s][DCT_BASE].dtv_count)
			return (B_TRUE);
	}
	return (B_FALSE);
}

/* Ask the zthr to look for a base to rewrite. */
static void
dct_rw_want(dsl_clonedup_t *dcl)
{
	atomic_store_32(&dcl->dcl_tbl->dtb_rewrite, 1);
	dsl_clonedup_apply_wakeup(dcl->dcl_dp->dp_spa);
}

/* Ask the zthr to merge a log past DCT_LOG_SOFT batches. */
static void
dct_merge_want(dsl_clonedup_t *dcl)
{
	atomic_store_32(&dcl->dcl_tbl->dtb_merge, 1);
	dsl_clonedup_apply_wakeup(dcl->dcl_dp->dp_spa);
}

/* The record fold step fo makes, from what its chunks wrote. */
static boolean_t
dct_fold_record(dct_lins_t *li, const dct_fout_t *fo)
{
	dsl_clonedup_range_t *nr = &li->li_new[li->li_nnew];
	boolean_t any = B_FALSE;
	int64_t rh;

	if (fo->fo_had) {
		*nr = fo->fo_old;
	} else {
		memset(nr, 0, sizeof (*nr));
		nr->dcr_lo = fo->fo_lo;
		nr->dcr_bits = fo->fo_bits;
	}
	for (int s = 0; s < DCT_NSUB; s++) {
		dct_bld_t *b = fo->fo_bld[s];
		uint64_t was = nr->dcr_entries[s];
		dsl_clonedup_tlevel_t nv;
		int l = fo->fo_overlay[s] ? DCT_OVERLAY : DCT_BASE;

		if (b != NULL) {
			if (!dct_lins_level(b, &nv))
				return (B_FALSE);
			for (int k = l; k < DCT_NLEVEL; k++) {
				dsl_clonedup_tlevel_t *lv =
				    &nr->dcr_lv[s][k];

				dct_u64_push(&li->li_ret,
				    &li->li_nret,
				    &li->li_retcap, lv->dtv_seg);
				dct_u64_push(&li->li_ret,
				    &li->li_nret,
				    &li->li_retcap, lv->dtv_fence);
				memset(lv, 0, sizeof (*lv));
			}
			nr->dcr_lv[s][l] = nv;
			if (fo->fo_overlay[s]) {
				int64_t n = (int64_t)was +
				    fo->fo_delta[s];

				nr->dcr_entries[s] = n > 0 ?
				    (uint64_t)n : 0;
			} else {
				nr->dcr_entries[s] = fo->fo_ents[s];
			}
			li->li_delta[s] +=
			    (int64_t)nr->dcr_entries[s];
			li->li_delta[s] -= (int64_t)was;
		}
		if (nr->dcr_lv[s][DCT_BASE].dtv_seg != 0 ||
		    nr->dcr_lv[s][DCT_OVERLAY].dtv_seg != 0)
			any = B_TRUE;
	}
	rh = (int64_t)nr->dcr_rehome + fo->fo_rdelta;
	nr->dcr_rehome = rh > 0 ? (uint64_t)rh : 0;
	if (any)
		li->li_nnew++;
	li->li_folds++;
	return (B_TRUE);
}

/* Fill in what the chunks wrote, in syncing context. */
static boolean_t
dct_lins_resolve(dct_lins_t *li)
{
	for (uint_t i = 0; i < li->li_nadd; i++) {
		dct_ladd_t *la = &li->li_add[i];
		dsl_clonedup_tlevel_t lv;

		if (!dct_lins_level(la->la_bld, &lv) ||
		    lv.dtv_seg == 0)
			return (B_FALSE);
		la->la_b.dtg_seg = lv.dtv_seg;
		la->la_b.dtg_fence = lv.dtv_fence;
		la->la_b.dtg_count = lv.dtv_count;
	}
	if (li->li_asbase) {
		dsl_clonedup_range_t *nr = &li->li_new[0];
		uint64_t n = 0;

		memset(nr, 0, sizeof (*nr));
		for (int s = 0; s < DCT_NSUB; s++) {
			dsl_clonedup_tlevel_t *lv =
			    &nr->dcr_lv[s][DCT_BASE];

			if (!dct_lins_level(li->li_base[s], lv))
				return (B_FALSE);
			nr->dcr_entries[s] = lv->dtv_count;
			li->li_delta[s] += lv->dtv_count;
			n += lv->dtv_count;
		}
		li->li_nnew = n > 0 ? 1 : 0;
	}
	for (uint_t i = 0; i < li->li_nfo; i++) {
		if (!dct_fold_record(li, &li->li_fo[i]))
			return (B_FALSE);
	}
	return (B_TRUE);
}

/*
 * Whether the log, once the install has dropped and added its
 * batches and moved the cursor to (fkey, fepoch), still holds no more
 * than a reader takes of each sub-table: 0 when it does, EAGAIN when
 * it does not.  Batches the cursor has passed all of are not a
 * reader's.  A record that does not read returns its error.
 */
static int
dct_lins_room(const dct_lins_t *li, objset_t *mos, uint64_t lobj,
    uint64_t fkey, uint64_t fepoch)
{
	dsl_clonedup_tbatch_t b;
	uint64_t cnt[DCT_NSUB] = { 0, 0 };
	zap_cursor_t zc;
	zap_attribute_t *za;
	uint_t i;
	int err;

	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, mos, lobj);
	    (err = zap_cursor_retrieve(&zc, za)) == 0;
	    zap_cursor_advance(&zc)) {
		if (za->za_num_integers != DCT_BATCH_WORDS)
			continue;
		err = zap_lookup(mos, lobj, za->za_name,
		    sizeof (uint64_t), DCT_BATCH_WORDS, &b);
		if (err != 0) {
			if (err == ENOENT)
				err = SET_ERROR(EINVAL);
			break;
		}
		if (!dct_batch_valid(&b) ||
		    dct_batch_gone(&b, fkey, fepoch))
			continue;
		for (i = 0; i < li->li_ndrop; i++) {
			if (li->li_drop[i] == b.dtg_seq)
				break;
		}
		if (i == li->li_ndrop)
			cnt[b.dtg_sub]++;
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
	if (err != ENOENT)
		return (err);
	for (i = 0; i < li->li_nadd; i++)
		cnt[li->li_add[i].la_b.dtg_sub]++;
	if (cnt[DCT_SHARED] > DCT_LOG_SLOTS ||
	    cnt[DCT_UNSHARED] > DCT_LOG_SLOTS)
		return (SET_ERROR(EAGAIN));
	return (0);
}

/*
 * Whether the install goes in: 0 when it does, EAGAIN when the table
 * changed since the view.  A key or a record that does not read
 * returns its error.
 */
static int
dct_lins_check(dct_lins_t *li, objset_t *mos, uint64_t root)
{
	dsl_clonedup_t *dcl = li->li_dcl;
	uint64_t rec[DCT_RANGE_WORDS];
	uint64_t f[2] = { 0, 0 };
	uint64_t lobj;
	uint64_t robj;
	uint64_t nlin;
	uint64_t discard;
	char name[24];
	int err = 0;

	lobj = dct_get(mos, root, DCT_ROOT_LOG, &err);
	robj = dct_get(mos, root, DCT_ROOT_RANGES, &err);
	nlin = dct_get(mos, root, DCT_ROOT_LINEAGES, &err);
	discard = dct_get(mos, root, DCT_ROOT_DISCARD, &err);
	if (err != 0)
		return (err);
	if (!dct_epoch_ok(dcl->dcl_tbl, li->li_epoch) ||
	    discard != 0 || lobj == 0)
		return (SET_ERROR(EAGAIN));
	/* a run owns the dictionary's end while it is active */
	if (li->li_nlins > 0 && (dct_tw(dcl)->tw_active ||
	    nlin != li->li_nlin))
		return (SET_ERROR(EAGAIN));
	/* lineages an install before this one added */
	if (nlin < li->li_need)
		return (SET_ERROR(EAGAIN));
	/*
	 * New records go in only over the records the view read.  A
	 * record with no old one to compare, such as a fold over keys
	 * no record held, rests on this alone.
	 */
	if (li->li_nold > 0 || li->li_nnew > 0) {
		boolean_t same;

		mutex_enter(&dcl->dcl_tbl->dtb_lock);
		same = dcl->dcl_tbl->dtb_rgen == li->li_rgen;
		mutex_exit(&dcl->dcl_tbl->dtb_lock);
		if (!same)
			return (SET_ERROR(EAGAIN));
	}
	/* merges and the fold read the log as the cursor stood */
	err = zap_lookup(mos, root, DCT_ROOT_FOLD, sizeof (uint64_t),
	    2, f);
	if (err != 0 && err != ENOENT)
		return (err);
	if (li->li_struct && !li->li_bg && (f[0] != li->li_vfkey ||
	    f[1] != li->li_vfepoch))
		return (SET_ERROR(EAGAIN));
	/* the zthr's, as the log was with no batch gone since */
	if (li->li_bg) {
		boolean_t same;

		mutex_enter(&dcl->dcl_tbl->dtb_lock);
		same = dcl->dcl_tbl->dtb_lgen == li->li_lgen;
		mutex_exit(&dcl->dcl_tbl->dtb_lock);
		if (!same)
			return (SET_ERROR(EAGAIN));
	}
	for (uint_t i = 0; i < li->li_ndrop; i++) {
		dct_batch_name(li->li_drop[i], name, sizeof (name));
		err = zap_contains(mos, lobj, name);
		if (err == ENOENT)
			return (SET_ERROR(EAGAIN));
		if (err != 0)
			return (err);
	}
	for (uint64_t i = 0; i < li->li_nold; i++) {
		dct_range_name(li->li_old[i].dcr_lo, name,
		    sizeof (name));
		if (robj == 0)
			return (SET_ERROR(EAGAIN));
		err = zap_lookup(mos, robj, name, sizeof (uint64_t),
		    DCT_RANGE_WORDS, rec);
		if (err != 0 && err != ENOENT)
			return (err);
		if (err != 0 ||
		    memcmp(rec, &li->li_old[i], sizeof (rec)) != 0)
			return (SET_ERROR(EAGAIN));
	}
	if (li->li_fold) {
		f[0] = li->li_fkey;
		f[1] = li->li_fepoch;
	}
	return (dct_lins_room(li, mos, lobj, f[0], f[1]));
}

static void
dct_lins_sync(void *arg, dmu_tx_t *tx)
{
	dct_lins_t *li = arg;
	dsl_clonedup_t *dcl = li->li_dcl;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	hrtime_t start = gethrtime();
	uint64_t ent[DCT_NSUB];
	uint64_t f[2] = { 0, 0 };
	uint64_t root;
	uint64_t lobj = 0;
	uint64_t robj = 0;
	uint64_t rpend = 0;
	uint64_t dict = 0;
	uint64_t gen = 0;
	uint64_t seq = 0;
	uint64_t freeing = 0;
	char name[24];
	int err = 0;
	int ferr;

	if (dct_root_v(dcl, mos, &root) != 0 || !dct_lins_resolve(li))
		err = SET_ERROR(EAGAIN);
	else
		err = dct_lins_check(li, mos, root);
	if (err == 0) {
		lobj = dct_get(mos, root, DCT_ROOT_LOG, &err);
		robj = dct_get(mos, root, DCT_ROOT_RANGES, &err);
		rpend = dct_get(mos, root, li->li_bg ?
		    DCT_ROOT_WPENDING : DCT_ROOT_RPENDING, &err);
		dict = dct_get(mos, root, DCT_ROOT_DICT, &err);
		seq = dct_get(mos, root, DCT_ROOT_LOGSEQ, &err);
		gen = dct_get(mos, root, DCT_ROOT_GEN, &err);
		freeing = dct_get(mos, root, DCT_ROOT_FREEING, &err);
		dct_entries_get(mos, root, ent, &err);
		/*
		 * A new batch records the cursor as this install
		 * leaves it.  A merged one records the cursor its
		 * merge read, which this install leaves as it was
		 * unless it is the zthr's.
		 */
		if (li->li_fold) {
			f[0] = li->li_fkey;
			f[1] = li->li_fepoch;
		} else {
			ferr = zap_lookup(mos, root, DCT_ROOT_FOLD,
			    sizeof (uint64_t), 2, f);
			if (ferr != 0 && ferr != ENOENT && err == 0)
				err = ferr;
		}
	}
	/* what it replaces and its new objects come off first */
	if (err == 0 && li->li_nold > 0) {
		err = dct_ranges_off(mos, robj, li->li_old,
		    li->li_nold, tx);
	}
	if (err == 0) {
		err = dct_blds_off(mos, rpend, &li->li_blds, tx);
		if (err != 0) {
			dct_ranges_put(mos, robj, li->li_old,
			    li->li_nold, tx);
		}
	}
	if (err != 0) {
		const char *what = li->li_bg ? "a merge of the log" :
		    "a receive's table write";

		if (li->li_bg) {
			/* as a failed merge, see the zthr's merge */
			mutex_enter(&tb->dtb_lock);
			tb->dtb_merge_fail++;
			mutex_exit(&tb->dtb_lock);
		} else {
			DCL_BUMP(dcl, DCK_TABLE_APPEND_LOST, 1);
			dct_lins_unreserve(li);
		}
		if (err != EAGAIN) {
			zfs_dbgmsg("clonedup: %s: %s cannot read the "
			    "table, error %d, and was dropped",
			    spa_name(dp->dp_spa), what, err);
		} else if (li->li_bg) {
			zfs_dbgmsg("clonedup: %s: a merge of the log "
			    "found the log changed, and was dropped",
			    spa_name(dp->dp_spa));
		} else {
			zfs_dbgmsg("clonedup: %s: a receive's table "
			    "write lost a race and was dropped",
			    spa_name(dp->dp_spa));
		}
		dct_lins_release(li);
		dct_lins_free(li);
		return;
	}
	for (uint_t i = 0; dict != 0 && i < li->li_nlins; i++) {
		dmu_write(mos, dict, (li->li_nlin + i) *
		    sizeof (dsl_clonedup_tlin_phys_t),
		    sizeof (dsl_clonedup_tlin_phys_t),
		    &li->li_lins[i], tx,
		    0);
	}
	if (li->li_nlins > 0)
		dct_set(mos, root, DCT_ROOT_LINEAGES, li->li_nlin +
		    li->li_nlins, tx);
	for (uint_t i = 0; i < li->li_ndrop; i++) {
		dct_batch_name(li->li_drop[i], name, sizeof (name));
		VERIFY0(zap_remove(mos, lobj, name, tx));
	}
	if (li->li_ndrop > 0) {
		/* a write that waits for a place looks again */
		mutex_enter(&tb->dtb_lock);
		tb->dtb_lgen++;
		cv_broadcast(&tb->dtb_cv);
		mutex_exit(&tb->dtb_lock);
	}
	for (uint_t i = 0; i < li->li_nadd; i++) {
		dsl_clonedup_tbatch_t *nb = &li->li_add[i].la_b;

		if (li->li_add[i].la_new) {
			nb->dtg_seq = seq++;
			nb->dtg_key = f[0];
			nb->dtg_epoch = f[1];
		}
		dct_batch_name(nb->dtg_seq, name, sizeof (name));
		VERIFY0(zap_update(mos, lobj, name, sizeof (uint64_t),
		    DCT_BATCH_WORDS, nb, tx));
	}
	if (robj == 0 && li->li_nnew > 0) {
		robj = zap_create(mos, DMU_OTN_ZAP_METADATA,
		    DMU_OT_NONE,
		    0, tx);
		dct_set(mos, root, DCT_ROOT_RANGES, robj, tx);
	}
	for (uint64_t i = 0; i < li->li_nnew; i++) {
		dct_range_name(li->li_new[i].dcr_lo, name,
		    sizeof (name));
		VERIFY0(zap_update(mos, robj, name, sizeof (uint64_t),
		    DCT_RANGE_WORDS, &li->li_new[i], tx));
	}
	if (li->li_nold > 0 || li->li_nnew > 0)
		dct_rgen_bump(tb);
	/* an overlay past 1/8 of its base is the zthr's to rewrite */
	for (uint64_t i = 0; i < li->li_nnew; i++) {
		if (dct_rw_due(&li->li_new[i])) {
			dct_rw_want(dcl);
			break;
		}
	}
	if (li->li_fold) {
		VERIFY0(zap_update(mos, root, DCT_ROOT_FOLD,
		    sizeof (uint64_t), 2, f, tx));
	}
	dct_set(mos, root, DCT_ROOT_LOGSEQ, seq, tx);
	gen = dct_gen_bump(tb, mos, root, gen, tx);
	for (uint64_t i = 0; i < li->li_nret; i++)
		dct_retire(mos, freeing, li->li_ret[i], gen, tx);
	if (li->li_nret > 0) {
		mutex_enter(&tb->dtb_lock);
		tb->dtb_freeing = B_TRUE;
		mutex_exit(&tb->dtb_lock);
	}
	for (int s = 0; s < DCT_NSUB; s++) {
		if (li->li_delta[s] < 0 &&
		    (uint64_t)-li->li_delta[s] > ent[s])
			ent[s] = 0;
		else
			ent[s] += li->li_delta[s];
	}
	dct_entries_set(mos, root, ent, tx);
	if (li->li_bg) {
		DCL_BUMP(dcl, DCK_TABLE_BG_MERGES, li->li_merges);
		zfs_dbgmsg("clonedup: %s: the zthr merged %llu pairs "
		    "of log batches", spa_name(dp->dp_spa),
		    (u_longlong_t)li->li_merges);
	} else {
		DCL_BUMP(dcl, DCK_TABLE_APPENDS, 1);
		DCL_BUMP(dcl, DCK_TABLE_MERGES, li->li_merges);
		DCL_BUMP(dcl, DCK_TABLE_FOLDS, li->li_folds);
	}
	dct_sync_time(dcl, start);
	dct_lins_release(li);
	dct_lins_free(li);
}

/*
 * Before a receive writes: the table is made if the pool has none,
 * and what an earlier receive's write left on recv_pending goes.
 * Every write handed its install to sync before this prep, so each
 * of those installs ran before it and took its objects off.  A table
 * of an earlier version is discarded, and one of a later version is
 * left alone.
 */
typedef struct dct_prep {
	dsl_clonedup_t	*pr_dcl;
	uint64_t	pr_epoch;
} dct_prep_t;

static void
dct_prep_sync(void *arg, dmu_tx_t *tx)
{
	dct_prep_t *pr = arg;
	dsl_clonedup_t *dcl = pr->pr_dcl;
	dsl_pool_t *dp = dcl->dcl_dp;
	spa_t *spa = dp->dp_spa;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t root = 0;
	uint64_t discard;
	uint64_t lobj;
	uint64_t obj;
	int err;

	if (!dct_epoch_ok(dcl->dcl_tbl, pr->pr_epoch) ||
	    spa->spa_clonedup_table == ZPOOL_CLONEDUP_TABLE_OFF ||
	    !spa_feature_is_enabled(spa, SPA_FEATURE_CLONEDUP))
		goto out;
	err = dct_root_v(dcl, mos, &root);
	if (err == EINVAL)
		(void) dct_root_old(dp, root, tx);
	else if (err == ENOENT)
		root = dct_root_create(dp, tx);
	if (err != 0 && err != ENOENT)
		goto out;
	/* a key that does not read makes nothing over its object */
	err = 0;
	discard = dct_get(mos, root, DCT_ROOT_DISCARD, &err);
	lobj = dct_get(mos, root, DCT_ROOT_LOG, &err);
	obj = dct_get(mos, root, DCT_ROOT_RPENDING, &err);
	if (err != 0 || discard != 0)
		goto out;
	if (lobj == 0) {
		lobj = zap_create(mos, DMU_OTN_ZAP_METADATA,
		    DMU_OT_NONE,
		    0, tx);
		dct_set(mos, root, DCT_ROOT_LOG, lobj, tx);
	}
	if (obj == 0) {
		obj = zap_create(mos, DMU_OTN_ZAP_METADATA,
		    DMU_OT_NONE,
		    0, tx);
		dct_set(mos, root, DCT_ROOT_RPENDING, obj, tx);
	} else {
		dct_retire_all(dp, root, obj, 0, tx);
	}
out:
	kmem_free(pr, sizeof (*pr));
}

typedef struct dct_app {
	dsl_clonedup_t	*a_dcl;
	dsl_clonedup_tview_t *a_v;
	dsl_clonedup_trs_t a_rs;
	dct_writer_t	a_w;
	uint64_t	a_policy;
	dct_lins_t	*a_li;
	boolean_t	a_all;		/* scope all, as it is now */
	boolean_t	a_ranges;	/* holds dtb_ranges_busy */
	/*
	 * What the installs in flight leave the write: it folds only
	 * when there are none, and merges only when none drops a
	 * batch.  Their new batches count against the log's room.
	 */
	boolean_t	a_fold;
	boolean_t	a_merge;
	uint64_t	a_pend;
	uint64_t	a_mfail;	/* and dtb_merge_fail */
	uint64_t	a_padd[DCT_NSUB];
	uint64_t	a_pnlin;	/* their dictionary end */
	uint64_t	a_budget;	/* for merges and the fold */
	uint64_t	a_fkey;		/* the cursor as it stands */
	uint64_t	a_fepoch;
	/*
	 * Each sub-table's log as it will be, oldest first.  A batch
	 * this write made has its builder beside it.
	 */
	dsl_clonedup_tbatch_t a_log[DCT_NSUB][DCT_LOG_SLOTS + 1];
	dct_bld_t	*a_lbld[DCT_NSUB][DCT_LOG_SLOTS + 1];
	uint_t		a_nlog[DCT_NSUB];
	uint64_t	a_lin[DCT_APP_HEADS];
	uint8_t		*a_dead;	/* by lineage */
	uint64_t	a_ndead;
	uint64_t	*a_cut;		/* dct_ocut() by lineage */
	uint64_t	a_ncut;
	uint64_t	a_cbase;	/* and for one it lacks */
	dsl_clonedup_tlk_t *a_lk;	/* a fold's base lookups */
	boolean_t	a_want;		/* past DCT_LOG_SOFT */
} dct_app_t;

/*
 * The lineages of the heads ap names, new ones numbered after the
 * dictionary's end and the lineages installs in flight add.  Head 0
 * is the dataset received into.
 */
static int
dct_app_lineages(dct_app_t *a, dsl_clonedup_tapp_t *ap)
{
	dsl_clonedup_tbl_t *tb = a->a_dcl->dcl_tbl;
	dsl_clonedup_tview_t *v = a->a_v;
	dct_lins_t *li = a->a_li;

	li->li_nlin = MAX(v->v_nlin, a->a_pnlin);
	for (uint_t i = 0; i < ap->tap_nheads; i++) {
		uint64_t head = ap->tap_heads[i][0];
		uint64_t guid = ap->tap_heads[i][1];
		uint64_t lin = UINT64_MAX;
		dct_plin_t *pl;
		uint_t j;
		int err;

		a->a_lin[i] = UINT64_MAX;
		/* a head no entry names needs no lineage */
		if (head == 0 || !(ap->tap_used & (1ULL << i)))
			continue;
		err = dsl_clonedup_tview_find_lineage(v, head, guid,
		    &lin);
		if (err == 0) {
			a->a_lin[i] = lin;
			continue;
		}
		if (err != ENOENT)
			return (err);
		mutex_enter(&tb->dtb_lock);
		for (pl = list_head(&tb->dtb_app_lins); pl != NULL;
		    pl = list_next(&tb->dtb_app_lins, pl)) {
			if (pl->pl_head == head &&
			    pl->pl_guid == guid) {
				lin = pl->pl_lin;
				break;
			}
		}
		mutex_exit(&tb->dtb_lock);
		if (pl != NULL) {
			a->a_lin[i] = lin;
			li->li_need = MAX(li->li_need, lin + 1);
			continue;
		}
		for (j = 0; j < li->li_nlins; j++) {
			if (li->li_lins[j].dlp_head == head &&
			    li->li_lins[j].dlp_guid == guid)
				break;
		}
		if (j == li->li_nlins) {
			if (li->li_nlin + j > DCT_LINEAGE_MAX)
				continue;
			li->li_lins[j].dlp_head = head;
			li->li_lins[j].dlp_guid = guid;
			li->li_nlins++;
		}
		a->a_lin[i] = li->li_nlin + j;
	}
	return (0);
}

/* e with its head index turned into a lineage, or B_FALSE. */
static boolean_t
dct_app_entry(const dct_app_t *a, const dsl_clonedup_tent_t *in,
    dsl_clonedup_tent_t *out)
{
	uint64_t h = DCT_LINEAGE(in);

	*out = *in;
	if (in->dte_w[2] & DCT_W2_TOMB) {
		out->dte_w[1] &= ~DCT_OBJ_MAX;
		out->dte_w[2] = DCT_W2_TOMB;
		out->dte_w[3] = 0;
		return (B_TRUE);
	}
	if (h >= DCT_APP_HEADS || a->a_lin[h] > DCT_LINEAGE_MAX)
		return (B_FALSE);
	out->dte_w[3] = DCT_LBIRTH(in) |
	    (a->a_lin[h] << DCT_LBIRTH_BITS);
	return (B_TRUE);
}

/*
 * Which lineages of v a fold or a rewrite drops: those the
 * dictionary marks dead, and those whose head is gone, checked
 * DCT_HOLD_BATCH under one config lock hold.  *deadp is NULL for
 * none.  A record that does not read fails the map, as it says
 * nothing about its lineage.  So does a record below the count that
 * is not there, and a head whose hold fails for a read.  A head
 * whose object number names an object that is not a dataset is
 * gone.
 */
static int
dct_dead_map(dsl_pool_t *dp, dsl_clonedup_tview_t *v,
    uint8_t **deadp, uint64_t *np)
{
	dsl_clonedup_tlin_phys_t ph;
	uint64_t n = v->v_nlin;
	uint8_t *dead;
	int err = 0;

	*deadp = NULL;
	*np = 0;
	if (n == 0)
		return (0);
	dead = vmem_zalloc(n, KM_SLEEP);
	for (uint64_t i = 0; i < n && err == 0; i += DCT_HOLD_BATCH) {
		uint64_t end = MIN(n, i + DCT_HOLD_BATCH);

		dsl_pool_config_enter(dp, FTAG);
		for (uint64_t j = i; j < end && err == 0; j++) {
			dsl_dataset_t *ds;

			dead[j] = B_TRUE;
			err = dsl_clonedup_tview_lineage(v, j, &ph);
			if (err == ENOENT)
				err = SET_ERROR(EINVAL);
			if (err != 0 || (ph.dlp_flags & DLP_F_DEAD) ||
			    ph.dlp_head == 0)
				continue;
			err = dsl_dataset_hold_obj(dp, ph.dlp_head,
			    FTAG, &ds);
			if (err == 0) {
				dead[j] = ds->ds_is_snapshot ||
				    dsl_dataset_phys(ds)->ds_guid !=
				    ph.dlp_guid;
				dsl_dataset_rele(ds, FTAG);
			} else if (!dct_read_failed(err)) {
				err = 0;
			}
		}
		dsl_pool_config_exit(dp, FTAG);
	}
	if (err != 0) {
		vmem_free(dead, n);
		return (err);
	}
	*deadp = dead;
	*np = n;
	return (0);
}

static int
dct_app_dead(dct_app_t *a)
{
	if (a->a_dead != NULL)
		return (0);
	return (dct_dead_map(a->a_dcl->dcl_dp, a->a_v, &a->a_dead,
	    &a->a_ndead));
}

static boolean_t
dct_app_isdead(const dct_app_t *a, const dsl_clonedup_tent_t *e)
{
	uint64_t lin = DCT_LINEAGE(e);

	if (e->dte_w[2] & DCT_W2_TOMB)
		return (B_FALSE);
	/* a lineage this write adds is alive */
	return (lin < a->a_ndead && a->a_dead[lin]);
}

/*
 * The cut outside a run of each lineage of the write's view.  A key
 * or a record that does not read fails it, and so does a record below
 * the count that is not there.
 */
static int
dct_app_cuts(dct_app_t *a)
{
	dsl_clonedup_tview_t *v = a->a_v;
	dsl_clonedup_tlin_phys_t ph;
	uint64_t n = v->v_nlin;
	int err;

	if (a->a_cut != NULL || a->a_ncut != 0)
		return (0);
	err = dct_ocut_base(a->a_dcl, v->v_root, &a->a_cbase);
	if (err != 0 || n == 0)
		return (err);
	a->a_cut = vmem_alloc(n * sizeof (uint64_t), KM_SLEEP);
	for (uint64_t i = 0; i < n; i++) {
		err = dsl_clonedup_tview_lineage(v, i, &ph);
		if (err == ENOENT)
			err = SET_ERROR(EINVAL);
		if (err != 0) {
			vmem_free(a->a_cut, n * sizeof (uint64_t));
			a->a_cut = NULL;
			return (err);
		}
		a->a_cut[i] = dct_ocut(a->a_cbase, &ph);
	}
	a->a_ncut = n;
	return (0);
}

static uint64_t
dct_app_cut(void *arg, uint64_t lin)
{
	const dct_app_t *a = arg;

	return (lin < a->a_ncut ? a->a_cut[lin] : a->a_cbase);
}

/*
 * Whether e is live: no tombstone, no re-home bit, and a lineage
 * that is not dead.
 */
static boolean_t
dct_app_live(const dct_app_t *a, const dsl_clonedup_tent_t *e)
{
	return (!(e->dte_w[2] & (DCT_W2_TOMB | DCT_W2_REHOME)) &&
	    !dct_app_isdead(a, e));
}

static void
dct_app_maps_free(dct_app_t *a)
{
	if (a->a_dead != NULL)
		vmem_free(a->a_dead, a->a_ndead);
	if (a->a_cut != NULL)
		vmem_free(a->a_cut, a->a_ncut * sizeof (uint64_t));
	a->a_dead = NULL;
	a->a_ndead = 0;
	a->a_cut = NULL;
	a->a_ncut = 0;
	a->a_cbase = 0;
	dsl_clonedup_tlk_destroy(a->a_lk);
	a->a_lk = NULL;
}

/*
 * Batch i of sub, one on disk, leaves the log: its record comes off
 * the log ZAP and its objects retire.  B_FALSE when the install has
 * no room for one more.
 */
static boolean_t
dct_app_unlog(dct_app_t *a, int s, uint_t i)
{
	dct_lins_t *li = a->a_li;
	const dsl_clonedup_tbatch_t *b = &a->a_log[s][i];

	ASSERT3P(a->a_lbld[s][i], ==, NULL);
	if (li->li_ndrop == DCT_LDROP)
		return (B_FALSE);
	li->li_drop[li->li_ndrop++] = b->dtg_seq;
	dct_u64_push(&li->li_ret, &li->li_nret, &li->li_retcap,
	    b->dtg_seg);
	dct_u64_push(&li->li_ret, &li->li_nret, &li->li_retcap,
	    b->dtg_fence);
	li->li_struct = B_TRUE;
	for (uint_t j = i; j + 1 < a->a_nlog[s]; j++) {
		a->a_log[s][j] = a->a_log[s][j + 1];
		a->a_lbld[s][j] = a->a_lbld[s][j + 1];
	}
	a->a_nlog[s]--;
	return (B_TRUE);
}

/*
 * Join batches i and i + 1 of sub, on disk and next to each other in
 * age.  The newer one's entry for a key wins, unless it is in the
 * window of the next default run and the newest entry at or before
 * the cut, kv_old, is live.  Entries the cursor has folded go.  The
 * result records the cursor it was read with, so it reads as the
 * pair did however the cursor moves after.  It takes the newer one's
 * number, so its place in the age order stays.  It stops with EIO at
 * the first block it passes, and the pair stays.
 */
static int
dct_app_merge(dct_app_t *a, int s, uint_t i)
{
	dct_lins_t *li = a->a_li;
	dsl_clonedup_tbatch_t pair[2];
	dct_ladd_t *la;
	dct_bld_t *b;
	dct_cur_t cu;
	dct_kv_t kv;
	uint64_t n = 0;
	int err;

	pair[0] = a->a_log[s][i];
	pair[1] = a->a_log[s][i + 1];
	if ((err = dct_app_dead(a)) != 0 ||
	    (err = dct_app_cuts(a)) != 0) {
		if (a->a_w.w_err == 0)
			a->a_w.w_err = err;
		return (err);
	}
	b = dct_bld_new(&a->a_w, a->a_policy);
	dct_cur_init(&cu, a->a_dcl, &a->a_rs, s, NULL, 0, B_FALSE);
	cu.cu_cutf = dct_app_cut;
	cu.cu_cuta = a;
	dct_cur_log(&cu, pair, 2, a->a_fkey, a->a_fepoch, 0,
	    UINT64_MAX);
	while (a->a_w.w_err == 0 && dct_cur_next(&cu, &kv)) {
		/* it stops at the first block it passes */
		if (dct_rs_bad(&a->a_rs)) {
			a->a_w.w_err = SET_ERROR(EIO);
			break;
		}
		if ((++n & 1023) == 0 && dct_wstop(&a->a_w)) {
			a->a_w.w_err = SET_ERROR(EINTR);
			break;
		}
		if (!kv.kv_log_ok)
			continue;
		if (kv.kv_old_ok && dct_late(dct_app_cut, a,
		    &kv.kv_log) && dct_app_live(a, &kv.kv_old))
			dct_bld_put(&a->a_w, b, &kv.kv_old);
		else
			dct_bld_put(&a->a_w, b, &kv.kv_log);
	}
	dct_cur_fini(&cu);
	/* the pair stays rather than lose a block's entries */
	if (a->a_w.w_err == 0 && dct_rs_bad(&a->a_rs))
		a->a_w.w_err = SET_ERROR(EIO);
	dct_bld_finish(&a->a_w, b);
	if (a->a_w.w_err != 0)
		return (a->a_w.w_err);
	VERIFY(dct_app_unlog(a, s, i + 1));
	VERIFY(dct_app_unlog(a, s, i));
	a->a_budget -= MIN(a->a_budget,
	    dct_bld_bytes(pair[0].dtg_count + pair[1].dtg_count));
	li->li_merges++;
	if (b->b_count == 0)
		return (0);
	for (uint_t j = a->a_nlog[s]; j > i; j--) {
		a->a_log[s][j] = a->a_log[s][j - 1];
		a->a_lbld[s][j] = a->a_lbld[s][j - 1];
	}
	a->a_log[s][i] = pair[1];
	a->a_log[s][i].dtg_count = b->b_count;
	a->a_log[s][i].dtg_key = a->a_fkey;
	a->a_log[s][i].dtg_epoch = a->a_fepoch;
	a->a_lbld[s][i] = b;
	a->a_nlog[s]++;
	la = &li->li_add[li->li_nadd++];
	memset(la, 0, sizeof (*la));
	la->la_b = a->a_log[s][i];
	la->la_b.dtg_policy = a->a_policy;
	la->la_bld = b;
	return (0);
}

/*
 * The adjacent pair of sub's batches on disk with the fewest entries
 * that the budget takes, or whatever its size with force, as the
 * zthr merges, or -1.
 */
static int
dct_app_pair(const dct_app_t *a, int s, boolean_t force)
{
	const dsl_clonedup_tbatch_t *l = a->a_log[s];
	uint64_t least = UINT64_MAX;
	int best = -1;

	for (uint_t i = 0; i + 1 < a->a_nlog[s]; i++) {
		uint64_t t = l[i].dtg_count + l[i + 1].dtg_count;

		if (a->a_lbld[s][i] != NULL ||
		    a->a_lbld[s][i + 1] != NULL || (!force &&
		    dct_bld_bytes(t) > a->a_budget))
			continue;
		if (t < least) {
			least = t;
			best = i;
		}
	}
	return (best);
}

/*
 * Merge the smallest adjacent pairs that the budget takes while the
 * log, with the batches of installs in flight and the new one, would
 * hold more than DCT_LOG_MAX.  A receive merges nothing past its
 * budget.  The zthr merges a log that holds more than DCT_LOG_SOFT,
 * see dsl_clonedup_table_log_merge(), and a write waits for it only
 * when the log has no place left, see dct_app_full().
 */
static int
dct_app_merges(dct_app_t *a, const boolean_t *add)
{
	dct_lins_t *li = a->a_li;

	for (int s = 0; s < DCT_NSUB; s++) {
		uint64_t more = a->a_padd[s] + (add[s] ? 1 : 0);

		while (a->a_nlog[s] + more > DCT_LOG_MAX &&
		    li->li_ndrop + 2 <= DCT_LDROP &&
		    li->li_nadd < ARRAY_SIZE(li->li_add) - DCT_NSUB) {
			int i = dct_app_pair(a, s, B_FALSE);
			int err;

			if (i < 0)
				break;
			if ((err = dct_app_merge(a, s, i)) != 0)
				return (err);
		}
	}
	return (0);
}

/*
 * The range a fold step at key takes: the record that holds key, or
 * the largest aligned range from key that no record overlaps and
 * that ends at limit or below.
 */
static void
dct_fold_span(const dsl_clonedup_tview_t *v, uint64_t key,
    uint64_t limit, uint64_t *lop, uint64_t *bitsp,
    const dsl_clonedup_range_t **rp)
{
	const dsl_clonedup_range_t *r = dct_view_range(v, key);
	uint64_t last = limit;
	uint64_t bits;

	*rp = r;
	if (r != NULL) {
		*lop = r->dcr_lo;
		*bitsp = r->dcr_bits;
		return;
	}
	for (uint64_t i = 0; i < v->v_nr; i++) {
		if (v->v_r[i].dcr_lo > key) {
			last = MIN(last, v->v_r[i].dcr_lo - 1);
			break;
		}
	}
	/* the lowest set bit of key bounds how far it aligns */
	bits = key == 0 ? 0 : 65 - highbit64(key & (~key + 1));
	while (bits < 64 && dct_hi(key, bits) > last)
		bits++;
	*lop = key;
	*bitsp = bits;
}

/*
 * The log's entries in a range of bits, from the counts.  Each
 * batch counts one at least, as a step that takes one entry
 * writes a whole block.
 */
static uint64_t
dct_fold_logent(const dct_app_t *a, int s, uint64_t bits)
{
	uint64_t est = 0;

	for (uint_t i = 0; i < a->a_nlog[s]; i++)
		est += MAX(1,
		    dct_shr(a->a_log[s][i].dtg_count, bits));
	return (est);
}

/*
 * Whether a fold step over r writes an overlay of sub: whenever sub
 * has a base there, as only the zthr and a run rewrite a base.
 */
static boolean_t
dct_fold_ovl(const dsl_clonedup_range_t *r, int s)
{
	return (r != NULL && r->dcr_lv[s][DCT_BASE].dtv_seg != 0);
}

/*
 * Bytes a fold step over r writes, from the counts.  Each sub-table
 * with a log writes one builder of the log's share and the overlay,
 * into a new overlay, or into a new base where it has none.
 */
static uint64_t
dct_fold_est(const dct_app_t *a, const dsl_clonedup_range_t *r,
    uint64_t bits)
{
	uint64_t bytes = 0;

	for (int s = 0; s < DCT_NSUB; s++) {
		uint64_t n;

		if (a->a_nlog[s] == 0)
			continue;
		n = dct_fold_logent(a, s, bits);
		if (r != NULL)
			n += r->dcr_lv[s][DCT_OVERLAY].dtv_count;
		bytes += dct_bld_bytes(n);
	}
	return (bytes);
}

/*
 * Whether the base of sub in r holds an entry for e's key and
 * prop16, with the entry in *x.  A tombstone counts as found.  A
 * fold that writes an overlay reads the base only here.
 */
static boolean_t
dct_fold_base(dct_app_t *a, const dsl_clonedup_range_t *r, int s,
    const dsl_clonedup_tent_t *e, dsl_clonedup_tent_t *x)
{
	const dsl_clonedup_tlevel_t *lv = &r->dcr_lv[s][DCT_BASE];

	if (a->a_lk == NULL)
		a->a_lk = dsl_clonedup_tlk_create(a->a_dcl, &a->a_rs);
	return (dct_seg_find(a->a_lk, s, lv->dtv_seg, lv->dtv_fence,
	    lv->dtv_count, DCT_KEY(e), DCT_PROP16(e), x) == 0);
}

/*
 * Count one key of a fold step.  old is the record's entry for the
 * key before the step, e the entry the step leaves, and NULL is
 * none.  A tombstone counts as none.
 */
static void
dct_fold_count(dct_fout_t *fo, int s, const dsl_clonedup_tent_t *old,
    const dsl_clonedup_tent_t *e)
{
	if (old != NULL && !(old->dte_w[2] & DCT_W2_TOMB)) {
		fo->fo_delta[s]--;
		if (old->dte_w[2] & DCT_W2_REHOME)
			fo->fo_rdelta--;
	}
	if (e != NULL && !(e->dte_w[2] & DCT_W2_TOMB)) {
		fo->fo_delta[s]++;
		if (e->dte_w[2] & DCT_W2_REHOME)
			fo->fo_rdelta++;
	}
}

/*
 * Fold the log over one range of sub into a new overlay, or into a
 * new base where sub has none.  Dead lineages go: a base leaves them
 * out and an overlay puts a tombstone in their place.  A sub-table
 * with no log keeps its levels.  A log entry in the window of the
 * next default run never replaces a live overlay or base entry for
 * its key, whatever that entry's birth: an entry a run's TABLE wrote
 * may be in the window too.
 */
static void
dct_fold_sub(dct_app_t *a, dct_fout_t *fo, int s, uint64_t fkey,
    uint64_t fepoch)
{
	const dsl_clonedup_range_t *r = fo->fo_had ? &fo->fo_old :
	    NULL;
	boolean_t ovl;
	boolean_t late;
	dct_bld_t *b;
	dct_cur_t cu;
	dct_kv_t kv;
	int err;

	if (a->a_nlog[s] == 0)
		return;
	if ((err = dct_app_cuts(a)) != 0) {
		if (a->a_w.w_err == 0)
			a->a_w.w_err = err;
		return;
	}
	ovl = dct_fold_ovl(r, s);
	b = dct_bld_new(&a->a_w, a->a_policy);
	fo->fo_overlay[s] = ovl;
	fo->fo_bld[s] = b;
	dct_cur_init(&cu, a->a_dcl, &a->a_rs, s, r, r != NULL ? 1 : 0,
	    !ovl);
	dct_cur_log(&cu, a->a_log[s], a->a_nlog[s], fkey, fepoch,
	    fo->fo_lo, dct_hi(fo->fo_lo, fo->fo_bits));
	while (dct_cur_next(&cu, &kv)) {
		const dsl_clonedup_tent_t *old;
		dsl_clonedup_tent_t e;
		dsl_clonedup_tent_t x;
		boolean_t xok = B_FALSE;

		if (!dct_in(DCT_KEY(dct_kv_key(&kv)), fo->fo_lo,
		    fo->fo_bits))
			continue;
		late = kv.kv_log_ok && dct_late(dct_app_cut, a,
		    &kv.kv_log);
		if (!ovl) {
			old = kv.kv_ovl_ok ? &kv.kv_ovl :
			    kv.kv_base_ok ? &kv.kv_base : NULL;
			if (late && kv.kv_ovl_ok) {
				if (dct_app_live(a, &kv.kv_ovl)) {
					kv.kv_fin = kv.kv_ovl;
					kv.kv_fin_ok = B_TRUE;
				}
			} else if (late && kv.kv_base_ok &&
			    dct_app_live(a, &kv.kv_base)) {
				kv.kv_fin = kv.kv_base;
				kv.kv_fin_ok = B_TRUE;
			}
			if (!kv.kv_fin_ok || dct_app_isdead(a,
			    &kv.kv_fin)) {
				dct_fold_count(fo, s, old, NULL);
				continue;
			}
			dct_bld_put(&a->a_w, b, &kv.kv_fin);
			fo->fo_ents[s]++;
			dct_fold_count(fo, s, old, &kv.kv_fin);
			continue;
		}
		/* an overlay entry hides the base's */
		if (!kv.kv_ovl_ok && kv.kv_log_ok)
			xok = dct_fold_base(a, r, s, &kv.kv_log, &x);
		old = kv.kv_ovl_ok ? &kv.kv_ovl : xok ? &x : NULL;
		if (late && kv.kv_ovl_ok &&
		    dct_app_live(a, &kv.kv_ovl))
			e = kv.kv_ovl;
		else if (late && xok && dct_app_live(a, &x))
			continue;
		else if (kv.kv_log_ok)
			e = kv.kv_log;
		else if (kv.kv_ovl_ok)
			e = kv.kv_ovl;
		else
			continue;
		if (dct_app_isdead(a, &e)) {
			e.dte_w[1] &= ~DCT_OBJ_MAX;
			e.dte_w[2] = DCT_W2_TOMB;
			e.dte_w[3] = 0;
		}
		dct_bld_put(&a->a_w, b, &e);
		dct_fold_count(fo, s, old, &e);
	}
	dct_cur_fini(&cu);
	/* the log stays rather than lose a block's entries */
	if (a->a_w.w_err == 0 && dct_rs_bad(&a->a_rs))
		a->a_w.w_err = SET_ERROR(EIO);
	dct_bld_finish(&a->a_w, b);
}

/*
 * Fold from the cursor, DCT_FOLD_MAX records at most, until the fold
 * has written 8 times the entries the receive brought, the next step
 * would start at or past the first step's first key one epoch on,
 * the next step would pass the budget, or it would take a record
 * that waits for the zthr to rewrite its base, see dct_rw_due().
 * Every step writes an overlay over a base, and none rewrites a
 * base.  The first step goes whatever it writes, so the cursor moves
 * on however large a record is.  What it writes past the budget is
 * the overlay and log share of one record whose overlay is within
 * 1/8 of its base.  A record that waits stops the fold, at the first
 * step too, until the zthr has rewritten it.  The first step starts
 * at the first key of the record that holds the cursor, which may
 * be below the cursor, and every later step starts where the one
 * before it ended, so no step takes a range twice.  Each step reads
 * the log as the cursor stands at its start.  The install builds
 * the records, see dct_fold_record().
 */
static int
dct_app_fold(dct_app_t *a, uint64_t nent)
{
	dsl_clonedup_tview_t *v = a->a_v;
	dct_lins_t *li = a->a_li;
	uint64_t fkey = a->a_fkey;
	uint64_t fepoch = a->a_fepoch;
	uint64_t written = 0;
	uint64_t wents = 0;
	uint64_t flo = 0;
	int err;

	li->li_rcap = DCT_FOLD_MAX;
	li->li_old = kmem_zalloc(li->li_rcap * sizeof (*li->li_old),
	    KM_SLEEP);
	li->li_new = kmem_zalloc(li->li_rcap * sizeof (*li->li_new),
	    KM_SLEEP);
	li->li_fo = kmem_zalloc(DCT_FOLD_MAX * sizeof (dct_fout_t),
	    KM_SLEEP);
	if ((err = dct_app_dead(a)) != 0)
		return (err);
	while (wents < 8 * nent && li->li_nfo < DCT_FOLD_MAX) {
		dct_fout_t *fo = &li->li_fo[li->li_nfo];
		const dsl_clonedup_range_t *r;
		uint64_t lo;
		uint64_t bits;
		uint64_t hi;

		/* past the wrap, a step ends short of the first */
		dct_fold_span(v, fkey, fepoch > a->a_fepoch ?
		    flo - 1 : UINT64_MAX, &lo, &bits, &r);
		if (li->li_nfo == 0)
			flo = lo;
		if (dct_rw_due(r)) {
			/* the zthr may have given up on it */
			dct_rw_want(a->a_dcl);
			break;
		}
		if (li->li_nfo > 0 && written + dct_fold_est(a, r,
		    bits) > a->a_budget)
			break;
		memset(fo, 0, sizeof (*fo));
		fo->fo_lo = lo;
		fo->fo_bits = bits;
		if (r != NULL) {
			fo->fo_old = *r;
			fo->fo_had = B_TRUE;
			li->li_old[li->li_nold++] = *r;
		}
		li->li_nfo++;
		for (int s = 0; s < DCT_NSUB; s++) {
			dct_bld_t *b;

			dct_fold_sub(a, fo, s, fkey, fepoch);
			if ((b = fo->fo_bld[s]) == NULL)
				continue;
			wents += b->b_count;
			written += dct_bld_bytes(b->b_count);
		}
		if (a->a_w.w_err != 0)
			break;
		hi = dct_hi(lo, bits);
		if (hi == UINT64_MAX) {
			fkey = 0;
			fepoch++;
		} else {
			fkey = hi + 1;
		}
		if (fepoch > a->a_fepoch && fkey >= flo)
			break;
		if (dct_wstop(&a->a_w)) {
			/* a push with an error frees the chunk */
			a->a_w.w_err = SET_ERROR(EINTR);
			dct_push(&a->a_w);
			return (a->a_w.w_err);
		}
	}
	if (a->a_w.w_err != 0)
		return (a->a_w.w_err);
	if (li->li_nfo == 0)
		return (0);
	li->li_fold = B_TRUE;
	li->li_struct = B_TRUE;
	li->li_fkey = fkey;
	li->li_fepoch = fepoch;
	a->a_fkey = fkey;
	a->a_fepoch = fepoch;
	a->a_budget -= MIN(a->a_budget, written);
	/* batches the cursor has passed all of go */
	for (int s = 0; s < DCT_NSUB; s++) {
		for (uint_t i = 0; i < a->a_nlog[s]; ) {
			if (!dct_batch_gone(&a->a_log[s][i], fkey,
			    fepoch) || !dct_app_unlog(a, s, i))
				i++;
		}
	}
	return (0);
}

static boolean_t
dct_run_active(dsl_clonedup_t *dcl)
{
	boolean_t active;

	mutex_enter(&dcl->dcl_lock);
	active = dct_tw(dcl)->tw_active;
	mutex_exit(&dcl->dcl_lock);
	return (active);
}

/*
 * Whether ap's write will likely rewrite range records: it becomes
 * the base of an empty table, or the log passes 1/8 of the base.
 */
static boolean_t
dct_app_rewrites(const dct_app_t *a, dsl_clonedup_tapp_t *ap)
{
	const dsl_clonedup_tview_t *v = a->a_v;
	uint64_t n = zfs_btree_numnodes(&ap->tap_ents[DCT_SHARED]);

	if (a->a_all)
		n += zfs_btree_numnodes(&ap->tap_ents[DCT_UNSHARED]);
	if (v->v_nr == 0 && v->v_nbatch == 0)
		return (B_TRUE);
	return ((v->v_logent[DCT_SHARED] + v->v_logent[DCT_UNSHARED] +
	    n) * 8 > v->v_base);
}

/*
 * Whether a receive's write needs its prep: the table, its log or
 * recv_pending is missing, an earlier write left objects on
 * recv_pending, or the table is of an earlier version.  Most writes
 * need none.  A key that does not read asks for the prep, which
 * reads it again.  *errp is what dct_root_v() said.
 */
static boolean_t
dct_prep_needed(dsl_clonedup_t *dcl, int *errp)
{
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	boolean_t need = B_TRUE;
	uint64_t root;
	uint64_t discard;
	uint64_t lobj;
	uint64_t obj;
	uint64_t n = 1;
	int rerr = 0;
	int err;

	dsl_pool_config_enter(dp, FTAG);
	err = dct_root_v(dcl, mos, &root);
	if (err == 0) {
		discard = dct_get(mos, root, DCT_ROOT_DISCARD, &rerr);
		lobj = dct_get(mos, root, DCT_ROOT_LOG, &rerr);
		obj = dct_get(mos, root, DCT_ROOT_RPENDING, &rerr);
		if (rerr == 0 && (discard != 0 || (lobj != 0 &&
		    obj != 0 && zap_count(mos, obj, &n) == 0 &&
		    n == 0)))
			need = B_FALSE;
	} else if (err == ENOTSUP) {
		need = B_FALSE;
	}
	dsl_pool_config_exit(dp, FTAG);
	*errp = err;
	return (need);
}

/* The view of a table that the prep is about to make. */
static void
dct_view_empty(dsl_clonedup_t *dcl, dsl_clonedup_tview_t **vp)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tview_t *v = kmem_zalloc(sizeof (*v), KM_SLEEP);

	v->v_dcl = dcl;
	v->v_time = gethrtime();
	mutex_enter(&tb->dtb_lock);
	v->v_epoch = tb->dtb_epoch;
	v->v_gen = tb->dtb_gen;
	v->v_rgen = tb->dtb_rgen;
	v->v_lgen = tb->dtb_lgen;
	mutex_exit(&tb->dtb_lock);
	*vp = v;
}

/*
 * Write ap's entries.  The batch becomes the base of a table that has
 * neither a base nor a log, and goes on the log otherwise.  Before
 * it, a log past 1/8 of the base folds, and a log that would pass
 * DCT_LOG_MAX batches merges, each only as the installs in flight
 * and the zthr's merges allow.  The budget is what w_limit leaves
 * after the batch, in the bytes dct_room() counts, see
 * dct_bld_bytes().  It bounds what the merges and the fold write past
 * the first fold step.  A write whose batch and first fold step fit
 * in w_limit, and whose later fold steps write no more than
 * dct_fold_est() says, puts at most w_limit into one txg, so
 * dct_room() never makes it wait.  A log that the batch leaves past
 * DCT_LOG_SOFT wakes the zthr to merge it, once the install counts
 * in dtb_app_nadd, which the zthr reads.  The fold and the merges
 * read only what is on disk.  The view the write starts from is
 * pinned, and the install checks that what it read is still there.
 */
static int
dct_append(dct_app_t *a, dsl_clonedup_tapp_t *ap)
{
	dsl_clonedup_t *dcl = a->a_dcl;
	dsl_clonedup_tview_t *v = a->a_v;
	dct_lins_t *li = a->a_li;
	uint64_t nent = 0;
	uint64_t cost = 0;
	uint64_t logents = 0;
	boolean_t asbase = a->a_ranges && v->v_nr == 0 &&
	    v->v_nbatch == 0;
	boolean_t add[DCT_NSUB] = { B_FALSE, B_FALSE };
	dct_bld_t *b[DCT_NSUB] = { NULL, NULL };
	int err;

	if ((err = dct_app_lineages(a, ap)) != 0)
		return (err);
	/* a run owns the dictionary's end, so write nothing now */
	if (li->li_nlins > 0 && dct_run_active(dcl))
		return (SET_ERROR(EBUSY));
	for (int s = 0; s < DCT_NSUB; s++) {
		uint64_t n = zfs_btree_numnodes(&ap->tap_ents[s]);

		a->a_nlog[s] = v->v_nlog[s];
		memcpy(a->a_log[s], v->v_log[s],
		    v->v_nlog[s] * sizeof (dsl_clonedup_tbatch_t));
		for (uint_t i = 0; i < a->a_nlog[s]; i++)
			logents += a->a_log[s][i].dtg_count;
		/* scope dups now, whatever it was in the pass */
		if (n == 0 || (s == DCT_UNSHARED && !a->a_all))
			continue;
		add[s] = B_TRUE;
		nent += n;
		cost += dct_bld_bytes(n);
	}
	/* the merges and the fold take what the txg has left */
	a->a_budget = a->a_w.w_limit;
	a->a_budget -= MIN(a->a_budget, cost);

	if (!asbase && a->a_ranges && nent > 0 && logents > 0 &&
	    (logents + nent) * 8 > v->v_base &&
	    (err = dct_app_fold(a, nent)) != 0)
		return (err);
	/* a fold that took no range leaves the records to the zthr */
	if (!asbase && a->a_ranges && !li->li_fold) {
		dct_ranges_exit(dcl);
		a->a_ranges = B_FALSE;
	}
	if (!asbase && a->a_merge) {
		if ((err = dct_app_merges(a, add)) != 0)
			return (err);
		/* batches an earlier fold passed all of go now */
		for (uint_t i = 0; i < v->v_ngone &&
		    li->li_ndrop < DCT_LDROP; i++) {
			const dsl_clonedup_tbatch_t *g =
			    &v->v_gone[i];

			li->li_drop[li->li_ndrop++] = g->dtg_seq;
			dct_u64_push(&li->li_ret, &li->li_nret,
			    &li->li_retcap, g->dtg_seg);
			dct_u64_push(&li->li_ret, &li->li_nret,
			    &li->li_retcap, g->dtg_fence);
			li->li_struct = B_TRUE;
		}
	}

	for (int s = 0; s < DCT_NSUB; s++) {
		zfs_btree_index_t idx;
		dsl_clonedup_tent_t *e;

		if (!add[s])
			continue;
		/* dct_app_full() waited for a place, so never here */
		if (!asbase && a->a_nlog[s] + a->a_padd[s] + 1 >
		    DCT_LOG_SLOTS) {
			DCL_BUMP(dcl, DCK_TABLE_APPEND_LOST, 1);
			zfs_dbgmsg("clonedup: %s: a receive's table "
			    "write finds the log full, and drops a "
			    "batch", spa_name(dcl->dcl_dp->dp_spa));
			continue;
		}
		b[s] = dct_bld_new(&a->a_w, a->a_policy);
		for (e = zfs_btree_first(&ap->tap_ents[s],
		    &idx); e != NULL;
		    e = zfs_btree_next(&ap->tap_ents[s], &idx,
		    &idx)) {
			dsl_clonedup_tent_t x;

			if (!dct_app_entry(a, e, &x)) {
				DCL_BUMP(dcl, DCK_TABLE_NO_ENTRY, 1);
				continue;
			}
			/* a base holds no tombstones */
			if (asbase && (x.dte_w[2] & DCT_W2_TOMB))
				continue;
			dct_bld_put(&a->a_w, b[s], &x);
		}
		dct_bld_finish(&a->a_w, b[s]);
		if (a->a_nlog[s] + a->a_padd[s] + 1 > DCT_LOG_SOFT)
			a->a_want = B_TRUE;
	}
	dct_push(&a->a_w);
	if (a->a_w.w_err != 0)
		return (a->a_w.w_err);
	if (asbase) {
		li->li_rcap = 1;
		li->li_old = kmem_zalloc(sizeof (*li->li_old),
		    KM_SLEEP);
		li->li_new = kmem_zalloc(sizeof (*li->li_new),
		    KM_SLEEP);
		for (int s = 0; s < DCT_NSUB; s++)
			li->li_base[s] = b[s];
		li->li_asbase = B_TRUE;
		li->li_struct = B_TRUE;
		return (0);
	}
	for (int s = 0; s < DCT_NSUB; s++) {
		dct_ladd_t *la;

		if (b[s] == NULL || b[s]->b_count == 0 ||
		    li->li_nadd == ARRAY_SIZE(li->li_add))
			continue;
		la = &li->li_add[li->li_nadd++];
		memset(la, 0, sizeof (*la));
		la->la_b.dtg_sub = s;
		la->la_b.dtg_policy = a->a_policy;
		la->la_bld = b[s];
		la->la_new = B_TRUE;
		li->li_adds[s]++;
	}
	return (0);
}

/*
 * Hand the install to sync, after every chunk it names.  It counts
 * in dtb_app_pend until it has run, and takes the builders, its new
 * lineages and the right to the range records with it.  It holds the
 * dictionary blocks its new lineages go into first, and a block that
 * does not read goes to dct_lin_bad().
 */
static int
dct_lins_hand(dct_app_t *a)
{
	dsl_clonedup_t *dcl = a->a_dcl;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dct_lins_t *li = a->a_li;
	uint64_t dict = a->a_v->v_dict;
	list_t lins;
	uint64_t txg;
	int err = 0;

	for (uint_t j = 0; dict != 0 && j < li->li_nlins; j++) {
		err = dct_lh_add(dcl->dcl_dp->dp_meta_objset, dict,
		    li->li_nlin + j, &li->li_lh);
		if (err != 0) {
			return (dct_lin_bad(dcl, NULL, dict,
			    li->li_nlin + j,
			    "a receive's table write", err));
		}
	}
	list_create(&lins, sizeof (dct_plin_t),
	    offsetof(dct_plin_t, pl_node));
	list_move_tail(&li->li_blds, &a->a_w.w_blds);
	li->li_ranges = a->a_ranges;
	a->a_ranges = B_FALSE;
	a->a_li = NULL;
	li->li_counted = B_TRUE;
	mutex_enter(&tb->dtb_lock);
	li->li_seq = ++tb->dtb_app_seq;
	mutex_exit(&tb->dtb_lock);
	for (uint_t j = 0; j < li->li_nlins; j++) {
		dct_plin_t *pl = kmem_alloc(sizeof (*pl), KM_SLEEP);

		pl->pl_head = li->li_lins[j].dlp_head;
		pl->pl_guid = li->li_lins[j].dlp_guid;
		pl->pl_lin = li->li_nlin + j;
		pl->pl_seq = li->li_seq;
		list_insert_tail(&lins, pl);
	}
	mutex_enter(&tb->dtb_lock);
	tb->dtb_app_pend++;
	if (li->li_struct)
		tb->dtb_app_spend++;
	for (int s = 0; s < DCT_NSUB; s++)
		tb->dtb_app_nadd[s] += li->li_adds[s];
	list_move_tail(&tb->dtb_app_lins, &lins);
	if (li->li_nlins > 0)
		tb->dtb_app_nlin = li->li_nlin + li->li_nlins;
	mutex_exit(&tb->dtb_lock);
	list_destroy(&lins);
	err = dct_dispatch(dcl->dcl_dp, dct_lins_sync, li, &txg);
	if (err != 0) {
		dct_lins_unreserve(li);
		dct_lins_release(li);
		dct_lins_free(li);
	}
	return (err);
}

/*
 * Sample the installs in flight, then read the view the write starts
 * from.  The prep goes to sync ahead of the write's chunks and its
 * install when the table needs one.  *verrp is what dct_root_v()
 * said.
 */
static int
dct_app_open(dct_app_t *a, dsl_clonedup_tapp_t *ap, int *verrp)
{
	dsl_clonedup_t *dcl = a->a_dcl;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dct_prep_t *pr;
	dct_plin_t *pl;
	uint64_t txg;
	int err = 0;

	mutex_enter(&tb->dtb_lock);
	/* lineages of installs that have all run are on disk */
	if (tb->dtb_app_pend == 0) {
		while ((pl = list_remove_head(&tb->dtb_app_lins)) !=
		    NULL)
			kmem_free(pl, sizeof (*pl));
		tb->dtb_app_nlin = 0;
	}
	a->a_pend = tb->dtb_app_pend;
	a->a_mfail = tb->dtb_merge_fail;
	/* neither while the zthr merges, nor after damage */
	a->a_fold = tb->dtb_app_pend == 0 && !tb->dtb_merging &&
	    !dct_bg_held(tb);
	a->a_merge = tb->dtb_app_spend == 0 && !tb->dtb_merging &&
	    !dct_bg_held(tb);
	tb->dtb_app_srights = a->a_fold || a->a_merge;
	for (int s = 0; s < DCT_NSUB; s++)
		a->a_padd[s] = tb->dtb_app_nadd[s];
	a->a_pnlin = tb->dtb_app_nlin;
	mutex_exit(&tb->dtb_lock);

	*verrp = 0;
	if (dct_prep_needed(dcl, verrp)) {
		pr = kmem_zalloc(sizeof (*pr), KM_SLEEP);
		pr->pr_dcl = dcl;
		pr->pr_epoch = a->a_w.w_epoch;
		err = dct_dispatch(dcl->dcl_dp, dct_prep_sync, pr,
		    &txg);
		if (err != 0)
			kmem_free(pr, sizeof (*pr));
	}
	/* a table of another version takes no write */
	if (err == 0 && *verrp != 0 && *verrp != ENOENT)
		err = SET_ERROR(ENOTSUP);
	if (err == 0) {
		err = dsl_clonedup_tview_open(dcl, &a->a_v);
		if (err == ENOENT && *verrp == ENOENT) {
			dct_view_empty(dcl, &a->a_v);
			err = 0;
		}
	}
	/*
	 * A write that rewrites range records holds the right to do
	 * so from its view until its install has run, as a run's
	 * TABLE phase does, so neither installs over records the
	 * other read.  It does not wait for the right.  Without it,
	 * the batch goes on the log and nothing folds.
	 */
	if (err == 0 && a->a_fold && dct_app_rewrites(a, ap) &&
	    dct_ranges_enter(dcl, NULL, B_FALSE)) {
		a->a_ranges = B_TRUE;
		dsl_clonedup_tview_close(a->a_v);
		dct_app_maps_free(a);
		a->a_v = NULL;
		err = dsl_clonedup_tview_open(dcl, &a->a_v);
		if (err == ENOENT && *verrp == ENOENT) {
			dct_view_empty(dcl, &a->a_v);
			err = 0;
		}
	}
	return (err);
}

/*
 * Whether the log, with the batches of the installs in flight, has
 * no place for the write's batch.  The write then waits for those
 * installs, and with none in flight for the zthr to merge.
 */
static boolean_t
dct_app_full(const dct_app_t *a, dsl_clonedup_tapp_t *ap)
{
	const dsl_clonedup_tview_t *v = a->a_v;

	for (int s = 0; s < DCT_NSUB; s++) {
		if (zfs_btree_numnodes(&ap->tap_ents[s]) == 0 ||
		    (s == DCT_UNSHARED && !a->a_all))
			continue;
		if (v->v_nlog[s] + a->a_padd[s] + 1 > DCT_LOG_SLOTS)
			return (B_TRUE);
	}
	return (B_FALSE);
}

/* Why a write drops its batch rather than wait for a place. */
#define	DCT_DROP_FAIL	1	/* a merge of the zthr's failed */
#define	DCT_DROP_RUN	2	/* a run's phase holds the zthr */
#define	DCT_DROP_HOLD	3	/* merges wait after damage */

/*
 * Wait until the log may have a place: the installs in flight have
 * run, if the view had any, and otherwise batches have left the log
 * since the view read dtb_lgen as lgen, as a merge of the zthr's
 * takes them out.  Neither wait makes a txg close.  An install runs
 * with the txg it is in, which closes on its own by time or with
 * another sync task, and the zthr writes as txgs turn over on their
 * own.  The wait ends as a stop of the write does: on a signal, an
 * export, a suspend or a discard.  Unless the log may have a place
 * by then, it ends with *dropp set once a run's phase takes the zthr,
 * and, for a wait on the zthr, once a merge of the zthr's has failed
 * since the view or while its merges wait after damage.
 */
static int
dct_app_queue(dct_app_t *a, uint64_t lgen, int *dropp)
{
	dsl_clonedup_t *dcl = a->a_dcl;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;

	for (;;) {
		boolean_t run;

		if (dct_wstop(&a->a_w))
			return (SET_ERROR(EINTR));
		/* the zthr yields to the run, see dct_rw_stop() */
		run = dct_rw_stop(dcl, NULL);
		mutex_enter(&tb->dtb_lock);
		if (tb->dtb_app_pend == 0 && (a->a_pend > 0 ||
		    tb->dtb_lgen != lgen)) {
			mutex_exit(&tb->dtb_lock);
			return (0);
		}
		/* a run's phase drops only what nothing can place */
		if (run && (tb->dtb_app_pend > 0 || tb->dtb_merging))
			run = B_FALSE;
		/* no merge of the zthr's comes after damage */
		if (run || (a->a_pend == 0 &&
		    (tb->dtb_merge_fail != a->a_mfail ||
		    dct_bg_held(tb)))) {
			mutex_exit(&tb->dtb_lock);
			*dropp = run ? DCT_DROP_RUN :
			    dct_bg_held(tb) ? DCT_DROP_HOLD :
			    DCT_DROP_FAIL;
			return (0);
		}
		(void) cv_timedwait(&tb->dtb_cv, &tb->dtb_lock,
		    ddi_get_lbolt() + MSEC_TO_TICK(100));
		mutex_exit(&tb->dtb_lock);
	}
}

/*
 * Write what a receive's pass added, after dmu_recv_end() has taken
 * the snapshot that holds it.  One receive at a time builds its write
 * and hands the chunks and the install to the open txg.  Its install
 * syncs with the txg after it, which the receive's next sync task, or
 * the timer, makes.  The write waits for a txg only in two cases.  A
 * write past zfs_clonedup_table_txg_bytes goes on as txgs turn over,
 * see dct_room().  A batch the log has no place for waits for the
 * installs in flight to run, and with none in flight for the zthr to
 * merge.  The write drops its batch instead once a merge of the
 * zthr's fails during that wait.  It also drops it while a run's
 * LOAD, APPLY or TABLE phase holds the zthr and no install or merge
 * in flight can make a place, as no merge comes until the phase
 * ends.  table_append_lost counts all three, and
 * table_append_run_lost the second.  The receive's data is in
 * either way, so the write returns 0 then.  A signal ends the wait
 * for another receive's turn and both of those.  A write holds the
 * turn until it has handed its install, and one that rewrites range
 * records also holds the right to them until its install has run.
 * While it waits for txgs to turn over, other receives wait for the
 * turn, a run's TABLE phase waits for the records, and the free pass
 * keeps what its view's pin names.  dct_app_fold() bounds how much
 * of that wait the fold adds.  A fold or a merge that meets a block
 * that does not read stops the write with EIO, and later writes
 * neither fold nor merge until the hold clears, see dct_bg_hold().
 * Meanwhile a write the log has no place for does not wait for the
 * zthr or wake it, and with no install in flight it drops its batch
 * at once.
 */
int
dsl_clonedup_table_append(dsl_clonedup_t *dcl,
    dsl_clonedup_tapp_t *ap)
{
	dsl_clonedup_tbl_t *tb;
	dsl_pool_t *dp;
	spa_t *spa;
	dct_app_t *a;
	uint64_t pol;
	uint64_t queued = 0;
	boolean_t dmg;
	int drop = 0;
	int verr = 0;
	int err;

	if (dcl == NULL || (tb = dcl->dcl_tbl) == NULL)
		return (SET_ERROR(ENOTSUP));
	dp = dcl->dcl_dp;
	spa = dp->dp_spa;
	pol = spa->spa_clonedup_table;
	if (zfs_btree_numnodes(&ap->tap_ents[DCT_SHARED]) +
	    zfs_btree_numnodes(&ap->tap_ents[DCT_UNSHARED]) == 0)
		return (0);
	if (pol == ZPOOL_CLONEDUP_TABLE_OFF || !spa_writeable(spa) ||
	    !spa_feature_is_enabled(spa, SPA_FEATURE_CLONEDUP))
		return (SET_ERROR(ENOTSUP));

	mutex_enter(&tb->dtb_lock);
	while (tb->dtb_appending) {
		(void) cv_timedwait(&tb->dtb_cv, &tb->dtb_lock,
		    ddi_get_lbolt() + MSEC_TO_TICK(100));
		if (issig()) {
			mutex_exit(&tb->dtb_lock);
			return (SET_ERROR(EINTR));
		}
	}
	tb->dtb_appending = B_TRUE;
	mutex_exit(&tb->dtb_lock);

	a = kmem_zalloc(sizeof (*a), KM_SLEEP);
	a->a_dcl = dcl;
	a->a_rs.trs_ext = B_TRUE;
	a->a_policy = dct_policy(pol);
	a->a_all = dct_scope_all(pol);
	a->a_li = dct_lins_new(dcl);
	a->a_w.w_dcl = dcl;
	a->a_w.w_recv = B_TRUE;
	list_create(&a->a_w.w_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	mutex_enter(&tb->dtb_lock);
	a->a_w.w_epoch = tb->dtb_epoch;
	mutex_exit(&tb->dtb_lock);
	a->a_li->li_epoch = a->a_w.w_epoch;

	while ((err = dct_app_open(a, ap, &verr)) == 0 &&
	    dct_app_full(a, ap)) {
		uint64_t lgen = a->a_v->v_lgen;

		dsl_clonedup_tview_close(a->a_v);
		dct_app_maps_free(a);
		a->a_v = NULL;
		if (a->a_ranges) {
			dct_ranges_exit(dcl);
			a->a_ranges = B_FALSE;
		}
		/* a write that waits may neither merge nor fold */
		mutex_enter(&tb->dtb_lock);
		tb->dtb_app_srights = B_FALSE;
		cv_broadcast(&tb->dtb_cv);
		mutex_exit(&tb->dtb_lock);
		/*
		 * No zthr merge comes until the run's phase ends.
		 * Drop the batch unless an install or a merge in
		 * flight may still make room for it.
		 */
		if (dct_rw_stop(dcl, NULL) && a->a_pend == 0) {
			boolean_t idle;

			mutex_enter(&tb->dtb_lock);
			idle = tb->dtb_app_pend == 0 &&
			    !tb->dtb_merging;
			mutex_exit(&tb->dtb_lock);
			if (idle) {
				drop = DCT_DROP_RUN;
				break;
			}
		}
		if (a->a_pend > 0 && !(queued & 1)) {
			queued |= 1;
			zfs_dbgmsg("clonedup: %s: a receive's table "
			    "write waits for the installs in flight, "
			    "as the log has no place for its batch",
			    spa_name(spa));
		} else if (a->a_pend == 0 && !dct_bg_held(tb)) {
			/* full on disk: the zthr merges it */
			dct_merge_want(dcl);
			if (!(queued & 2)) {
				queued |= 2;
				zfs_dbgmsg("clonedup: %s: a "
				    "receive's table write waits for "
				    "the zthr to merge the log, as "
				    "the log has no place for its "
				    "batch", spa_name(spa));
			}
		}
		if ((err = dct_app_queue(a, lgen, &drop)) != 0 ||
		    drop != 0)
			break;
	}
	if (err == 0 && drop != 0) {
		/* the receive's data is in, only its entries go */
		DCL_BUMP(dcl, DCK_TABLE_APPEND_LOST, 1);
		if (drop == DCT_DROP_RUN) {
			DCL_BUMP(dcl, DCK_TABLE_APPEND_RUN_LOST, 1);
			zfs_dbgmsg("clonedup: %s: a receive's table "
			    "write finds the log full while a run's "
			    "phase holds the zthr, and drops its "
			    "batch", spa_name(spa));
		} else if (drop == DCT_DROP_HOLD) {
			zfs_dbgmsg("clonedup: %s: a receive's table "
			    "write finds the log full while merges "
			    "of the log wait after damage, and "
			    "drops its batch", spa_name(spa));
		} else {
			zfs_dbgmsg("clonedup: %s: a receive's table "
			    "write finds the log full after a merge "
			    "of the log failed, and drops its batch",
			    spa_name(spa));
		}
	} else if (err == 0) {
		a->a_li->li_rgen = a->a_v->v_rgen;
		a->a_li->li_vfkey = a->a_fkey = a->a_v->v_fkey;
		a->a_li->li_vfepoch = a->a_fepoch = a->a_v->v_fepoch;
		dct_wlimits(&a->a_w, a->a_policy);
		err = dct_append(a, ap);
	}
	if (err == 0 && drop == 0)
		err = dct_lins_hand(a);
	if (err == 0 && a->a_want)
		dct_merge_want(dcl);
	/* a write that stopped frees the chunk it was filling */
	if (a->a_w.w_cur != NULL) {
		if (a->a_w.w_err == 0)
			a->a_w.w_err = SET_ERROR(EINTR);
		dct_push(&a->a_w);
	}
	if (a->a_w.w_waits > 0) {
		zfs_dbgmsg("clonedup: %s: a receive's table write of "
		    "%llu bytes waited for %llu txgs to turn over, "
		    "at most %llu bytes in one", spa_name(spa),
		    (u_longlong_t)a->a_w.w_bytes,
		    (u_longlong_t)a->a_w.w_waits,
		    (u_longlong_t)a->a_w.w_most);
	}
	if (a->a_ranges)
		dct_ranges_exit(dcl);
	if (a->a_li != NULL)
		dct_lins_free(a->a_li);
	dct_bld_free_all(&a->a_w);
	dsl_clonedup_tview_close(a->a_v);
	dct_app_maps_free(a);
	dmg = err != 0 && dct_rs_bad(&a->a_rs);
	kmem_free(a, sizeof (*a));

	/* set before the next receive takes its turn */
	if (dmg && err != EINTR && err != ESHUTDOWN)
		dct_bg_hold(dcl, "a receive's table write");
	mutex_enter(&tb->dtb_lock);
	tb->dtb_appending = B_FALSE;
	tb->dtb_app_srights = B_FALSE;
	cv_broadcast(&tb->dtb_cv);
	mutex_exit(&tb->dtb_lock);
	if (err == EBUSY) {
		/* the next run's walk finds what it would add */
		DCL_BUMP(dcl, DCK_TABLE_APPEND_LOST, 1);
		zfs_dbgmsg("clonedup: %s: a receive's table write "
		    "needs a new lineage while a run is active, and "
		    "was dropped", spa_name(spa));
	} else if (err != 0) {
		zfs_dbgmsg("clonedup: %s: a receive's table write "
		    "stopped, error %d", spa_name(spa), err);
	}
	return (err);
}

/*
 * The zthr's base rewrite.  A receive's fold writes an overlay over a
 * base and never the base, so a record that took fold after fold
 * would end with an overlay larger than its base, and every fold of
 * it would write all of that.  Once an overlay passes 1/8 of its
 * base, the record waits for the zthr, which merges base and overlay
 * into a new base and drops the overlay, over as many txgs as that
 * takes at zfs_clonedup_table_txg_bytes a txg.  A record with more
 * entries than one txg takes splits into up to DCT_RW_MAX records,
 * each an aligned part of its keys, so a fold step writes at most
 * the overlay and log share of a record that size.  Dead lineages
 * go, as from any base.  The log and the cursor stay where they are,
 * since the new records read as the old one did.
 *
 * A rewrite holds the right to the range records from its view until
 * its install has run, so no fold and no TABLE phase installs over
 * it.  It does not hold the receives' turn, so receives go on adding
 * batches, up to DCT_LOG_SLOTS, and the zthr merges the log before
 * its next rewrite.  It yields to a run's LOAD, APPLY and TABLE
 * phases, which need the thread, and stops on a cancel, an export or
 * a suspend.  Of a stopped rewrite only the objects on
 * rewrite_pending stay, and the next rewrite or merge of the log, the
 * end of a run or an import frees them, see
 * dsl_clonedup_table_bg_clean().  An import looks for records to
 * rewrite again.
 */
#define	DCT_RW_SHIFT		6
#define	DCT_RW_MAX		(1U << DCT_RW_SHIFT)

typedef struct dct_rw {
	dsl_clonedup_t	*rw_dcl;
	uint64_t	rw_epoch;
	uint64_t	rw_rgen;	/* the view's dtb_rgen */
	dsl_clonedup_range_t rw_old;
	uint_t		rw_n;		/* the records it makes */
	uint64_t	rw_bits;	/* and their bits */
	dct_bld_t	*rw_bld[DCT_RW_MAX][DCT_NSUB];
	uint64_t	rw_ents[DCT_RW_MAX][DCT_NSUB];
	uint64_t	rw_rehome[DCT_RW_MAX];
	list_t		rw_blds;	/* every builder, held */
} dct_rw_t;

/*
 * Whether a run has a phase of its own in the zthr: LOAD, LOOKUP,
 * APPLY, TABLE, MERGE or the step before the spill walk or the prune
 * walk, unless the run is paused.  Spill work counts in any phase,
 * since a spilling walk holds while its halves wait.  A receive's
 * pass, which never runs beside a run, keeps its own phases in
 * dcl_phys and drives its apply itself.
 * dcl_lock is held.
 */
static boolean_t
dct_run_zthr(dsl_clonedup_t *dcl)
{
	uint64_t phase = dcl->dcl_phys.dclp_phase;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	return (dcl->dcl_recv_os == NULL &&
	    dcl->dcl_phys.dclp_state == DSS_SCANNING &&
	    (dct_srt_wants(dcl) ||
	    phase == POOL_CLONEDUP_LOAD ||
	    phase == POOL_CLONEDUP_LOOKUP ||
	    phase == POOL_CLONEDUP_APPLY ||
	    phase == POOL_CLONEDUP_TABLE ||
	    phase == POOL_CLONEDUP_MERGE ||
	    ((phase == POOL_CLONEDUP_PRUNE ||
	    (phase == POOL_CLONEDUP_MATCH && dcl->dcl_spill_prep)) &&
	    dcl->dcl_tbl != NULL && !dct_tw(dcl)->tw_done)) &&
	    !dsl_scan_is_paused_scrub(dcl->dcl_dp->dp_scan));
}

/*
 * Whether the zthr has a log to merge, see dct_merge_want(), and no
 * damage holds it, see dct_bg_hold().
 */
static boolean_t
dct_merge_due(dsl_clonedup_tbl_t *tb, spa_t *spa)
{
	return (atomic_load_32(&tb->dtb_merge) != 0 &&
	    !dct_bg_held(tb) &&
	    spa_last_synced_txg(spa) >= tb->dtb_merge_txg);
}

/*
 * Whether the zthr has a log to merge, a base to look for and
 * rewrite, or rewrite_pending to clean, with no phase of a run to
 * work first.  Damage holds the merge and the rewrite, see
 * dct_bg_hold().  dcl_lock is held.
 */
boolean_t
dsl_clonedup_table_bg_work(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	spa_t *spa = dcl->dcl_dp->dp_spa;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	return (tb != NULL &&
	    ((atomic_load_32(&tb->dtb_rewrite) != 0 &&
	    !dct_bg_held(tb)) ||
	    atomic_load_32(&tb->dtb_wpclean) != 0 ||
	    dct_merge_due(tb, spa)) && !spa_suspended(spa) &&
	    spa->spa_clonedup_table != ZPOOL_CLONEDUP_TABLE_OFF &&
	    spa_feature_is_enabled(spa, SPA_FEATURE_CLONEDUP) &&
	    !dct_run_zthr(dcl));
}

/* Whether a rewrite stops for the zthr's cancel or for a run. */
static boolean_t
dct_rw_stop(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	boolean_t run;

	if (dct_cancelled(zthr))
		return (B_TRUE);
	mutex_enter(&dcl->dcl_lock);
	run = dct_run_zthr(dcl);
	mutex_exit(&dcl->dcl_lock);
	return (run);
}

static void
dct_rw_free(dct_rw_t *rw)
{
	dct_bld_t *b;

	while ((b = list_remove_head(&rw->rw_blds)) != NULL)
		dct_bld_rele(b);
	list_destroy(&rw->rw_blds);
	kmem_free(rw, sizeof (*rw));
}

/* The first record from key on, round to the start, that waits. */
static const dsl_clonedup_range_t *
dct_rw_find(const dsl_clonedup_tview_t *v, uint64_t key)
{
	uint64_t first = 0;

	while (first < v->v_nr && v->v_r[first].dcr_lo < key)
		first++;
	for (uint64_t i = 0; i < v->v_nr; i++) {
		const dsl_clonedup_range_t *r =
		    &v->v_r[(first + i) % v->v_nr];

		if (dct_rw_due(r))
			return (r);
	}
	return (NULL);
}

/*
 * Before a rewrite writes: rewrite_pending is made if the table has
 * none, and what a stopped rewrite left on it goes.  Only the zthr
 * writes there, and a rewrite's install has run, or the rewrite has
 * stopped, before the next one hands this over.
 */
static void
dct_rw_prep_sync(void *arg, dmu_tx_t *tx)
{
	dct_prep_t *pr = arg;
	dsl_clonedup_t *dcl = pr->pr_dcl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t root;
	uint64_t obj = 0;
	boolean_t live = B_FALSE;
	int err = 0;

	if (dct_epoch_ok(dcl->dcl_tbl, pr->pr_epoch) &&
	    dct_root_v(dcl, mos, &root) == 0) {
		live = dct_get(mos, root, DCT_ROOT_DISCARD,
		    &err) == 0;
		obj = dct_get(mos, root, DCT_ROOT_WPENDING, &err);
	}
	/* a prep that cannot read the root makes nothing */
	if (live && err == 0) {
		if (obj == 0) {
			obj = zap_create(mos, DMU_OTN_ZAP_METADATA,
			    DMU_OT_NONE, 0, tx);
			dct_set(mos, root, DCT_ROOT_WPENDING, obj,
			    tx);
		} else {
			dct_retire_all(dp, root, obj, 0, tx);
		}
	}
	kmem_free(pr, sizeof (*pr));
}

/* Hand func a prep of the table as of epoch, to the open txg. */
static int
dct_prep_hand(dsl_clonedup_t *dcl, dsl_syncfunc_t *func,
    uint64_t epoch)
{
	dct_prep_t *pr = kmem_zalloc(sizeof (*pr), KM_SLEEP);
	uint64_t txg;
	int err;

	pr->pr_dcl = dcl;
	pr->pr_epoch = epoch;
	err = dct_dispatch(dcl->dcl_dp, func, pr, &txg);
	if (err != 0)
		kmem_free(pr, sizeof (*pr));
	return (err);
}

/* What a stopped merge or rewrite left on rewrite_pending goes. */
static void
dct_wp_clean_sync(void *arg, dmu_tx_t *tx)
{
	dct_prep_t *pr = arg;
	dsl_clonedup_t *dcl = pr->pr_dcl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t root;
	uint64_t obj;
	uint64_t n = 0;
	int err = 0;

	if (dct_epoch_ok(dcl->dcl_tbl, pr->pr_epoch) &&
	    dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_DISCARD, &err) == 0 &&
	    (obj = dct_get(mos, root, DCT_ROOT_WPENDING,
	    &err)) != 0 && err == 0 && zap_count(mos, obj, &n) == 0 &&
	    n > 0)
		dct_retire_all(dp, root, obj, 0, tx);
	kmem_free(pr, sizeof (*pr));
}

/*
 * After a run's end or an import, the zthr frees what a stopped
 * merge or rewrite left on rewrite_pending, as the work may never be
 * needed again, such as when the run's TABLE phase wrote the record
 * a rewrite was making.  It does so before its next merge or
 * rewrite, from the same thread, so every chunk and install of its
 * own went to sync before this, as for dct_rw_prep_sync().  Syncing
 * context cannot do it at the run's end, as the zthr may be writing
 * then.
 */
void
dsl_clonedup_table_bg_clean(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	uint64_t epoch;

	if (atomic_cas_32(&tb->dtb_wpclean, 1, 0) == 0)
		return;
	mutex_enter(&tb->dtb_lock);
	epoch = tb->dtb_epoch;
	mutex_exit(&tb->dtb_lock);
	/* a dispatch that fails leaves the cleaning for later */
	if (dct_prep_hand(dcl, dct_wp_clean_sync, epoch) != 0)
		atomic_store_32(&tb->dtb_wpclean, 1);
}

/*
 * The install of a rewrite.  The old record must be on disk as the
 * view read it, and no record may have changed since.  It replaces
 * the record with the new ones, takes their objects off
 * rewrite_pending, retires the old levels and gives back the right
 * to the records.
 */
static void
dct_rw_sync(void *arg, dmu_tx_t *tx)
{
	dct_rw_t *rw = arg;
	dsl_clonedup_t *dcl = rw->rw_dcl;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	const dsl_clonedup_range_t *o = &rw->rw_old;
	hrtime_t start = gethrtime();
	uint64_t rec[DCT_RANGE_WORDS];
	uint64_t ent[DCT_NSUB];
	uint64_t root = 0;
	uint64_t robj = 0;
	uint64_t wpend = 0;
	uint64_t freeing = 0;
	uint64_t gen = 0;
	uint_t nnew = 0;
	boolean_t ok;
	char name[24];
	int err = 0;

	ok = dct_epoch_ok(tb, rw->rw_epoch) &&
	    dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_DISCARD, &err) == 0;
	if (ok) {
		mutex_enter(&tb->dtb_lock);
		ok = tb->dtb_rgen == rw->rw_rgen;
		mutex_exit(&tb->dtb_lock);
		robj = dct_get(mos, root, DCT_ROOT_RANGES, &err);
		wpend = dct_get(mos, root, DCT_ROOT_WPENDING, &err);
		freeing = dct_get(mos, root, DCT_ROOT_FREEING, &err);
		gen = dct_get(mos, root, DCT_ROOT_GEN, &err);
		dct_entries_get(mos, root, ent, &err);
	}
	dct_range_name(o->dcr_lo, name, sizeof (name));
	if (ok && err == 0 && robj != 0 && wpend != 0) {
		err = zap_lookup(mos, robj, name, sizeof (uint64_t),
		    DCT_RANGE_WORDS, rec);
		ok = err == 0 && memcmp(rec, o, sizeof (rec)) == 0;
		if (err == ENOENT)
			err = 0;
	} else {
		ok = B_FALSE;
	}
	/* a segment whose chunks did not write fails it */
	for (uint_t c = 0; ok && c < rw->rw_n; c++) {
		for (int s = 0; s < DCT_NSUB; s++) {
			dsl_clonedup_tlevel_t lv;

			if (!dct_lins_level(rw->rw_bld[c][s], &lv))
				ok = B_FALSE;
		}
	}
	/* its new objects come off rewrite_pending first */
	if (ok) {
		err = dct_blds_off(mos, wpend, &rw->rw_blds, tx);
		ok = err == 0;
		if (err == EAGAIN)
			err = 0;
	}
	if (!ok && err != 0) {
		zfs_dbgmsg("clonedup: %s: a base rewrite cannot read "
		    "the table, error %d, and was dropped",
		    spa_name(dp->dp_spa), err);
		goto out;
	}
	if (!ok) {
		zfs_dbgmsg("clonedup: %s: a base rewrite found the "
		    "table changed, and was dropped",
		    spa_name(dp->dp_spa));
		goto out;
	}
	VERIFY0(zap_remove(mos, robj, name, tx));
	for (int s = 0; s < DCT_NSUB; s++) {
		ent[s] -= MIN(ent[s], o->dcr_entries[s]);
		for (uint_t c = 0; c < rw->rw_n; c++)
			ent[s] += rw->rw_ents[c][s];
	}
	for (uint_t c = 0; c < rw->rw_n; c++) {
		dsl_clonedup_range_t nr;

		memset(&nr, 0, sizeof (nr));
		nr.dcr_lo = o->dcr_lo;
		if (c > 0) {
			nr.dcr_lo |= (uint64_t)c <<
			    (64 - rw->rw_bits);
		}
		nr.dcr_bits = rw->rw_bits;
		nr.dcr_rehome = rw->rw_rehome[c];
		for (int s = 0; s < DCT_NSUB; s++) {
			VERIFY(dct_lins_level(rw->rw_bld[c][s],
			    &nr.dcr_lv[s][DCT_BASE]));
			nr.dcr_entries[s] = rw->rw_ents[c][s];
		}
		if (nr.dcr_entries[DCT_SHARED] +
		    nr.dcr_entries[DCT_UNSHARED] == 0)
			continue;
		dct_range_name(nr.dcr_lo, name, sizeof (name));
		VERIFY0(zap_update(mos, robj, name, sizeof (uint64_t),
		    DCT_RANGE_WORDS, &nr, tx));
		nnew++;
	}
	dct_rgen_bump(tb);
	gen = dct_gen_bump(tb, mos, root, gen, tx);
	dct_range_retire(mos, freeing, o, -1, gen, tx);
	mutex_enter(&tb->dtb_lock);
	tb->dtb_freeing = B_TRUE;
	mutex_exit(&tb->dtb_lock);
	dct_entries_set(mos, root, ent, tx);
	DCL_BUMP(dcl, DCK_TABLE_REWRITES, 1);
	zfs_dbgmsg("clonedup: %s: the zthr rewrote the base of range "
	    "%016llx/%llu into %u ranges", spa_name(dp->dp_spa),
	    (u_longlong_t)o->dcr_lo, (u_longlong_t)o->dcr_bits, nnew);
	dct_sync_time(dcl, start);
out:
	dct_ranges_exit(dcl);
	dct_rw_free(rw);
}

/*
 * The zthr's merges of the log.  A receive merges only within its
 * budget, and never to make a place for its batch.  It adds its batch
 * past DCT_LOG_SOFT, up to DCT_LOG_SLOTS, and wakes the zthr.  A
 * merge is due only once a sub-table's log on disk holds more than
 * DCT_LOG_SOFT batches, as the zthr can join only batches whose
 * installs have run.  When only installs in flight would take it
 * past, the zthr dispatches nothing and looks again once the open txg
 * has synced.  The zthr joins adjacent batches, the pair with the
 * fewest entries first, until each sub-table's log, with the batches
 * of installs in flight, holds DCT_LOG_SOFT or fewer.  It writes at
 * zfs_clonedup_table_txg_bytes a txg, over as many txgs as that
 * takes, and yields and stops as the base rewrite does.  A merged
 * batch takes the newer number of its pair and records the cursor
 * its merge read, so it reads as the pair did however the cursor
 * moves after.
 *
 * From the zthr's decision to merge until its install has run, a
 * receive neither merges nor folds.  The zthr reads the log once the
 * receive that may do either has handed its install and no install
 * that drops a batch is in flight, so no install of a receive's needs
 * a batch the zthr took out.  The zthr's install goes in only while
 * no batch has left the log since its view, as the end of a run may
 * retire some.  Of a stopped merge only the objects on
 * rewrite_pending stay, and the next merge or rewrite, the end of a
 * run or an import frees them, see dsl_clonedup_table_bg_clean().
 * A merge that fails otherwise, its view, its writes or its install,
 * bumps dtb_merge_fail, so a receive that waits for a place drops
 * its batch, and is tried again once the open txg has synced.  One
 * that meets a block that does not read stops there, leaves its
 * pair in the log and is not tried again until the hold clears, see
 * dct_bg_hold().
 */
static boolean_t
dct_lm_stop(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	spa_t *spa = dcl->dcl_dp->dp_spa;

	return (dct_rw_stop(dcl, zthr) || spa_suspended(spa) ||
	    spa_shutting_down(spa));
}

void
dsl_clonedup_table_log_merge(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_pool_t *dp = dcl->dcl_dp;
	spa_t *spa = dp->dp_spa;
	uint64_t nadd[DCT_NSUB];
	boolean_t handed = B_FALSE;
	boolean_t prepped = B_FALSE;
	boolean_t over = B_FALSE;
	boolean_t later = B_FALSE;
	boolean_t failed;
	boolean_t stop;
	boolean_t dmg;
	dct_lins_t *li;
	dct_app_t *a;
	uint64_t txg = 0;
	int err = 0;

	if (!dct_merge_due(tb, spa))
		return;

	/* the last merge's install has run */
	mutex_enter(&tb->dtb_lock);
	while (tb->dtb_merging) {
		mutex_exit(&tb->dtb_lock);
		if (dct_lm_stop(dcl, zthr))
			return;
		mutex_enter(&tb->dtb_lock);
		if (tb->dtb_merging) {
			(void) cv_timedwait(&tb->dtb_cv,
			    &tb->dtb_lock,
			    ddi_get_lbolt() + MSEC_TO_TICK(100));
		}
	}
	/* receives stop merging and folding, and those that do end */
	tb->dtb_merging = B_TRUE;
	while (tb->dtb_app_srights || tb->dtb_app_spend != 0) {
		mutex_exit(&tb->dtb_lock);
		stop = dct_lm_stop(dcl, zthr);
		mutex_enter(&tb->dtb_lock);
		if (stop) {
			tb->dtb_merging = B_FALSE;
			cv_broadcast(&tb->dtb_cv);
			mutex_exit(&tb->dtb_lock);
			return;
		}
		if (tb->dtb_app_srights || tb->dtb_app_spend != 0) {
			(void) cv_timedwait(&tb->dtb_cv,
			    &tb->dtb_lock,
			    ddi_get_lbolt() + MSEC_TO_TICK(100));
		}
	}
	/* a log past DCT_LOG_SOFT from here on sets it again */
	atomic_store_32(&tb->dtb_merge, 0);
	for (int s = 0; s < DCT_NSUB; s++)
		nadd[s] = tb->dtb_app_nadd[s];
	mutex_exit(&tb->dtb_lock);

	a = kmem_zalloc(sizeof (*a), KM_SLEEP);
	a->a_dcl = dcl;
	a->a_rs.trs_ext = B_TRUE;
	a->a_policy = dct_policy(spa->spa_clonedup_table);
	a->a_w.w_dcl = dcl;
	a->a_w.w_zthr = zthr;
	a->a_w.w_recv = B_TRUE;
	a->a_w.w_bg = B_TRUE;
	list_create(&a->a_w.w_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	err = dsl_clonedup_tview_open(dcl, &a->a_v);
	/* due on what is on disk, and later on what is in flight */
	for (int s = 0; err == 0 && s < DCT_NSUB; s++) {
		if (a->a_v->v_nlog[s] > DCT_LOG_SOFT)
			over = B_TRUE;
		else if (a->a_v->v_nlog[s] + nadd[s] > DCT_LOG_SOFT)
			later = B_TRUE;
	}
	if (err != 0 || !over)
		goto out;
	/* look again once this merge is in, or starts over */
	atomic_store_32(&tb->dtb_merge, 1);
	later = B_FALSE;
	li = a->a_li = dct_lins_new(dcl);
	li->li_bg = B_TRUE;
	li->li_epoch = a->a_w.w_epoch = a->a_v->v_epoch;
	li->li_lgen = a->a_v->v_lgen;
	li->li_vfkey = a->a_fkey = a->a_v->v_fkey;
	li->li_vfepoch = a->a_fepoch = a->a_v->v_fepoch;
	a->a_budget = UINT64_MAX;
	dct_wlimits(&a->a_w, a->a_policy);
	for (int s = 0; s < DCT_NSUB; s++) {
		a->a_nlog[s] = a->a_v->v_nlog[s];
		memcpy(a->a_log[s], a->a_v->v_log[s],
		    a->a_nlog[s] * sizeof (dsl_clonedup_tbatch_t));
	}
	for (int s = 0; s < DCT_NSUB && a->a_w.w_err == 0; s++) {
		while (a->a_nlog[s] + nadd[s] > DCT_LOG_SOFT &&
		    li->li_ndrop + 2 <= DCT_LDROP &&
		    li->li_nadd < ARRAY_SIZE(li->li_add)) {
			int i = dct_app_pair(a, s, B_TRUE);

			if (i < 0)
				break;
			/* the prep goes to sync before any chunk */
			if (!prepped) {
				prepped = B_TRUE;
				a->a_w.w_err = dct_prep_hand(dcl,
				    dct_rw_prep_sync, a->a_w.w_epoch);
			}
			if (a->a_w.w_err != 0 ||
			    dct_app_merge(a, s, i) != 0)
				break;
		}
	}
	/* no pair: as a failure, so no receive waits on it */
	if (!prepped)
		a->a_w.w_err = SET_ERROR(EAGAIN);
	dct_push(&a->a_w);
	if (a->a_w.w_err == 0 && li->li_merges > 0) {
		/* the install's sync task frees li and gives back */
		list_move_tail(&li->li_blds, &a->a_w.w_blds);
		a->a_li = NULL;
		a->a_w.w_err = dct_dispatch(dp, dct_lins_sync, li,
		    &txg);
		handed = a->a_w.w_err == 0;
		if (!handed) {
			dct_lins_release(li);
			dct_lins_free(li);
		}
	}
	err = a->a_w.w_err;
out:
	if (a->a_li != NULL)
		dct_lins_free(a->a_li);
	dct_bld_free_all(&a->a_w);
	dsl_clonedup_tview_close(a->a_v);
	dct_app_maps_free(a);
	dmg = err != 0 && dct_rs_bad(&a->a_rs);
	kmem_free(a, sizeof (*a));
	failed = err != 0 && err != EINTR && err != ESHUTDOWN;
	/* set before the waiting receives look */
	if (failed && dmg)
		dct_bg_hold(dcl, "a merge of the log");
	mutex_enter(&tb->dtb_lock);
	if (!handed)
		tb->dtb_merging = B_FALSE;
	/* a receive that waits for a place stops waiting */
	if (failed)
		tb->dtb_merge_fail++;
	cv_broadcast(&tb->dtb_cv);
	mutex_exit(&tb->dtb_lock);
	/* no table, or one being discarded, has no log to merge */
	if (failed && err != ENOENT) {
		later = B_TRUE;
		/* it tries again each txg, so an error logs once */
		if (tb->dtb_merge_err != err) {
			zfs_dbgmsg("clonedup: %s: a merge of the log "
			    "failed, error %d", spa_name(spa), err);
		}
		tb->dtb_merge_err = err;
	} else {
		tb->dtb_merge_err = 0;
	}
	/* when the zthr looks again, see dct_merge_due() */
	if (handed) {
		tb->dtb_merge_txg = txg;
	} else if (later) {
		tb->dtb_merge_txg =
		    atomic_load_64(&dp->dp_tx.tx_open_txg);
		atomic_store_32(&tb->dtb_merge, 1);
	}
}

typedef struct dct_rwrd {
	dsl_clonedup_trs_t rr_rs;
	dct_cur_t	rr_cu;
	dct_kv_t	rr_kv;
} dct_rwrd_t;

/*
 * Rewrite the base of the next record that waits, if any.  A run that
 * needs the thread, a cancel or a stop of the pool ends the rewrite
 * and leaves the flag set, so it starts over once the thread is free
 * again.  A rewrite that fails moves on past its record and clears
 * the flag, and the next receive that finds the record waiting sets
 * it again.  One that meets a block that does not read stops there
 * and installs nothing, and no rewrite runs until the hold clears,
 * see dct_bg_hold().
 */
void
dsl_clonedup_table_rewrite(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_pool_t *dp = dcl->dcl_dp;
	spa_t *spa = dp->dp_spa;
	dsl_clonedup_tview_t *v = NULL;
	const dsl_clonedup_range_t *r;
	dct_rwrd_t *rr;
	dct_writer_t w;
	dct_prep_t *pr;
	dct_rw_t *rw;
	uint8_t *dead = NULL;
	uint64_t ndead = 0;
	uint64_t total = 0;
	uint64_t target;
	uint64_t policy;
	uint64_t txg;
	uint_t split = 0;
	boolean_t handed = B_FALSE;
	boolean_t dmg;
	int err;

	if (dct_bg_held(tb))
		return;
	/* an install in flight holds the right to the records */
	for (;;) {
		if (dct_rw_stop(dcl, zthr) || spa_suspended(spa) ||
		    spa_shutting_down(spa))
			return;
		if (dct_ranges_enter(dcl, NULL, B_FALSE))
			break;
		mutex_enter(&tb->dtb_lock);
		(void) cv_timedwait(&tb->dtb_cv, &tb->dtb_lock,
		    ddi_get_lbolt() + MSEC_TO_TICK(100));
		mutex_exit(&tb->dtb_lock);
	}
	/* a record that waits from here on sets the flag again */
	atomic_store_32(&tb->dtb_rewrite, 0);
	if (dsl_clonedup_tview_open(dcl, &v) != 0) {
		dct_ranges_exit(dcl);
		return;
	}
	r = dct_rw_find(v, tb->dtb_rewrite_key);
	if (r == NULL) {
		dsl_clonedup_tview_close(v);
		dct_ranges_exit(dcl);
		return;
	}
	atomic_store_32(&tb->dtb_rewrite, 1);

	policy = dct_policy(spa->spa_clonedup_table);
	rw = kmem_zalloc(sizeof (*rw), KM_SLEEP);
	rw->rw_dcl = dcl;
	rw->rw_epoch = v->v_epoch;
	rw->rw_rgen = v->v_rgen;
	rw->rw_old = *r;
	list_create(&rw->rw_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	memset(&w, 0, sizeof (w));
	w.w_dcl = dcl;
	w.w_zthr = zthr;
	w.w_recv = B_TRUE;
	w.w_bg = B_TRUE;
	w.w_epoch = v->v_epoch;
	list_create(&w.w_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	dct_wlimits(&w, policy);

	/* the split leaves each record what one txg takes */
	for (int s = 0; s < DCT_NSUB; s++) {
		for (int l = 0; l < DCT_NLEVEL; l++)
			total += r->dcr_lv[s][l].dtv_count;
	}
	target = dct_rec_target(&w);
	while (split < DCT_RW_SHIFT && r->dcr_bits + split < 64 &&
	    (total >> split) > target)
		split++;
	rw->rw_n = 1U << split;
	rw->rw_bits = r->dcr_bits + split;
	zfs_dbgmsg("clonedup: %s: the zthr rewrites the base of "
	    "range %016llx/%llu, %llu entries, into %u ranges",
	    spa_name(spa), (u_longlong_t)r->dcr_lo,
	    (u_longlong_t)r->dcr_bits, (u_longlong_t)total,
	    rw->rw_n);

	pr = kmem_zalloc(sizeof (*pr), KM_SLEEP);
	pr->pr_dcl = dcl;
	pr->pr_epoch = w.w_epoch;
	err = dct_dispatch(dp, dct_rw_prep_sync, pr, &txg);
	if (err != 0) {
		kmem_free(pr, sizeof (*pr));
		w.w_err = err;
	}
	if (w.w_err == 0)
		w.w_err = dct_dead_map(dp, v, &dead, &ndead);
	rr = kmem_zalloc(sizeof (*rr), KM_SLEEP);
	rr->rr_rs.trs_ext = B_TRUE;
	for (int s = 0; s < DCT_NSUB && w.w_err == 0; s++) {
		uint64_t n = 0;
		dct_cur_t *cu = &rr->rr_cu;
		dct_kv_t *kv = &rr->rr_kv;

		dct_cur_init(cu, dcl, &rr->rr_rs, s, &rw->rw_old, 1,
		    B_TRUE);
		while (w.w_err == 0 && dct_cur_next(cu, kv)) {
			uint64_t key = DCT_KEY(&kv->kv_fin);
			uint64_t lin = DCT_LINEAGE(&kv->kv_fin);
			uint_t c = split == 0 ? 0 : (uint_t)((key >>
			    (64 - rw->rw_bits)) & (rw->rw_n - 1));

			/* it stops at the first block it passes */
			if (dct_rs_bad(&rr->rr_rs)) {
				w.w_err = SET_ERROR(EIO);
				break;
			}
			if ((++n & 1023) == 0 && dct_wstop(&w)) {
				w.w_err = SET_ERROR(EINTR);
				break;
			}
			if (!kv->kv_fin_ok || (lin < ndead &&
			    dead[lin]))
				continue;
			if (rw->rw_bld[c][s] == NULL) {
				rw->rw_bld[c][s] = dct_bld_new(&w,
				    policy);
			}
			dct_bld_put(&w, rw->rw_bld[c][s],
			    &kv->kv_fin);
			rw->rw_ents[c][s]++;
			if (kv->kv_fin.dte_w[2] & DCT_W2_REHOME)
				rw->rw_rehome[c]++;
		}
		dct_cur_fini(cu);
		/* the old record stays rather than lose entries */
		if (w.w_err == 0 && dct_rs_bad(&rr->rr_rs))
			w.w_err = SET_ERROR(EIO);
	}
	dmg = dct_rs_bad(&rr->rr_rs);
	kmem_free(rr, sizeof (*rr));
	for (uint_t c = 0; c < rw->rw_n && w.w_err == 0; c++) {
		for (int s = 0; s < DCT_NSUB; s++) {
			if (rw->rw_bld[c][s] != NULL)
				dct_bld_finish(&w, rw->rw_bld[c][s]);
		}
	}
	dct_push(&w);
	if (w.w_err == 0) {
		/* the install's sync task frees rw and gives back */
		list_move_tail(&rw->rw_blds, &w.w_blds);
		w.w_err = dct_dispatch(dp, dct_rw_sync, rw, &txg);
		handed = w.w_err == 0;
	}
	err = w.w_err;
	dct_bld_free_all(&w);
	if (!handed) {
		dct_rw_free(rw);
		dct_ranges_exit(dcl);
	}
	if (dead != NULL)
		vmem_free(dead, ndead);
	if (err == 0 || (err != EINTR && err != ESHUTDOWN)) {
		/* the next look starts past this record */
		tb->dtb_rewrite_key = dct_hi(r->dcr_lo,
		    r->dcr_bits) + 1;
	}
	if (err != 0 && err != EINTR && err != ESHUTDOWN) {
		atomic_store_32(&tb->dtb_rewrite, 0);
		zfs_dbgmsg("clonedup: %s: a base rewrite failed, "
		    "error %d", spa_name(spa), err);
		if (dmg)
			dct_bg_hold(dcl, "a base rewrite");
	}
	dsl_clonedup_tview_close(v);
}

/*
 * Run control, from dsl_clonedup.c.
 */
/*
 * The zthr's spill work, or its LOAD, LOOKUP, TABLE, prune, MERGE or
 * spill walk work.  Work that a suspended pool stopped waits here for
 * zpool clear, see dct_nap().  A run that ends meanwhile leaves its
 * state to be freed here, see dsl_clonedup_table_run_end().
 */
void
dsl_clonedup_table_zthr(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	uint64_t phase;
	uint64_t txg = 0;
	boolean_t orphan;
	boolean_t spill;
	boolean_t dry;

	mutex_enter(&dcl->dcl_lock);
	if (!tw->tw_active) {
		tw->tw_done = B_TRUE;
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	tw->tw_busy = B_TRUE;
	phase = dcl->dcl_phys.dclp_phase;
	spill = dct_srt_wants(dcl);
	mutex_exit(&dcl->dcl_lock);

	if (spill)
		dct_srt_work(dcl, zthr);
	else if (phase == POOL_CLONEDUP_LOAD)
		dct_load(dcl, zthr);
	else if (phase == POOL_CLONEDUP_LOOKUP)
		dct_lookup(dcl, zthr);
	else if (phase == POOL_CLONEDUP_TABLE)
		dct_table(dcl, zthr);
	else if (phase == POOL_CLONEDUP_PRUNE)
		dct_prune_prep(dcl, zthr);
	else if (phase == POOL_CLONEDUP_MATCH)
		dct_ride_prep(dcl, zthr);
	else if (phase == POOL_CLONEDUP_MERGE)
		dct_merge(dcl, zthr);
	dct_nap(dcl, zthr);

	/* the flags say the state is in use until it is freed */
	mutex_enter(&dcl->dcl_lock);
	orphan = tw->tw_orphan;
	if (!orphan)
		tw->tw_busy = B_FALSE;
	mutex_exit(&dcl->dcl_lock);
	if (!orphan)
		return;
	if (zfs_clonedup_table_delay_ms != 0) {
		zfs_dbgmsg("clonedup: %s: the zthr waits before it "
		    "frees an ended run's table state",
		    spa_name(dcl->dcl_dp->dp_spa));
	}
	for (uint_t ms = 0; ms < zfs_clonedup_table_delay_ms &&
	    !dct_cancelled(zthr); ms += 10)
		delay(MAX(1, MSEC_TO_TICK(10)));
	dry = tw->tw_dry;
	dct_run_clear(dcl);
	/* what run end left: the spill, a stopped write's objects */
	if (!dry) {
		(void) dct_dispatch(dcl->dcl_dp, dct_cleanup_sync,
		    dcl, &txg);
	}
	mutex_enter(&dcl->dcl_lock);
	tw->tw_busy = B_FALSE;
	tw->tw_orphan = B_FALSE;
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Whether the zthr has spill work, in any phase, or LOAD, LOOKUP,
 * TABLE, prune, MERGE or spill walk work.  dcl_lock is held.
 */
boolean_t
dsl_clonedup_table_work(dsl_clonedup_t *dcl)
{
	uint64_t phase = dcl->dcl_phys.dclp_phase;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	return (dct_srt_wants(dcl) || (dcl->dcl_tbl != NULL &&
	    !dct_tw(dcl)->tw_done && (phase == POOL_CLONEDUP_LOAD ||
	    phase == POOL_CLONEDUP_LOOKUP ||
	    phase == POOL_CLONEDUP_TABLE ||
	    phase == POOL_CLONEDUP_PRUNE ||
	    phase == POOL_CLONEDUP_MERGE ||
	    (phase == POOL_CLONEDUP_MATCH && dcl->dcl_spill_prep))));
}

/*
 * A start that waits for the zthr holds LOAD, see run_start.  A
 * phase after a walk that spilled waits until its runs are on disk.
 */
boolean_t
dsl_clonedup_table_done(dsl_clonedup_t *dcl)
{
	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	return (dcl->dcl_tbl == NULL || (dct_tw(dcl)->tw_done &&
	    !dct_tw(dcl)->tw_busy && !dct_tw(dcl)->tw_defer &&
	    !dct_srt_wants(dcl)));
}

boolean_t
dsl_clonedup_table_active(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;

	if (dcl->dcl_tbl == NULL)
		return (B_FALSE);
	tw = dct_tw(dcl);
	return (tw->tw_active && tw->tw_epoch ==
	    dcl->dcl_tbl->dtb_epoch);
}

boolean_t
dsl_clonedup_table_walks(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_active(dcl) &&
	    dct_tw(dcl)->tw_walks);
}

boolean_t
dsl_clonedup_table_seeding(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_active(dcl) &&
	    dct_tw(dcl)->tw_seed);
}

/* Whether the run matches as scope dups does: dups, or a fill due. */
boolean_t
dsl_clonedup_table_dups(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_active(dcl) &&
	    (!dct_tw(dcl)->tw_all || dct_tw(dcl)->tw_fill));
}

/* Whether the run fills scope all, which a prune of it does. */
boolean_t
dsl_clonedup_table_filling(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_active(dcl) &&
	    dct_tw(dcl)->tw_fill);
}

/*
 * What a table run's index leaves for the readers, the queue and the
 * builders of the table's phases.
 */
uint64_t
dsl_clonedup_table_reserve(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_active(dcl) ? DCT_IO_RESERVE : 0);
}

boolean_t
dsl_clonedup_table_count_next(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;

	if (dcl->dcl_tbl == NULL)
		return (B_FALSE);
	tw = dct_tw(dcl);
	if (!tw->tw_count_next)
		return (B_FALSE);
	tw->tw_count_next = B_FALSE;
	return (B_TRUE);
}

/*
 * The run cut a walk or a LOOKUP to count, see dsl_clonedup_cuts():
 * LOAD for the count, which allocates the counting filter.
 * dcl_lock is held.
 */
void
dsl_clonedup_table_count_start(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_tbl == NULL)
		return;
	tw = dct_tw(dcl);
	tw->tw_count_next = B_TRUE;
	tw->tw_done = B_FALSE;
}

/*
 * The txg the partition's index walk starts at: the run's window for
 * the table, lowered to the index_from of every live lineage that
 * has one and that LOAD did not leave out, or 0 while the run seeds.
 */
uint64_t
dsl_clonedup_table_floor(dsl_clonedup_t *dcl)
{
	uint64_t floor = dcl->dcl_phys.dclp_min_txg;
	dsl_clonedup_tw_t *tw;

	if (!dsl_clonedup_table_active(dcl))
		return (floor);
	tw = dct_tw(dcl);
	if (tw->tw_seed)
		return (0);
	floor = tw->tw_from;
	for (uint64_t i = 0; i < tw->tw_nlin; i++) {
		const dsl_clonedup_tlin_phys_t *ph =
		    &tw->tw_lin[i]->dln_phys;

		if ((ph->dlp_flags & (DLP_F_FROM | DLP_F_DEAD)) ==
		    DLP_F_FROM &&
		    !(tw->tw_lin[i]->dln_run & DLN_LEFT_OUT))
			floor = MIN(floor, ph->dlp_from);
	}
	return (floor);
}

void
dsl_clonedup_table_walk_start(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;

	if (!dsl_clonedup_table_walks(dcl))
		return;
	tw = dct_tw(dcl);
	tw->tw_walking = B_TRUE;
	DCL_BUMP(dcl, DCK_TABLE_WALKS, 1);
}

void
dsl_clonedup_table_walk_end(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;

	if (dcl->dcl_tbl == NULL || !dct_tw(dcl)->tw_active)
		return;
	tw = dct_tw(dcl);
	tw->tw_walking = B_FALSE;
}

/*
 * Whether the walk in progress is the partition's table walk, or a
 * walk that prunes.  Both enter clonedup=off datasets.
 */
boolean_t
dsl_clonedup_table_walking(dsl_clonedup_t *dcl)
{
	return (dcl != NULL && dsl_clonedup_table_active(dcl) &&
	    (dct_tw(dcl)->tw_walking || dct_tw(dcl)->tw_pruning));
}

/* A new phase for the zthr.  dcl_lock is held. */
void
dsl_clonedup_table_part_reset(dsl_clonedup_t *dcl)
{
	if (dcl->dcl_tbl == NULL)
		return;
	dct_tw(dcl)->tw_done = B_FALSE;
}

/*
 * Where partition part of 1 << shift starts, counted in partitions of
 * the finest split, so a split of the partition does not move it.
 */
static uint64_t
dct_part_pos(uint64_t part, uint64_t shift)
{
	return (part << (DCL_MAX_PARTITION_SHIFT - shift));
}

/*
 * A partition's TABLE phase has ended, in syncing context, in the
 * txg that moves the run on.  Once the run has written this
 * partition and each one before it, seed_pos moves past it.  A
 * partition the run leaves out in any way, or ends here with a root
 * it cannot read, leaves seed_pos behind for the rest of the run, so
 * a restart after an import sees the gap.
 */
void
dsl_clonedup_table_part_end(dsl_clonedup_t *dcl, uint64_t part,
    uint64_t shift, dmu_tx_t *tx)
{
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t run = dcl->dcl_phys.dclp_max_txg;
	uint64_t root;
	int err = 0;

	if (dcl->dcl_tbl == NULL || !dct_tw(dcl)->tw_seed_ok ||
	    run == 0 || dct_root_v(dcl, mos, &root) != 0 ||
	    dct_get(mos, root, DCT_ROOT_SEEDRUN, &err) != run ||
	    dct_get(mos, root, DCT_ROOT_SEEDPOS, &err) !=
	    dct_part_pos(part, shift) || err != 0)
		return;
	dct_set(mos, root, DCT_ROOT_SEEDPOS, dct_part_pos(part + 1,
	    shift), tx);
}

/*
 * The scan enters a dataset.  Record whether the run leaves its
 * lineage out, as clonedup=off or inconsistent, and work out the
 * window the run indexes it from.  A lineage LOAD left out of the
 * floor is left out here too, whatever its head says by then, so run
 * end keeps its index_from.  tw_dslin keeps the dataset's lineage.
 */
void
dsl_clonedup_table_ds(dsl_clonedup_t *dcl, dsl_dataset_t *ds,
    uint64_t mode)
{
	dsl_clonedup_tw_t *tw;
	dsl_clonedup_tlin_t *l = NULL;
	boolean_t skipped;
	uint64_t lin;
	uint64_t cut;

	if (dcl->dcl_tbl == NULL || !dct_tw(dcl)->tw_active)
		return;
	tw = dct_tw(dcl);
	tw->tw_cut_valid = B_FALSE;
	tw->tw_ds_lin = UINT64_MAX;
	/* sends and receives refuse it as a source, see dch_step1 */
	tw->tw_ds_off = mode == ZFS_CLONEDUP_OFF;
	if (!dsl_clonedup_table_active(dcl) || !tw->tw_started)
		return;
	skipped = mode == ZFS_CLONEDUP_OFF ||
	    (dsl_dataset_phys(ds)->ds_flags & DS_FLAG_INCONSISTENT) !=
	    0;
	lin = dct_lin_of_ds(dcl, ds, NULL);
	if (lin != UINT64_MAX) {
		l = tw->tw_lin[lin];
		if (!tw->tw_seed && (l->dln_run & DLN_LEFT_OUT))
			skipped = B_TRUE;
		l->dln_run |= DLN_VISITED;
		if (skipped)
			l->dln_run |= DLN_SKIPPED;
	}
	tw->tw_ds_lin = lin;
	dct_dslin_note(dcl, ds->ds_object, lin);
	cut = tw->tw_from;
	if (tw->tw_seed)
		cut = 0;
	else if (l != NULL && !skipped &&
	    (l->dln_phys.dlp_flags & DLP_F_FROM) &&
	    l->dln_phys.dlp_from < cut)
		cut = l->dln_phys.dlp_from;
	tw->tw_cut = cut;
	tw->tw_cut_valid = B_TRUE;
}

/* The txg a block must be born after to be new in this dataset. */
uint64_t
dsl_clonedup_table_cut(dsl_clonedup_t *dcl)
{
	if (dcl->dcl_tbl != NULL && dct_tw(dcl)->tw_active &&
	    dct_tw(dcl)->tw_cut_valid && dcl->dcl_recv_os == NULL)
		return (dct_tw(dcl)->tw_cut);
	return (dcl->dcl_phys.dclp_min_txg);
}

/*
 * The txg a table run's INDEX or COUNT walk reads the dataset it
 * entered above: its cut.  0 for any other walk, which reads from
 * where the scan's queue says.
 */
uint64_t
dsl_clonedup_table_start(dsl_clonedup_t *dcl)
{
	uint64_t phase;

	if (dcl == NULL || dcl->dcl_tbl == NULL ||
	    !dsl_clonedup_table_active(dcl) ||
	    !dct_tw(dcl)->tw_cut_valid)
		return (0);
	phase = dcl->dcl_phys.dclp_phase;
	if (phase != POOL_CLONEDUP_INDEX &&
	    phase != POOL_CLONEDUP_COUNT)
		return (0);
	return (dct_tw(dcl)->tw_cut);
}

/*
 * n is final, so the run decides whether the prune is due: the churn
 * and the takeover list's bytes reach prune_pct percent of the larger
 * of prune_alloc and A less n, prune_due is set, or a fill is
 * pending.  A run at A 0 skips the churn test.  A due
 * prune goes in the root in this txg, so one that waits, fails or is
 * cut short is due in the next run too.  One without room waits,
 * counted in table_prunes_deferred, see dct_prune_room().  A restart
 * whose n is final keeps the decision and tests the room again, see
 * dct_load_restart().  In syncing context.
 */
void
dsl_clonedup_table_due(dsl_clonedup_t *dcl, dmu_tx_t *tx)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t a = p->dclp_alloc;
	uint64_t n = p->dclp_new_bytes;
	uint64_t pct = zfs_clonedup_table_prune_pct;
	dsl_clonedup_tprune_t *pr;
	dsl_clonedup_tw_t *tw;
	uint64_t churn;
	uint64_t base;
	uint64_t c;
	uint64_t lim;
	uint64_t root;
	boolean_t due;
	boolean_t room;
	int err = 0;

	if (!dsl_clonedup_table_walks(dcl) ||
	    !dct_tw(dcl)->tw_started)
		return;
	tw = dct_tw(dcl);
	pr = &tw->tw_pr;
	churn = dct_churn(dcl);
	base = MAX(pr->dpr_prune_alloc, a > n ? a - n : 0);
	/* both sides stop at UINT64_MAX rather than wrap */
	c = churn + MIN(pr->dpr_tko_bytes, UINT64_MAX - churn);
	c = c > UINT64_MAX / 100 ? UINT64_MAX : c * 100;
	lim = pct != 0 && base > UINT64_MAX / pct ? UINT64_MAX :
	    pct * base;
	due = pr->dpr_prune_due != 0 || tw->tw_fill || (a != 0 &&
	    c >= lim);
	zfs_dbgmsg("clonedup: %s: churn %llu and takeover %llu bytes "
	    "against %llu, a fill %s, the prune is %s",
	    spa_name(dcl->dcl_dp->dp_spa), (u_longlong_t)churn,
	    (u_longlong_t)pr->dpr_tko_bytes, (u_longlong_t)base,
	    tw->tw_fill ? "pending" : "not pending",
	    due ? "due" : "not due");
	if (!due)
		return;
	/* a room test that cannot read the table finds no room */
	(void) dct_prune_room(dcl, &room);
	if (!room) {
		DCL_BUMP(dcl, DCK_TABLE_PRUNES_DEFERRED, 1);
		zfs_dbgmsg("clonedup: %s: the prune waits for room",
		    spa_name(dcl->dcl_dp->dp_spa));
	}
	mutex_enter(&dcl->dcl_lock);
	p->dclp_tflags |= DCLP_TF_DUE;
	tw->tw_prune_room = room;
	mutex_exit(&dcl->dcl_lock);
	if (dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_DISCARD, &err) == 0 &&
	    err == 0)
		dct_set(mos, root, DCT_ROOT_PRUNE_DUE, 1, tx);
}

/*
 * The prune and churn record at the end of a complete run that sets
 * last_txg, in syncing context.  end_txg is this txg.  -f and the
 * first fill write the whole record and clear prune_due, and so does
 * a run whose MERGE installed every range, which leaves no damaged
 * block in the table.  Those let the merges, folds and rewrites that
 * damage held go on, see dct_bg_hold().  A default run whose n is
 * final and whose A is not 0 writes its churn, its baseline and
 * whether it found the prune due, met damage or found them held.
 * table_churn shows the churn written.
 */
static void
dct_pr_write(dsl_clonedup_t *dcl, uint64_t root, dmu_tx_t *tx)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	const dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t a = p->dclp_alloc;
	uint64_t f = p->dclp_freed_dsize;
	uint64_t churn = 0;

	dct_set(mos, root, DCT_ROOT_END_TXG, dmu_tx_get_txg(tx), tx);
	if (dct_fill_run(dcl) ||
	    (p->dclp_tflags & DCLP_TF_MERGED)) {
		dct_set(mos, root, DCT_ROOT_PRUNE_TXG,
		    p->dclp_max_txg, tx);
		dct_set(mos, root, DCT_ROOT_PRUNE_ALLOC,
		    a > f ? a - f : 0, tx);
		dct_set(mos, root, DCT_ROOT_PRUNE_DUE, 0, tx);
		/* the table is new, so the zthr's work goes on */
		if (atomic_cas_32(&tb->dtb_bg_hold, 1, 0) == 1) {
			atomic_store_32(&tb->dtb_merge, 1);
			atomic_store_32(&tb->dtb_rewrite, 1);
		}
	} else if (tw->tw_walks && a != 0 &&
	    (p->dclp_tflags & DCLP_TF_NFINAL)) {
		churn = dct_churn(dcl);
		dct_set(mos, root, DCT_ROOT_PRUNE_ALLOC,
		    tw->tw_pr.dpr_prune_alloc, tx);
		dct_set(mos, root, DCT_ROOT_PRUNE_DUE,
		    (p->dclp_tflags & DCLP_TF_DUE) ||
		    tw->tw_damage_due || dct_bg_held(tb) ? 1 : 0, tx);
	} else {
		return;
	}
	dct_set(mos, root, DCT_ROOT_CHURN_TXG, p->dclp_max_txg, tx);
	dct_set(mos, root, DCT_ROOT_CHURN_BASE, a, tx);
	dct_set(mos, root, DCT_ROOT_CHURN_FREED, churn, tx);
	dct_set(mos, root, DCT_ROOT_CHURN_APPLY, f, tx);
	DCL_BUMP(dcl, DCK_TABLE_CHURN, (int64_t)churn -
	    (int64_t)wmsum_value(&dcl->dcl_wsums[DCK_TABLE_CHURN]));
}

/*
 * The window a run opens at.  A table that has not had a complete
 * run yet needs every block indexed, as -f does.
 */
uint64_t
dsl_clonedup_table_min_txg(dsl_pool_t *dp, uint64_t flags,
    uint64_t min_txg)
{
	spa_t *spa = dp->dp_spa;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t root = 0;
	uint64_t discard;
	uint64_t seeded;
	int err;

	if (min_txg == 0 || dp->dp_clonedup == NULL ||
	    (flags & (DSF_CLONEDUP_DRYRUN | DSF_CLONEDUP_QUICK)) ||
	    spa->spa_clonedup_table == ZPOOL_CLONEDUP_TABLE_OFF ||
	    !spa_feature_is_enabled(spa, SPA_FEATURE_CLONEDUP))
		return (min_txg);
	/* a table the run cannot keep leaves the window alone */
	err = dct_root_v(dp->dp_clonedup, mos, &root);
	if (err == ENOENT)
		return (0);
	if (err != 0)
		return (min_txg);
	discard = dct_get(mos, root, DCT_ROOT_DISCARD, &err);
	seeded = dct_get(mos, root, DCT_ROOT_SEEDED, &err);
	if (err != 0 || discard != 0)
		return (min_txg);
	return (seeded != 0 ? min_txg : 0);
}

/*
 * A discard whose last objects are stuck never ends by itself.  Once
 * only those are left, a run that keeps the table starts a new one
 * under the same root, and stuck keeps them for the next tries.  The
 * generation goes on from where it is.  Returns whether the root
 * holds a table now.
 */
static boolean_t
dct_root_reset(dsl_pool_t *dp, uint64_t root, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	uint64_t zero[DCT_NSUB] = { 0, 0 };
	const char *zaps[] = {
		DCT_ROOT_PENDING, DCT_ROOT_FREEING, DCT_ROOT_RPENDING,
		DCT_ROOT_WPENDING
	};
	uint64_t obj;
	uint64_t n;
	int err = 0;

	for (size_t i = 0; i < ARRAY_SIZE(zaps); i++) {
		obj = dct_get(mos, root, zaps[i], &err);
		if (dct_read_failed(err) || (obj != 0 &&
		    (zap_count(mos, obj, &n) != 0 || n != 0)))
			return (B_FALSE);
	}
	dct_set(mos, root, DCT_ROOT_SCOPE, 0, tx);
	dct_set(mos, root, DCT_ROOT_TXG, 0, tx);
	dct_set(mos, root, DCT_ROOT_SEEDED, 0, tx);
	dct_set(mos, root, DCT_ROOT_SEEDRUN, 0, tx);
	dct_set(mos, root, DCT_ROOT_LINEAGES, 0, tx);
	dct_entries_set(mos, root, zero, tx);
	obj = dmu_object_alloc(mos, DMU_OTN_UINT64_METADATA,
	    DCT_BLKSZ, DMU_OT_NONE, 0, tx);
	dct_set(mos, root, DCT_ROOT_DICT, obj, tx);
	obj = zap_create(mos, DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0,
	    tx);
	dct_set(mos, root, DCT_ROOT_RANGES, obj, tx);
	dct_set(mos, root, DCT_ROOT_DISCARD, 0, tx);
	dct_prune_clear(mos, root, tx);
	dct_rgen_bump(dp->dp_clonedup->dcl_tbl);
	zfs_dbgmsg("clonedup: %s: a new table, with stuck objects of "
	    "the old one left", spa_name(dp->dp_spa));
	return (B_TRUE);
}

static void
dct_run_clear(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tw_t *tw = &tb->dtb_tw;

	dct_part_free(dcl);
	dct_lin_free(dcl);
	zfs_btree_clear(&tw->tw_dslin);
	dct_srt_free(dcl);
	mutex_enter(&dcl->dcl_lock);
	zfs_btree_clear(&tw->tw_sp.dsp_objs);
	tw->tw_sp.dsp_on = B_FALSE;
	tw->tw_sp.dsp_ended = B_FALSE;
	tw->tw_sp.dsp_done = B_FALSE;
	tw->tw_sp.dsp_keep = B_FALSE;
	tw->tw_sp.dsp_leave = 0;
	tw->tw_sp.dsp_err = 0;
	tw->tw_sp.dsp_kinds = 0;
	tw->tw_sp.dsp_txg = 0;
	tw->tw_sp.dsp_bad = B_FALSE;
	tw->tw_sp.dsp_bad_hi = 0;
	tw->tw_sp.dsp_gen++;
	dct_sp_hold_set(&tw->tw_sp);
	mutex_exit(&dcl->dcl_lock);
	dct_kf_free(dcl);
	dct_tko_free(dcl);
	if (tw->tw_gen != 0)
		dct_unpin(tb, tw->tw_gen);
	tw->tw_gen = 0;
	tw->tw_seed = B_FALSE;
	memset(&tw->tw_pr, 0, sizeof (tw->tw_pr));
	tw->tw_pr_valid = B_FALSE;
	tw->tw_fill = B_FALSE;
	tw->tw_active = B_FALSE;
	tw->tw_walks = B_FALSE;
	tw->tw_fresh = B_FALSE;
	tw->tw_dry = B_FALSE;
	tw->tw_all = B_FALSE;
	tw->tw_count_next = B_FALSE;
	tw->tw_started = B_FALSE;
	tw->tw_done = B_TRUE;
	tw->tw_cut_valid = B_FALSE;
	memset(&tw->tw_rs, 0, sizeof (tw->tw_rs));
	dct_prs_reset(tw);
	tw->tw_log_ok = B_FALSE;
	tw->tw_seed_ok = B_FALSE;
	tw->tw_from = 0;
	tw->tw_unserved = 0;
	tw->tw_lk_damaged = B_FALSE;
	tw->tw_damage_due = B_FALSE;
	tw->tw_sp_match = B_FALSE;
	tw->tw_span_bad = B_FALSE;
	tw->tw_prune_room = B_FALSE;
	tw->tw_pruning = B_FALSE;
	tw->tw_prune_walked = B_FALSE;
	tw->tw_merged = B_FALSE;
	mutex_enter(&dcl->dcl_lock);
	tw->tw_mem_run = 0;
	tw->tw_mem_look = 0;
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Start a run's table work, in syncing context.  The table is made
 * here if it does not exist.  A takeover list that does not check
 * out goes, see dct_tko_check().  A change to scope dups retires the
 * unshared sub-table and the takeover list here, and objects a
 * free could not read get another try.  Returns whether the run
 * keeps the table.
 *
 * A dry run keeps only a seeded table, and only for LOOKUP, so only
 * when it has a match walk; it is never a fill run.  It writes
 * nothing here: it makes no root, checks and retires nothing, and
 * sets no seed_run or seed_pos.
 *
 * A run that replaced one whose zthr is still in LOAD or TABLE work
 * cannot clear that state yet.  It returns B_TRUE, so the run starts
 * in LOAD, and dsl_clonedup_table_pickup() starts the table once the
 * zthr has let the old state go.  LOAD waits until then.
 */
boolean_t
dsl_clonedup_table_run_start(dsl_clonedup_t *dcl, uint64_t flags,
    boolean_t count, dmu_tx_t *tx)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tw_t *tw = &tb->dtb_tw;
	dsl_pool_t *dp = dcl->dcl_dp;
	spa_t *spa = dp->dp_spa;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t prop = spa->spa_clonedup_table;
	uint64_t root = 0;
	uint64_t ent[DCT_NSUB];
	uint64_t discard;
	uint64_t gen;
	uint64_t seeded;
	uint64_t ranges;
	uint64_t scope;
	uint64_t stuck;
	uint64_t freeing;
	uint64_t logseq;
	uint64_t seedpos;
	uint64_t seedrun;
	uint64_t cur;
	boolean_t dry = (flags & DSF_CLONEDUP_DRYRUN) != 0;
	boolean_t keep;
	int err;

	ASSERT(dmu_tx_is_syncing(tx));
	keep = prop != ZPOOL_CLONEDUP_TABLE_OFF &&
	    spa_writeable(spa) &&
	    spa_feature_is_enabled(spa, SPA_FEATURE_CLONEDUP) &&
	    (!dry || (!(flags & (DSF_CLONEDUP_FULL |
	    DSF_CLONEDUP_QUICK)) && dcl->dcl_phys.dclp_min_txg != 0));
	if (!keep) {
		/* the free pass discards a table the property left */
		if (prop == ZPOOL_CLONEDUP_TABLE_OFF && !dry) {
			mutex_enter(&tb->dtb_lock);
			tb->dtb_freeing = B_TRUE;
			mutex_exit(&tb->dtb_lock);
		}
		return (B_FALSE);
	}
	mutex_enter(&dcl->dcl_lock);
	if (tw->tw_busy || tw->tw_orphan) {
		tw->tw_kept = B_TRUE;
		tw->tw_defer = keep;
		tw->tw_defer_flags = flags;
		tw->tw_defer_count = count;
		mutex_exit(&dcl->dcl_lock);
		return (keep);
	}
	tw->tw_defer = B_FALSE;
	mutex_exit(&dcl->dcl_lock);
	dct_run_clear(dcl);
	err = dct_root_v(dcl, mos, &root);
	if (dry) {
		if (err != 0)
			return (B_FALSE);
	} else if (err == EINVAL) {
		if (dct_root_old(dp, root, tx) != 0)
			return (B_FALSE);
	} else if (err == ENOENT) {
		root = dct_root_create(dp, tx);
	} else if (err != 0) {
		return (B_FALSE);
	}
	/* a key that does not read keeps no table, as above */
	err = 0;
	discard = dct_get(mos, root, DCT_ROOT_DISCARD, &err);
	gen = dct_get(mos, root, DCT_ROOT_GEN, &err);
	if (err != 0 || (dry && discard != 0))
		return (B_FALSE);
	if (!tb->dtb_gen_ok)
		dct_gen_set(tb, gen);
	if (discard != 0 && !dct_root_reset(dp, root, tx))
		return (B_FALSE);
	seeded = dct_get(mos, root, DCT_ROOT_SEEDED, &err);
	ranges = dct_get(mos, root, DCT_ROOT_RANGES, &err);
	dct_entries_get(mos, root, ent, &err);
	scope = dct_get(mos, root, DCT_ROOT_SCOPE, &err);
	stuck = dct_get(mos, root, DCT_ROOT_STUCK, &err);
	freeing = dct_get(mos, root, DCT_ROOT_FREEING, &err);
	logseq = dct_get(mos, root, DCT_ROOT_LOGSEQ, &err);
	seedpos = dct_get(mos, root, DCT_ROOT_SEEDPOS, &err);
	seedrun = dct_get(mos, root, DCT_ROOT_SEEDRUN, &err);
	cur = dct_get(mos, root, DCT_ROOT_CURRENT, &err);
	if (err != 0 || (dry && seeded == 0))
		return (B_FALSE);
	if (!dry)
		dct_tko_check(dp, root, tx);
	/* -f and the first fill write the whole record at the end */
	if (dct_fill_run(dcl))
		dct_prune_clear(mos, root, tx);

	if (!dry && !dct_scope_all(prop)) {
		dsl_clonedup_range_t *r = NULL;
		uint64_t n = 0;
		uint64_t cap = 0;

		if ((ent[DCT_UNSHARED] != 0 || scope != 0) &&
		    dct_ranges_read(dcl, ranges, &r, &n, &cap) == 0) {
			char name[24];

			gen = dct_gen_bump(tb, mos, root, gen, tx);
			for (uint64_t i = 0; i < n; i++) {
				dct_range_retire(mos, freeing, &r[i],
				    DCT_UNSHARED, gen, tx);
				memset(r[i].dcr_lv[DCT_UNSHARED], 0,
				    sizeof (dsl_clonedup_tlevel_t) *
				    DCT_NLEVEL);
				r[i].dcr_entries[DCT_UNSHARED] = 0;
				dct_range_name(r[i].dcr_lo, name,
				    sizeof (name));
				VERIFY0(zap_update(mos, ranges, name,
				    sizeof (uint64_t),
				    DCT_RANGE_WORDS, &r[i], tx));
			}
			ent[DCT_UNSHARED] = 0;
			dct_entries_set(mos, root, ent, tx);
			dct_set(mos, root, DCT_ROOT_SCOPE, 0, tx);
			dct_rgen_bump(tb);
			mutex_enter(&tb->dtb_lock);
			tb->dtb_freeing = B_TRUE;
			mutex_exit(&tb->dtb_lock);
			zfs_dbgmsg("clonedup: %s: scope dups retired "
			    "the unshared sub-table", spa_name(spa));
		}
		dct_ranges_free(r, cap);
		/* and the unshared batches receives appended */
		dct_log_retire(dcl, mos, root, UINT64_MAX,
		    DCT_UNSHARED, tx);
		/* and the takeover list, which only scope all has */
		if (zap_contains(mos, root,
		    DCT_ROOT_TAKEOVER) == 0 || zap_contains(mos, root,
		    DCT_ROOT_TAKEOVER_BYTES) == 0)
			dct_tko_drop(mos, root, tx);
	}
	if (!dry)
		dct_retire_all(dp, root, stuck, 0, tx);

	tw->tw_active = B_TRUE;
	tw->tw_kept = B_TRUE;
	tw->tw_dry = dry;
	tw->tw_logseq = logseq;
	/*
	 * A run restarted past its first partition did the earlier
	 * ones before tw_logseq was read, so it retires no batch.  It
	 * wrote each of them only if the root names it in seed_run
	 * and seed_pos is where this partition starts, see
	 * dsl_clonedup_table_part_end().  The last partition's end
	 * moves seed_pos past it one txg before the run ends, so a
	 * restart in that txg finds it at the end of the partition it
	 * does again, which it wrote too.  A dry run writes no
	 * partition, and its run end writes nothing.
	 */
	tw->tw_log_ok = !dry && dcl->dcl_phys.dclp_partition == 0;
	if (dry) {
		tw->tw_seed_ok = B_FALSE;
	} else if (dcl->dcl_phys.dclp_partition == 0) {
		tw->tw_seed_ok = B_TRUE;
		dct_set(mos, root, DCT_ROOT_SEEDRUN,
		    dcl->dcl_phys.dclp_max_txg, tx);
		dct_set(mos, root, DCT_ROOT_SEEDPOS, 0, tx);
	} else {
		uint64_t part = dcl->dcl_phys.dclp_partition;
		uint64_t shift = dcl->dcl_phys.dclp_partition_shift;

		tw->tw_seed_ok = dcl->dcl_phys.dclp_max_txg != 0 &&
		    seedrun == dcl->dcl_phys.dclp_max_txg &&
		    (seedpos == dct_part_pos(part, shift) ||
		    (part + 1 == 1ULL << shift &&
		    seedpos == dct_part_pos(part + 1, shift)));
	}
	/*
	 * Complete runs that did not write the table, such as runs
	 * while clonedup_table was off and the discard could not read
	 * the root, leave it current as of an older txg.  This run
	 * indexes it from there.
	 */
	tw->tw_from = dcl->dcl_phys.dclp_min_txg;
	if (!(flags & DSF_CLONEDUP_QUICK) && seeded != 0 &&
	    cur < tw->tw_from) {
		zfs_dbgmsg("clonedup: %s: the table is current as of "
		    "txg %llu, and the run indexes it from there",
		    spa_name(spa), (u_longlong_t)cur);
		tw->tw_from = cur;
	}
	tw->tw_walks = !(flags & DSF_CLONEDUP_QUICK);
	tw->tw_fresh = (flags & DSF_CLONEDUP_FULL) != 0;
	tw->tw_all = dct_scope_all(prop);
	tw->tw_policy = dct_policy(prop);
	mutex_enter(&tb->dtb_lock);
	tw->tw_epoch = tb->dtb_epoch;
	mutex_exit(&tb->dtb_lock);
	tw->tw_count_next = count;
	tw->tw_done = B_FALSE;
	return (B_TRUE);
}

/*
 * Start the table of a run whose start waited for the zthr, once the
 * zthr has let the old run's state go.  The scan calls this in
 * syncing context each txg it waits for LOAD.
 */
void
dsl_clonedup_table_pickup(dsl_clonedup_t *dcl, dmu_tx_t *tx)
{
	dsl_clonedup_tbl_t *tb;
	dsl_clonedup_tw_t *tw;
	dsl_pool_t *dp;
	uint64_t flags;
	boolean_t count;
	boolean_t wlock;
	boolean_t ok;

	if (dcl == NULL || (tb = dcl->dcl_tbl) == NULL)
		return;
	tw = &tb->dtb_tw;
	dp = dcl->dcl_dp;
	mutex_enter(&dcl->dcl_lock);
	if (!tw->tw_defer || tw->tw_busy || tw->tw_orphan) {
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	flags = tw->tw_defer_flags;
	count = tw->tw_defer_count;
	mutex_exit(&dcl->dcl_lock);
	/* readers read a view under the config lock, see run_end */
	wlock = !dsl_pool_config_held_writer(dp);
	if (wlock)
		rrw_enter(&dp->dp_config_rwlock, RW_WRITER, FTAG);
	ok = dsl_clonedup_table_run_start(dcl, flags, count, tx);
	if (wlock)
		rrw_exit(&dp->dp_config_rwlock, FTAG);
	zfs_dbgmsg("clonedup: %s: a run that replaced another %s the "
	    "table once its work stopped", spa_name(dp->dp_spa),
	    ok ? "keeps" : "goes without");
	if (!ok) {
		/* LOAD ends, and a counting pass still comes first */
		mutex_enter(&dcl->dcl_lock);
		tw->tw_defer = B_FALSE;
		tw->tw_count_next = count;
		tw->tw_done = B_TRUE;
		mutex_exit(&dcl->dcl_lock);
	}
}

/*
 * Retire the log batches numbered below below, of sub or of both
 * when sub is -1, in syncing context.  Every partition of a complete
 * run read them into its records.  A key that does not read retires
 * none, and a batch that does not read stays.
 */
static void
dct_log_retire(dsl_clonedup_t *dcl, objset_t *mos, uint64_t root,
    uint64_t below, int sub, dmu_tx_t *tx)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tbatch_t *batch;
	zap_cursor_t zc;
	zap_attribute_t *za;
	uint64_t gen = 0;
	uint64_t lobj;
	uint64_t cur;
	uint64_t freeing;
	char name[24];
	uint_t n;
	int err = 0;

	lobj = dct_get(mos, root, DCT_ROOT_LOG, &err);
	cur = dct_get(mos, root, DCT_ROOT_GEN, &err);
	freeing = dct_get(mos, root, DCT_ROOT_FREEING, &err);
	if (err != 0 || lobj == 0 || below == 0)
		return;
	batch = kmem_alloc(DCT_FREE_BATCH * sizeof (*batch),
	    KM_SLEEP);
	za = zap_attribute_alloc();
	do {
		n = 0;
		for (zap_cursor_init(&zc, mos,
		    lobj); n < DCT_FREE_BATCH &&
		    zap_cursor_retrieve(&zc, za) == 0;
		    zap_cursor_advance(&zc)) {
			if (za->za_num_integers != DCT_BATCH_WORDS ||
			    zap_lookup(mos, lobj, za->za_name,
			    sizeof (uint64_t), DCT_BATCH_WORDS,
			    &batch[n]) != 0 ||
			    batch[n].dtg_seq >= below ||
			    (sub >= 0 && batch[n].dtg_sub != sub))
				continue;
			n++;
		}
		zap_cursor_fini(&zc);
		if (n > 0 && gen == 0)
			gen = dct_gen_bump(tb, mos, root, cur, tx);
		for (uint_t i = 0; i < n; i++) {
			dct_batch_name(batch[i].dtg_seq, name,
			    sizeof (name));
			VERIFY0(zap_remove(mos, lobj, name, tx));
			dct_retire(mos, freeing, batch[i].dtg_seg,
			    gen, tx);
			dct_retire(mos, freeing, batch[i].dtg_fence,
			    gen, tx);
		}
	} while (n == DCT_FREE_BATCH);
	zap_attribute_free(za);
	kmem_free(batch, DCT_FREE_BATCH * sizeof (*batch));
	if (gen != 0) {
		mutex_enter(&tb->dtb_lock);
		tb->dtb_freeing = B_TRUE;
		/* a write that waits for a place looks again */
		tb->dtb_lgen++;
		cv_broadcast(&tb->dtb_cv);
		mutex_exit(&tb->dtb_lock);
	}
}

/*
 * End a run, in syncing context.  A lineage the run left out keeps
 * the lower of its index_from and the run's window for the table,
 * so two skipped runs in a row keep the first one's.  A lineage
 * loses it only to a complete run that indexed all of its window
 * and wrote each partition, which -q does not, as it matches nothing
 * older.  A counting walk counts above the same cut.  A complete run
 * that leaves a seeded table older than its own window counts in
 * table_behind, as the next default run indexes the table from
 * there again, see run_start.  A dry run's end writes nothing.
 */
void
dsl_clonedup_table_run_end(dsl_clonedup_t *dcl, boolean_t complete,
    dmu_tx_t *tx)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tw_t *tw;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	boolean_t active;
	boolean_t wlock;
	boolean_t write = B_FALSE;
	uint64_t root;
	uint64_t dict = 0;
	uint64_t ondisk = 0;
	uint64_t cur = 0;
	int err = 0;

	if (tb == NULL)
		return;
	tw = &tb->dtb_tw;
	if (!tw->tw_kept)
		return;
	tw->tw_kept = B_FALSE;
	/* the zthr cleans rewrite_pending, see bg_clean */
	if (!tw->tw_dry && dct_root_v(dcl, mos, &root) == 0 &&
	    (dct_get(mos, root, DCT_ROOT_WPENDING, &err) != 0 ||
	    err != 0))
		atomic_store_32(&tb->dtb_wpclean, 1);
	/*
	 * A zthr inside its spill, LOAD, LOOKUP, TABLE, prune, MERGE
	 * or spill walk work still uses the run's state.  It stops at
	 * its next check, frees the state itself and dispatches a
	 * cleanup.  A start that waited for it is dropped.
	 */
	mutex_enter(&dcl->dcl_lock);
	active = dsl_clonedup_table_active(dcl);
	tw->tw_active = B_FALSE;
	tw->tw_defer = B_FALSE;
	if (tw->tw_busy) {
		tw->tw_orphan = B_TRUE;
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	mutex_exit(&dcl->dcl_lock);
	/*
	 * dsl_scan_sync() ends a run outside any sync task.  Readers
	 * read a view under the config lock, so take it as writer for
	 * the changes below, as a sync task would hold it.
	 */
	wlock = !dsl_pool_config_held_writer(dp);
	if (wlock)
		rrw_enter(&dp->dp_config_rwlock, RW_WRITER, FTAG);
	/* a run end that cannot read the root writes nothing */
	err = 0;
	if (active && tw->tw_started && !tw->tw_dry &&
	    dct_root_v(dcl, mos, &root) == 0) {
		write = dct_get(mos, root, DCT_ROOT_DISCARD,
		    &err) == 0;
		dict = dct_get(mos, root, DCT_ROOT_DICT, &err);
		ondisk = dct_get(mos, root, DCT_ROOT_LINEAGES, &err);
		if (err != 0)
			write = B_FALSE;
	}
	if (write) {
		uint64_t min = tw->tw_from;
		boolean_t whole = complete && tw->tw_seed_ok &&
		    !(p->dclp_flags & DSF_CLONEDUP_QUICK);

		for (uint64_t i = 0; i < tw->tw_nlin; i++) {
			dsl_clonedup_tlin_t *l = tw->tw_lin[i];
			dsl_clonedup_tlin_phys_t *ph = &l->dln_phys;

			if (l->dln_run & DLN_SKIPPED) {
				if (!(ph->dlp_flags & DLP_F_FROM) ||
				    min < ph->dlp_from) {
					ph->dlp_from = min;
					ph->dlp_flags |= DLP_F_FROM;
					l->dln_run |= DLN_DIRTY;
				}
			} else if (whole &&
			    (l->dln_run & DLN_VISITED) &&
			    (ph->dlp_flags & DLP_F_FROM)) {
				ph->dlp_flags &= ~DLP_F_FROM;
				ph->dlp_from = 0;
				l->dln_run |= DLN_DIRTY;
			}
		}
		/* a block that does not read discards the table */
		err = dct_lin_write(dcl, mos, root, dict, ondisk, tx);
		if (err != 0) {
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
			zfs_dbgmsg("clonedup: %s: the run's end "
			    "cannot read the dictionary, error %d",
			    spa_name(dp->dp_spa), err);
			dct_lin_discard(dp, root, dict, NULL, tx);
			write = B_FALSE;
		}
	}
	if (write) {
		if (complete && tw->tw_log_ok)
			dct_log_retire(dcl, mos, root, tw->tw_logseq,
			    -1, tx);
		if (complete && !(p->dclp_flags &
		    DSF_CLONEDUP_QUICK)) {
			/*
			 * Seeded and current only after a run that
			 * had the table from its first partition and
			 * wrote each one, as tw_seed_ok says.  A
			 * completed MERGE wrote every block its walk
			 * found, so it leaves the table current too.
			 * Under dups that walk found a block of the
			 * run's window only when the key filter held
			 * its key or the Block Reference Table shared
			 * it.  A group of the run that no TABLE
			 * installed waits for the next prune's walk.
			 * Under a filled scope all no walk matches,
			 * and only LOOKUP finds a group's older copy.
			 * There MERGE leaves current where it was
			 * unless each partition went in, so after a
			 * sub-table was given up the next run looks
			 * the same window up in the new table.  A
			 * group whose new copy MERGE named as its
			 * key's place then finds only itself.
			 */
			if (p->dclp_min_txg == 0 && tw->tw_seed_ok)
				dct_set(mos, root, DCT_ROOT_SEEDED, 1,
				    tx);
			/*
			 * scope all is filled only by a whole -f or
			 * first fill, or by a fill's MERGE
			 */
			if (!tw->tw_all) {
				dct_set(mos, root, DCT_ROOT_SCOPE, 0,
				    tx);
			} else if (dct_fill_run(dcl)) {
				dct_set(mos, root, DCT_ROOT_SCOPE,
				    tw->tw_seed_ok ? 1 : 0, tx);
			} else if (tw->tw_fill &&
			    (p->dclp_tflags & DCLP_TF_MERGED)) {
				dct_set(mos, root, DCT_ROOT_SCOPE, 1,
				    tx);
			}
			dct_pr_write(dcl, root, tx);
			if (tw->tw_seed_ok ||
			    ((p->dclp_tflags & DCLP_TF_MERGED) &&
			    (!tw->tw_all || tw->tw_fill))) {
				dct_set(mos, root, DCT_ROOT_CURRENT,
				    p->dclp_max_txg, tx);
				zfs_dbgmsg("clonedup: %s: the table "
				    "is current as of txg %llu",
				    spa_name(dp->dp_spa),
				    (u_longlong_t)p->dclp_max_txg);
			}
		}
		dct_retire_pending(dp, root, tx);
	}
	err = 0;
	if (complete && !(p->dclp_flags & (DSF_CLONEDUP_QUICK |
	    DSF_CLONEDUP_DRYRUN)) &&
	    dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_DISCARD, &err) == 0 &&
	    dct_get(mos, root, DCT_ROOT_SEEDED, &err) != 0 &&
	    (cur = dct_get(mos, root, DCT_ROOT_CURRENT, &err)) <
	    p->dclp_max_txg && err == 0) {
		DCL_BUMP(dcl, DCK_TABLE_BEHIND, 1);
		zfs_dbgmsg("clonedup: %s: the run left the table "
		    "behind, current as of txg %llu",
		    spa_name(dp->dp_spa), (u_longlong_t)cur);
	}
	if (wlock)
		rrw_exit(&dp->dp_config_rwlock, FTAG);
	dct_run_clear(dcl);
}

/*
 * Retire everything the table under root holds and mark it
 * discarded, in syncing context.  The frees go on a span a txg, and
 * a run in progress sees the epoch move and stops its table work at
 * once.  A key that does not read stops the discard before it
 * writes, and its error comes back.  A key of another shape, as an
 * earlier version may have, names nothing.
 */
static int
dct_discard(dsl_pool_t *dp, uint64_t root, dmu_tx_t *tx)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	objset_t *mos = dp->dp_meta_objset;
	dsl_clonedup_range_t *r = NULL;
	uint64_t n = 0;
	uint64_t cap = 0;
	uint64_t gen;
	uint64_t zero[DCT_NSUB] = { 0, 0 };
	uint64_t obj;
	uint64_t dict;
	uint64_t pend;
	uint64_t rpend;
	uint64_t wpend;
	uint64_t stuck;
	uint64_t lobj;
	uint64_t freeing;
	int err = 0;

	obj = dct_get(mos, root, DCT_ROOT_RANGES, &err);
	dict = dct_get(mos, root, DCT_ROOT_DICT, &err);
	pend = dct_get(mos, root, DCT_ROOT_PENDING, &err);
	rpend = dct_get(mos, root, DCT_ROOT_RPENDING, &err);
	wpend = dct_get(mos, root, DCT_ROOT_WPENDING, &err);
	stuck = dct_get(mos, root, DCT_ROOT_STUCK, &err);
	lobj = dct_get(mos, root, DCT_ROOT_LOG, &err);
	freeing = dct_get(mos, root, DCT_ROOT_FREEING, &err);
	gen = dct_get(mos, root, DCT_ROOT_GEN, &err);
	/* the free pass tries each txg, so an error logs once */
	if (dct_read_failed(err)) {
		if (tb->dtb_discard_err != err) {
			zfs_dbgmsg("clonedup: %s: the discard cannot "
			    "read the table, error %d",
			    spa_name(dp->dp_spa), err);
		}
		tb->dtb_discard_err = err;
		return (err);
	}
	tb->dtb_discard_err = 0;
	mutex_enter(&tb->dtb_lock);
	tb->dtb_epoch++;
	mutex_exit(&tb->dtb_lock);
	atomic_store_32(&tb->dtb_bg_hold, 0);
	dct_rgen_bump(tb);
	gen = dct_gen_bump(tb, mos, root, gen, tx);
	if (obj != 0 && dct_ranges_read(dcl, obj, &r, &n, &cap) ==
	    0) {
		for (uint64_t i = 0; i < n; i++)
			dct_range_retire(mos, freeing, &r[i], -1, gen,
			    tx);
	}
	dct_ranges_free(r, cap);
	dct_retire(mos, freeing, obj, gen, tx);
	dct_retire(mos, freeing, dict, gen, tx);
	dct_retire_all(dp, root, pend, 0, tx);
	dct_retire_all(dp, root, rpend, 0, tx);
	dct_retire_all(dp, root, wpend, 0, tx);
	/* stuck objects get one more try, see the free pass */
	dct_retire_all(dp, root, stuck, 0, tx);
	tb->dtb_stuck_retried = B_TRUE;
	dct_log_retire(dcl, mos, root, UINT64_MAX, -1, tx);
	dct_retire(mos, freeing, lobj, gen, tx);
	dct_set(mos, root, DCT_ROOT_LOG, 0, tx);
	dct_set(mos, root, DCT_ROOT_RANGES, 0, tx);
	dct_set(mos, root, DCT_ROOT_DICT, 0, tx);
	dct_set(mos, root, DCT_ROOT_LINEAGES, 0, tx);
	dct_set(mos, root, DCT_ROOT_SEEDRUN, 0, tx);
	dct_entries_set(mos, root, zero, tx);
	dct_prune_clear(mos, root, tx);
	dct_set(mos, root, DCT_ROOT_DISCARD, 1, tx);
	mutex_enter(&tb->dtb_lock);
	tb->dtb_freeing = B_TRUE;
	mutex_exit(&tb->dtb_lock);
	return (0);
}

/*
 * A table of an earlier version is discarded, in syncing context.
 * This version finds its objects by the keys it knows, and once the
 * discard is marked the root counts as this version's, so the free
 * pass ends it as it ends any other.  A later version that changes
 * those keys discards the ones before it by their own.  A key that
 * does not read leaves the version as it is, and its error comes
 * back.
 */
static int
dct_root_old(dsl_pool_t *dp, uint64_t root, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	const char *zaps[] = {
		DCT_ROOT_PENDING, DCT_ROOT_FREEING, DCT_ROOT_STUCK
	};
	uint64_t obj[ARRAY_SIZE(zaps)];
	uint64_t version;
	uint64_t discard;
	int err = 0;

	version = dct_get(mos, root, DCT_ROOT_VERSION, &err);
	discard = dct_get(mos, root, DCT_ROOT_DISCARD, &err);
	for (size_t i = 0; i < ARRAY_SIZE(zaps); i++)
		obj[i] = dct_get(mos, root, zaps[i], &err);
	if (dct_read_failed(err))
		return (err);
	zfs_dbgmsg("clonedup: %s: the table has version %llu, older "
	    "than %d, discarding it", spa_name(dp->dp_spa),
	    (u_longlong_t)version, DCT_VERSION);
	/* the free pass and a new table under the root need them */
	for (size_t i = 0; i < ARRAY_SIZE(zaps); i++) {
		if (obj[i] == 0) {
			dct_set(mos, root, zaps[i], zap_create(mos,
			    DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0, tx),
			    tx);
		}
	}
	if (discard == 0 && (err = dct_discard(dp, root, tx)) != 0)
		return (err);
	dct_set(mos, root, DCT_ROOT_VERSION, DCT_VERSION, tx);
	return (0);
}

/*
 * clonedup_table=off, in the syncing context of the property change.
 * Everything is retired in this one sync task.  A table of a later
 * version is left alone.  So is one whose root does not read, until
 * the free pass finds it readable, after an import or a run.
 */
void
dsl_clonedup_table_prop_sync(dsl_pool_t *dp, dmu_tx_t *tx)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t root = 0;
	uint64_t discard;
	int err;

	if (dcl == NULL || dcl->dcl_tbl == NULL ||
	    dp->dp_spa->spa_clonedup_table !=
	    ZPOOL_CLONEDUP_TABLE_OFF)
		return;
	err = dct_root_v(dcl, mos, &root);
	if (err == EINVAL)
		(void) dct_root_old(dp, root, tx);
	if (err != 0)
		return;
	discard = dct_get(mos, root, DCT_ROOT_DISCARD, &err);
	if (dct_read_failed(err) || discard != 0 ||
	    dct_discard(dp, root, tx) != 0)
		return;
	zfs_dbgmsg("clonedup: %s: clonedup_table=off, discarding the "
	    "table", spa_name(dp->dp_spa));
}

/*
 * Freeing, a bounded span a txg in syncing context.  Before it frees
 * a span it reads the span's indirect blocks with DB_RF_CANFAIL and
 * holds them until the txg has synced, since dnode_sync() reads them
 * with DB_RF_MUST_SUCCEED.  An object whose dnode or indirect block
 * cannot be read goes to the stuck ZAP, counted, and the next run
 * retries it.  One the stuck ZAP does not take stays on freeing.
 */
typedef struct dct_hold {
	list_node_t	dh_node;
	dmu_buf_impl_t	*dh_db;
} dct_hold_t;

static int
dct_free_read(dsl_clonedup_tbl_t *tb, dnode_t *dn, uint64_t first,
    uint64_t last)
{
	int epbs = dn->dn_indblkshift - SPA_BLKPTRSHIFT;
	int err = 0;

	for (int level = 1; level < dn->dn_nlevels && err ==
	    0; level++) {
		uint64_t a = dct_shr(first, (uint64_t)epbs * level);
		uint64_t b = dct_shr(last, (uint64_t)epbs * level);

		for (uint64_t blk = a; blk <= b && err == 0; blk++) {
			dmu_buf_impl_t *db;
			dct_hold_t *h;

			rw_enter(&dn->dn_struct_rwlock, RW_READER);
			db = dbuf_hold_level(dn, level, blk, tb);
			rw_exit(&dn->dn_struct_rwlock);
			if (db == NULL) {
				err = SET_ERROR(EIO);
				break;
			}
			err = dbuf_read(db, NULL,
			    DB_RF_CANFAIL | DB_RF_NOPREFETCH);
			h = kmem_zalloc(sizeof (*h), KM_SLEEP);
			h->dh_db = db;
			mutex_enter(&tb->dtb_lock);
			list_insert_tail(&tb->dtb_holds, h);
			mutex_exit(&tb->dtb_lock);
		}
	}
	return (err);
}

/*
 * What a hold of a retired object that failed with err says: 1 when
 * no object of its own has the number, and -1 when the block of its
 * dnode does not read, so the object is stuck.
 */
static int
dct_free_err(int err)
{
	if (err == ENOENT || err == EINVAL || err == EEXIST)
		return (1);
	return (-1);
}

/*
 * Free up to *spansp spans from the end of obj, as one truncation,
 * or the object once nothing in it is allocated.  The object goes a
 * txg after its last span, when no hold of dct_free_read() is left.
 * Returns 1 once the object is gone, 0 if it has more, and -1 if it
 * is stuck.
 */
static int
dct_free_obj(dsl_clonedup_t *dcl, uint64_t obj, uint_t *spansp,
    dmu_tx_t *tx)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	dmu_object_info_t doi;
	dnode_t *dn;
	uint64_t blksz;
	uint64_t span;
	uint64_t end;
	uint64_t off;
	uint64_t n;
	int err;

	if ((err = dmu_object_info(mos, obj, &doi)) != 0)
		return (dct_free_err(err));
	/* a number retired twice may name another object by now */
	if (doi.doi_type != DMU_OTN_UINT64_DATA &&
	    doi.doi_type != DMU_OTN_UINT64_METADATA &&
	    doi.doi_type != DMU_OTN_ZAP_METADATA) {
		zfs_dbgmsg("clonedup: %s: retired object %llu has "
		    "type %u, left alone",
		    spa_name(dcl->dcl_dp->dp_spa), (u_longlong_t)obj,
		    (uint_t)doi.doi_type);
		return (1);
	}
	if (doi.doi_physical_blocks_512 == 0) {
		VERIFY0(dmu_object_free(mos, obj, tx));
		return (1);
	}
	if ((err = dnode_hold(mos, obj, FTAG, &dn)) != 0)
		return (dct_free_err(err));
	blksz = doi.doi_data_block_size;
	span = blksz << (dn->dn_indblkshift - SPA_BLKPTRSHIFT);
	end = MAX(doi.doi_max_offset, blksz);
	n = MIN(*spansp, howmany(end, span));
	off = end > n * span ? (end - n * span) / span * span : 0;
	if (dn->dn_nlevels > 1 && dct_free_read(tb, dn, off / blksz,
	    (end - 1) / blksz) != 0) {
		dnode_rele(dn, FTAG);
		return (-1);
	}
	dnode_rele(dn, FTAG);
	VERIFY0(dmu_free_range(mos, obj, off, DMU_OBJECT_END, tx));
	*spansp -= n;
	return (0);
}

/*
 * The last of a discarded table, once all its objects are freed.  A
 * key that does not read leaves the root with EAGAIN.  So does a ZAP
 * of objects that still lists one, since the object would leak with
 * the ZAP, and one whose count does not read, which may list one.
 * The free pass then waits for an import instead of reading the ZAP
 * each txg.  A discard leaves objects on a pending ZAP when a block
 * of it does not read.
 */
static int
dct_root_destroy(dsl_pool_t *dp, uint64_t root, dmu_tx_t *tx)
{
	dsl_clonedup_tbl_t *tb = dp->dp_clonedup->dcl_tbl;
	objset_t *mos = dp->dp_meta_objset;
	const char *zaps[] = {
		DCT_ROOT_PENDING, DCT_ROOT_FREEING, DCT_ROOT_STUCK,
		DCT_ROOT_RPENDING, DCT_ROOT_WPENDING
	};
	uint64_t obj[ARRAY_SIZE(zaps)];
	uint64_t n;
	int err = 0;

	for (size_t i = 0; i < ARRAY_SIZE(zaps); i++)
		obj[i] = dct_get(mos, root, zaps[i], &err);
	if (dct_read_failed(err))
		return (SET_ERROR(EAGAIN));
	for (size_t i = 0; i < ARRAY_SIZE(zaps); i++) {
		n = 0;
		err = obj[i] == 0 ? 0 : zap_count(mos, obj[i], &n);
		if (dct_read_failed(err))
			return (SET_ERROR(EAGAIN));
		if (n != 0)
			return (SET_ERROR(EAGAIN));
	}
	for (size_t i = 0; i < ARRAY_SIZE(zaps); i++) {
		if (obj[i] != 0)
			VERIFY0(dmu_object_free(mos, obj[i], tx));
	}
	VERIFY0(zap_remove(mos, DMU_POOL_DIRECTORY_OBJECT,
	    DMU_POOL_CLONEDUP_TABLE, tx));
	VERIFY0(dmu_object_free(mos, root, tx));
	tb->dtb_free_cookie = 0;
	tb->dtb_free_idle = B_FALSE;
	tb->dtb_free_hits = B_FALSE;
	tb->dtb_free_scnt = 0;
	tb->dtb_free_smin = 0;
	zfs_dbgmsg("clonedup: %s: discarded the table",
	    spa_name(dp->dp_spa));
	return (0);
}

/*
 * A discarded table's next try, once an import: the objects on stuck
 * and those a discard left on a pending ZAP go to freeing again.
 */
static void
dct_retire_left(dsl_pool_t *dp, uint64_t root, uint64_t stuck,
    dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	const char *zaps[] = {
		DCT_ROOT_PENDING, DCT_ROOT_RPENDING, DCT_ROOT_WPENDING
	};
	int err = 0;

	dct_retire_all(dp, root, stuck, 0, tx);
	for (size_t i = 0; i < ARRAY_SIZE(zaps); i++) {
		dct_retire_all(dp, root, dct_get(mos, root, zaps[i],
		    &err), 0, tx);
	}
}

void
dsl_clonedup_table_sync(dsl_pool_t *dp, dmu_tx_t *tx)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	dsl_clonedup_tbl_t *tb;
	objset_t *mos = dp->dp_meta_objset;
	zap_cursor_t zc;
	zap_attribute_t *za;
	uint64_t batch[DCT_FREE_BATCH][3];
	uint64_t root = 0;
	uint64_t discard = 0;
	uint64_t gen = 0;
	uint64_t freeing = 0;
	uint64_t stuck = 0;
	uint64_t min;
	uint64_t resume = 0;
	boolean_t again = B_FALSE;
	uint64_t cnt = 0;
	uint64_t looked = 0;
	uint64_t gone = 0;
	boolean_t end = B_FALSE;
	uint_t spans = DCT_FREE_SPANS;
	uint_t nb = 0;
	uint_t nkept = 0;
	int err;

	if (dcl == NULL || (tb = dcl->dcl_tbl) == NULL)
		return;
	/*
	 * After an import, nothing else wakes the zthr for them.  A
	 * merge or a rewrite that damage holds is no work for it, see
	 * dsl_clonedup_table_bg_work().
	 */
	if (((atomic_load_32(&tb->dtb_rewrite) != 0 ||
	    atomic_load_32(&tb->dtb_merge) != 0) &&
	    !dct_bg_held(tb)) ||
	    atomic_load_32(&tb->dtb_wpclean) != 0)
		dsl_clonedup_apply_wakeup(dp->dp_spa);
	if (!tb->dtb_freeing || !spa_writeable(dp->dp_spa))
		return;
	/*
	 * The txgs an export or a destroy syncs past its final dirty
	 * txg must dirty nothing.  The objects stay on freeing, and
	 * the pass goes on after the next import.
	 */
	if (dmu_tx_get_txg(tx) > spa_final_dirty_txg(dp->dp_spa))
		return;
	/* frees dirty the MOS, and a later pass would free again */
	if (spa_sync_pass(dp->dp_spa) > 1)
		return;
	/* a table of a later version is left alone */
	err = dct_root_v(dcl, mos, &root);
	if (err == EINVAL) {
		/* readers read under the config lock, see run_end */
		boolean_t wlock = !dsl_pool_config_held_writer(dp);

		if (wlock) {
			rrw_enter(&dp->dp_config_rwlock, RW_WRITER,
			    FTAG);
		}
		(void) dct_root_old(dp, root, tx);
		if (wlock)
			rrw_exit(&dp->dp_config_rwlock, FTAG);
		return;
	}
	/* a key that does not read stops the pass as the root does */
	if (err == 0) {
		int rerr = 0;

		discard = dct_get(mos, root, DCT_ROOT_DISCARD, &rerr);
		gen = dct_get(mos, root, DCT_ROOT_GEN, &rerr);
		freeing = dct_get(mos, root, DCT_ROOT_FREEING, &rerr);
		stuck = dct_get(mos, root, DCT_ROOT_STUCK, &rerr);
		if (dct_read_failed(rerr))
			err = rerr;
	}
	if (err != 0) {
		tb->dtb_freeing = B_FALSE;
		return;
	}
	/* clonedup_table=off came while the root did not read */
	if (dp->dp_spa->spa_clonedup_table ==
	    ZPOOL_CLONEDUP_TABLE_OFF && discard == 0) {
		boolean_t wlock = !dsl_pool_config_held_writer(dp);

		if (wlock) {
			rrw_enter(&dp->dp_config_rwlock, RW_WRITER,
			    FTAG);
		}
		err = dct_discard(dp, root, tx);
		if (wlock)
			rrw_exit(&dp->dp_config_rwlock, FTAG);
		if (err != 0)
			return;
		zfs_dbgmsg("clonedup: %s: clonedup_table=off, "
		    "discarding the table", spa_name(dp->dp_spa));
		return;
	}
	if (!tb->dtb_gen_ok)
		dct_gen_set(tb, gen);
	min = dct_pin_min(tb);
	/* a count that does not read stops it as the root does */
	if (zap_count(mos, freeing, &cnt) != 0) {
		tb->dtb_freeing = B_FALSE;
		return;
	}
	/* the last pass found nothing, and nothing has changed */
	if (tb->dtb_free_idle && cnt == tb->dtb_free_cnt &&
	    min == tb->dtb_free_min)
		return;
	tb->dtb_free_idle = B_FALSE;
	/* a pass begins, and what it goes idle on must hold */
	if (tb->dtb_free_cookie == 0) {
		tb->dtb_free_scnt = cnt;
		tb->dtb_free_smin = min;
	}

	/* go on from where the last look stopped */
	za = zap_attribute_alloc();
	(void) zap_cursor_init_serialized(&zc, mos, freeing,
	    tb->dtb_free_cookie);
	while (nb < DCT_FREE_BATCH && looked < DCT_FREE_LOOK) {
		if (zap_cursor_retrieve(&zc, za) != 0) {
			end = B_TRUE;
			break;
		}
		looked++;
		if (za->za_first_integer == 0 ||
		    za->za_first_integer <= min) {
			batch[nb][0] = zfs_strtonum(za->za_name,
			    NULL);
			batch[nb][1] = za->za_first_integer;
			batch[nb][2] = zap_cursor_serialize(&zc);
			nb++;
		}
		zap_cursor_advance(&zc);
	}
	tb->dtb_free_cookie = end ? 0 : zap_cursor_serialize(&zc);
	zap_cursor_fini(&zc);
	zap_attribute_free(za);

	for (uint_t i = 0; i < nb; i++) {
		int done = 0;

		if (spans > 0) {
			done = dct_free_obj(dcl, batch[i][0], &spans,
			    tx);
		}
		/* the next txg goes on from the first one left */
		if (done == 0 && !again) {
			again = B_TRUE;
			resume = batch[i][2];
		}
		if (done == 0)
			continue;
		/*
		 * A stuck object goes on stuck before it leaves
		 * freeing, so it is always on one of them.  One that
		 * stuck does not take stays on freeing and counts as
		 * no hit, so the pass can go idle until freeing's
		 * count or the oldest pin changes.
		 */
		if (done < 0 && (err = zap_add_int(mos, stuck,
		    batch[i][0], tx)) != 0 && err != EEXIST) {
			nkept++;
			zfs_dbgmsg("clonedup: %s: table object %llu "
			    "is stuck, and stuck does not take it, "
			    "error %d, so it stays on freeing",
			    spa_name(dp->dp_spa),
			    (u_longlong_t)batch[i][0], err);
			continue;
		}
		VERIFY0(zap_remove_int(mos, freeing, batch[i][0],
		    tx));
		gone++;
		if (done > 0) {
			DCL_BUMP(dcl, DCK_TABLE_FREED, 1);
		} else {
			DCL_BUMP(dcl, DCK_TABLE_STUCK, 1);
			zfs_dbgmsg("clonedup: %s: table object %llu "
			    "is stuck", spa_name(dp->dp_spa),
			    (u_longlong_t)batch[i][0]);
		}
	}
	if (nb > nkept)
		tb->dtb_free_hits = B_TRUE;
	if (again) {
		tb->dtb_free_cookie = resume;
		end = B_FALSE;
	}
	if (end) {
		/*
		 * A whole pass that found nothing to free, with no
		 * entry added and the oldest pin where it was when
		 * the pass began.  An entry it passed over under an
		 * older pin may be free now, so a change sends it
		 * round again.
		 */
		if (!tb->dtb_free_hits && cnt > gone &&
		    cnt == tb->dtb_free_scnt &&
		    min == tb->dtb_free_smin) {
			tb->dtb_free_idle = B_TRUE;
			tb->dtb_free_cnt = cnt - gone;
			tb->dtb_free_min = min;
		}
		tb->dtb_free_hits = B_FALSE;
	}
	if (cnt > gone || nb > 0)
		return;
	if (discard != 0) {
		uint64_t ns = 0;
		boolean_t left;

		left = zap_count(mos, stuck, &ns) != 0 || ns != 0;
		if (!left)
			left = dct_root_destroy(dp, root, tx) != 0;
		if (left && !tb->dtb_stuck_retried) {
			/* once an import, as a read may work now */
			tb->dtb_stuck_retried = B_TRUE;
			dct_retire_left(dp, root, stuck, tx);
			return;
		}
	}
	tb->dtb_freeing = B_FALSE;
}

/* The txg has synced, so the indirect blocks a free read can go. */
void
dsl_clonedup_table_sync_done(dsl_pool_t *dp)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	dsl_clonedup_tbl_t *tb;
	dct_hold_t *h;

	if (dcl == NULL || (tb = dcl->dcl_tbl) == NULL)
		return;
	for (;;) {
		mutex_enter(&tb->dtb_lock);
		h = list_remove_head(&tb->dtb_holds);
		mutex_exit(&tb->dtb_lock);
		if (h == NULL)
			break;
		dbuf_rele(h->dh_db, tb);
		kmem_free(h, sizeof (*h));
	}
}

void
dsl_clonedup_table_init(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb = kmem_zalloc(sizeof (*tb), KM_SLEEP);
	dsl_clonedup_tw_t *tw = &tb->dtb_tw;
	uint64_t root;

	mutex_init(&tb->dtb_lock, NULL, MUTEX_DEFAULT, NULL);
	list_create(&tb->dtb_pins, sizeof (dsl_clonedup_tpin_t),
	    offsetof(dsl_clonedup_tpin_t, dtp_node));
	list_create(&tb->dtb_holds, sizeof (dct_hold_t),
	    offsetof(dct_hold_t, dh_node));
	list_create(&tb->dtb_copies, sizeof (dsl_clonedup_tcopy_t),
	    offsetof(dsl_clonedup_tcopy_t, dc_node));
	list_create(&tb->dtb_app_lins, sizeof (dct_plin_t),
	    offsetof(dct_plin_t, pl_node));
	cv_init(&tb->dtb_cv, NULL, CV_DEFAULT, NULL);
	avl_create(&tw->tw_heads, dct_lin_compare,
	    sizeof (dsl_clonedup_tlin_t),
	    offsetof(dsl_clonedup_tlin_t, dln_node));
	zfs_btree_create(&tw->tw_spill, dct_ent_compare, NULL,
	    sizeof (dsl_clonedup_tent_t));
	zfs_btree_create(&tw->tw_cand, dct_cand_compare, NULL,
	    sizeof (dsl_clonedup_tcand_t));
	zfs_btree_create(&tw->tw_dslin, dct_dslin_compare, NULL,
	    sizeof (dsl_clonedup_tdslin_t));
	zfs_btree_create(&tw->tw_stale, dct_stale_compare, NULL,
	    sizeof (dsl_clonedup_tstale_t));
	zfs_btree_create(&tw->tw_tko, dct_tkey_compare, NULL,
	    sizeof (dsl_clonedup_tkey_t));
	zfs_btree_create(&tw->tw_sp.dsp_objs, dct_obj_compare, NULL,
	    sizeof (uint64_t));
	tw->tw_done = B_TRUE;
	dct_prs_reset(tw);
	/* import reads the directory, and this reads no more */
	if (dcl->dcl_dp->dp_meta_objset != NULL &&
	    dct_root(dcl->dcl_dp->dp_meta_objset, &root) == 0) {
		tb->dtb_freeing = B_TRUE;
		tb->dtb_rewrite = 1;
		tb->dtb_merge = 1;
		tb->dtb_wpclean = 1;
	}
	dcl->dcl_tbl = tb;
}

void
dsl_clonedup_table_fini(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tw_t *tw;
	dsl_clonedup_tpin_t *p;
	dsl_clonedup_tcopy_t *c;
	dct_plin_t *pl;

	if (tb == NULL)
		return;
	tw = &tb->dtb_tw;
	dct_run_clear(dcl);
	while ((c = list_remove_head(&tb->dtb_copies)) != NULL)
		dct_copy_free(dcl, c);
	list_destroy(&tb->dtb_copies);
	while ((pl = list_remove_head(&tb->dtb_app_lins)) != NULL)
		kmem_free(pl, sizeof (*pl));
	list_destroy(&tb->dtb_app_lins);
	cv_destroy(&tb->dtb_cv);
	zfs_btree_destroy(&tw->tw_spill);
	zfs_btree_destroy(&tw->tw_cand);
	zfs_btree_destroy(&tw->tw_dslin);
	zfs_btree_destroy(&tw->tw_stale);
	zfs_btree_destroy(&tw->tw_tko);
	zfs_btree_destroy(&tw->tw_sp.dsp_objs);
	avl_destroy(&tw->tw_heads);
	while ((p = list_remove_head(&tb->dtb_pins)) != NULL)
		kmem_free(p, sizeof (*p));
	list_destroy(&tb->dtb_pins);
	ASSERT(list_is_empty(&tb->dtb_holds));
	list_destroy(&tb->dtb_holds);
	mutex_destroy(&tb->dtb_lock);
	kmem_free(tb, sizeof (*tb));
	dcl->dcl_tbl = NULL;
}

/*
 * Scrub and resilver read the level 0 blocks of a table segment, the
 * takeover list and a spill's run as speculative, as they read
 * intent log blocks, so damage there logs no permanent error.  No
 * other DMU object in the MOS has the type, so the test is the type
 * and needs no lookup.
 */
boolean_t
dsl_clonedup_table_scrub_bp(const blkptr_t *bp,
    const zbookmark_phys_t *zb)
{
	return (zb->zb_objset == DMU_META_OBJSET && zb->zb_level ==
	    0 && BP_GET_TYPE(bp) == DMU_OTN_UINT64_DATA);
}

/*
 * Every object the table holds, for zdb.  Returns ENOENT when the
 * pool has no table, ENOTSUP for a later version, whose objects
 * this code does not know, and the error of a root key that does
 * not read.
 */
static void
dct_zap_objects(objset_t *mos, uint64_t zobj,
    dsl_clonedup_table_obj_cb_t *cb, void *arg)
{
	zap_cursor_t zc;
	zap_attribute_t *za;

	if (zobj == 0)
		return;
	cb(zobj, arg);
	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, mos, zobj); zap_cursor_retrieve(&zc,
	    za) == 0; zap_cursor_advance(&zc))
		cb(zfs_strtonum(za->za_name, NULL), arg);
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
}

static void
dct_log_objects(objset_t *mos, uint64_t lobj,
    dsl_clonedup_table_obj_cb_t *cb, void *arg)
{
	dsl_clonedup_tbatch_t b;
	zap_cursor_t zc;
	zap_attribute_t *za;

	if (lobj == 0)
		return;
	cb(lobj, arg);
	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, mos, lobj); zap_cursor_retrieve(&zc,
	    za) == 0; zap_cursor_advance(&zc)) {
		if (za->za_num_integers != DCT_BATCH_WORDS ||
		    zap_lookup(mos, lobj, za->za_name,
		    sizeof (uint64_t),
		    DCT_BATCH_WORDS, &b) != 0)
			continue;
		if (b.dtg_seg != 0)
			cb(b.dtg_seg, arg);
		if (b.dtg_fence != 0)
			cb(b.dtg_fence, arg);
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
}

int
dsl_clonedup_table_objects(objset_t *mos,
    dsl_clonedup_table_obj_cb_t *cb, void *arg)
{
	zap_cursor_t zc;
	zap_attribute_t *za;
	uint64_t rec[DCT_RANGE_WORDS];
	uint64_t root;
	uint64_t ranges;
	uint64_t dict;
	int err;

	if ((err = dct_root(mos, &root)) != 0)
		return (err);
	/* a later version's objects are not known here */
	if (dct_get(mos, root, DCT_ROOT_VERSION, &err) > DCT_VERSION)
		return (SET_ERROR(ENOTSUP));
	if (err != 0)
		return (err);
	/* a key that does not read lists none of its objects */
	cb(root, arg);
	if ((dict = dct_get(mos, root, DCT_ROOT_DICT, &err)) != 0)
		cb(dict, arg);
	dct_zap_objects(mos, dct_get(mos, root, DCT_ROOT_PENDING,
	    &err), cb, arg);
	dct_zap_objects(mos, dct_get(mos, root, DCT_ROOT_FREEING,
	    &err), cb, arg);
	dct_zap_objects(mos, dct_get(mos, root, DCT_ROOT_STUCK,
	    &err), cb, arg);
	dct_zap_objects(mos, dct_get(mos, root, DCT_ROOT_RPENDING,
	    &err), cb, arg);
	dct_zap_objects(mos, dct_get(mos, root, DCT_ROOT_WPENDING,
	    &err), cb, arg);
	dct_log_objects(mos, dct_get(mos, root, DCT_ROOT_LOG, &err),
	    cb, arg);
	ranges = dct_get(mos, root, DCT_ROOT_RANGES, &err);
	if (ranges == 0)
		return (err);
	cb(ranges, arg);
	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, mos,
	    ranges); zap_cursor_retrieve(&zc, za) ==
	    0; zap_cursor_advance(&zc)) {
		const dsl_clonedup_range_t *r =
		    (const dsl_clonedup_range_t *)rec;

		if (za->za_num_integers != DCT_RANGE_WORDS ||
		    zap_lookup(mos, ranges, za->za_name,
		    sizeof (uint64_t), DCT_RANGE_WORDS, rec) != 0)
			continue;
		for (int s = 0; s < DCT_NSUB; s++) {
			for (int l = 0; l < DCT_NLEVEL; l++) {
				if (r->dcr_lv[s][l].dtv_seg != 0)
					cb(r->dcr_lv[s][l].dtv_seg,
					    arg);
				if (r->dcr_lv[s][l].dtv_fence != 0)
					cb(r->dcr_lv[s][l].dtv_fence,
					    arg);
			}
		}
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
	return (err);
}

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, table_delay_ms, UINT,
	ZMOD_RW, "Test only: ms to sleep before each table write, "
	"before an ended run's table state is freed, and per 1024 "
	"entries a send's copy reads");

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, table_txg_bytes, U64,
	ZMOD_RW, "Bytes of a clonedup table write one txg takes");

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, table_prune_pct, UINT,
	ZMOD_RW, "Percent of the pool's data freed since the last "
	"clonedup table prune that makes a run prune it again");
