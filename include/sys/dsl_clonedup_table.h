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

#ifndef	_SYS_DSL_CLONEDUP_TABLE_H
#define	_SYS_DSL_CLONEDUP_TABLE_H

#include <sys/dsl_clonedup.h>
#include <sys/btree.h>

#ifdef	__cplusplus
extern "C" {
#endif

struct dsl_pool;
struct dsl_dataset;

/*
 * On disk.  DMU_POOL_CLONEDUP_TABLE in the pool directory names the
 * root ZAP.  Its keys are below.  Each holds one uint64 but
 * DCT_ROOT_ENTRIES, which holds one per sub-table, and
 * DCT_ROOT_TAKEOVER, which holds DCT_TKO_WORDS.  A key that is not
 * there reads as 0.
 *
 * DCT_ROOT_VERSION is checked before the table is read or written.
 * A table of a later version, or one whose version does not read as
 * one integer, is left alone, and one of an earlier version is
 * discarded and built again.  A change that this code would misread
 * takes a new version: the meaning of a word of an entry, a range
 * record, a batch or a dictionary record, the size of one, the
 * meaning of a root key, what the object lists hold, or the types of
 * the objects.  A new root key that this code can ignore takes none.
 */
#define	DCT_VERSION		1

#define	DCT_ROOT_VERSION	"version"
#define	DCT_ROOT_SCOPE		"scope"		/* 1 once scope all */
#define	DCT_ROOT_GEN		"generation"
#define	DCT_ROOT_TXG		"table_txg"
#define	DCT_ROOT_SEEDED		"seeded"
#define	DCT_ROOT_ENTRIES	"entries"
#define	DCT_ROOT_DISCARD	"discard"
#define	DCT_ROOT_DICT		"dictionary"
#define	DCT_ROOT_LINEAGES	"lineages"
#define	DCT_ROOT_RANGES		"ranges"
#define	DCT_ROOT_PENDING	"pending"
#define	DCT_ROOT_FREEING	"freeing"
#define	DCT_ROOT_STUCK		"stuck"
#define	DCT_ROOT_LOG		"log"		/* ZAP of batches */
#define	DCT_ROOT_LOGSEQ		"log_seq"	/* next batch's */
#define	DCT_ROOT_FOLD		"fold"		/* key, then epoch */
#define	DCT_ROOT_RPENDING	"recv_pending"	/* a receive's */
/* dclp_max_txg of a run that has written each partition so far */
#define	DCT_ROOT_SEEDRUN	"seed_run"
/* where its next partition starts, see dct_part_pos() */
#define	DCT_ROOT_SEEDPOS	"seed_pos"
/* dclp_max_txg of the last complete run that wrote each partition */
#define	DCT_ROOT_CURRENT	"current"
/* objects the zthr's base rewrite has written and not installed */
#define	DCT_ROOT_WPENDING	"rewrite_pending"

/*
 * The prune and churn record, which run end writes but for
 * prune_records.  prune_txg and prune_alloc are dclp_max_txg and A
 * less f of the last prune, fill, -f or first fill, and
 * prune_records the place records the last prune's walk kept, which
 * its MERGE writes.  churn_base,
 * churn_freed and churn_apply are A, the floored sum of the freed
 * terms and f of the run whose dclp_max_txg is churn_txg, valid
 * while churn_txg is dclp_last_txg.  end_txg is the txg of the run
 * end that last set last_txg.
 */
#define	DCT_ROOT_PRUNE_TXG	"prune_txg"
#define	DCT_ROOT_PRUNE_ALLOC	"prune_alloc"
#define	DCT_ROOT_PRUNE_RECORDS	"prune_records"
#define	DCT_ROOT_CHURN_TXG	"churn_txg"
#define	DCT_ROOT_CHURN_BASE	"churn_base"
#define	DCT_ROOT_CHURN_FREED	"churn_freed"
#define	DCT_ROOT_CHURN_APPLY	"churn_apply"
#define	DCT_ROOT_END_TXG	"end_txg"
/* set by a run that found the prune due, cleared by a prune */
#define	DCT_ROOT_PRUNE_DUE	"prune_due"
/* the takeover list, DCT_TKO_WORDS, and its records' dsize */
#define	DCT_ROOT_TAKEOVER	"takeover"
#define	DCT_ROOT_TAKEOVER_BYTES	"takeover_bytes"

/*
 * The words of DCT_ROOT_TAKEOVER: the list object, the txg that
 * created it, which its first word also holds, the records counted,
 * and the dclp_max_txg and next partition's position of the last
 * TABLE whose count went in, so a TABLE a restart does again counts
 * no record twice.
 */
#define	DCT_TKO_OBJ		0
#define	DCT_TKO_TXG		1
#define	DCT_TKO_COUNT		2
#define	DCT_TKO_RUN		3
#define	DCT_TKO_POS		4
#define	DCT_TKO_WORDS		5

/* sub-tables: known duplicates, and in scope all every other block */
#define	DCT_SHARED		0
#define	DCT_UNSHARED		1
#define	DCT_NSUB		2

/* levels of a sub-table within a range */
#define	DCT_BASE		0
#define	DCT_OVERLAY		1
#define	DCT_NLEVEL		2

/*
 * Segments hold sorted 32-byte entries in 16 KiB blocks.  A segment's
 * fence object holds the first key of each of its blocks.
 */
#define	DCT_BLKSHIFT		14
#define	DCT_BLKSZ		(1ULL << DCT_BLKSHIFT)
#define	DCT_PER_BLK		(DCT_BLKSZ / 32)

/*
 * One record of the range ZAP, by the hex of its first key.  A range
 * is the keys that share their top dcr_bits bits with dcr_lo.  Each
 * sub-table has a base and an overlay segment in it.  dtv_count is
 * what the segment holds, tombstones included, and dcr_entries what
 * a reader of both levels finds.  The policy word says how the
 * segment's level 0 blocks were written.
 */
typedef struct dsl_clonedup_tlevel {
	uint64_t	dtv_seg;	/* entries, or 0 for none */
	uint64_t	dtv_fence;
	uint64_t	dtv_count;
	uint64_t	dtv_policy;	/* DCT_POLICY_* */
} dsl_clonedup_tlevel_t;

typedef struct dsl_clonedup_range {
	uint64_t	dcr_lo;
	uint64_t	dcr_bits;
	uint64_t	dcr_rehome;	/* entries to re-home */
	uint64_t	dcr_entries[DCT_NSUB];
	dsl_clonedup_tlevel_t dcr_lv[DCT_NSUB][DCT_NLEVEL];
} dsl_clonedup_range_t;

#define	DCT_RANGE_WORDS		(sizeof (dsl_clonedup_range_t) / \
	sizeof (uint64_t))

#define	DCT_POLICY_VALID	1
#define	DCT_POLICY_SPECIAL	2
#define	DCT_POLICY_FULL		4

/*
 * An entry, four words.
 *   0: the clonedup key of the block
 *   1: object (48 bits), then a 16-bit digest of the prop word
 *   2: blkid (55 bits), snapshot-held, re-home, tombstone, then 6
 *      bits for a run: a place count (2 bits) and four flags
 *   3: BP_GET_BIRTH() (40 bits), then lineage (24 bits)
 * Entries sort by key, then prop digest.  A table entry keeps the
 * top six bits of word 2 at 0, see DCT_W2_DISK.  A run uses them in
 * memory and in the records its spill writes.
 */
typedef struct dsl_clonedup_tent {
	uint64_t	dte_w[4];
} dsl_clonedup_tent_t;

#define	DCT_OBJ_BITS		48
#define	DCT_BLKID_BITS		55
#define	DCT_LBIRTH_BITS		40
#define	DCT_LINEAGE_BITS	24
#define	DCT_OBJ_MAX		((1ULL << DCT_OBJ_BITS) - 1)
#define	DCT_BLKID_MAX		((1ULL << DCT_BLKID_BITS) - 1)
#define	DCT_LBIRTH_MAX		((1ULL << DCT_LBIRTH_BITS) - 1)
#define	DCT_LINEAGE_MAX		((1ULL << DCT_LINEAGE_BITS) - 1)

#define	DCT_W2_SNAPHELD		(1ULL << 55)
#define	DCT_W2_REHOME		(1ULL << 56)
#define	DCT_W2_TOMB		(1ULL << 57)
#define	DCT_W2_DISK		(DCT_BLKID_MAX | DCT_W2_SNAPHELD | \
	DCT_W2_REHOME | DCT_W2_TOMB)
/* in memory only */
#define	DCT_W2_SHARED		(1ULL << 60)	/* BRT-shared */
#define	DCT_W2_NOGANG		(1ULL << 61)
#define	DCT_W2_SPECIAL		(1ULL << 62)
#define	DCT_W2_NAMED		(1ULL << 63)	/* may be named */
/* a place record's count of places, up to 2, in memory and spills */
#define	DCT_W2_PCOUNT_SHIFT	58
#define	DCT_W2_PCOUNT_MASK	(3ULL << DCT_W2_PCOUNT_SHIFT)
#define	DCT_W2_PCOUNT(e) \
	(((e)->dte_w[2] & DCT_W2_PCOUNT_MASK) >> DCT_W2_PCOUNT_SHIFT)

#define	DCT_KEY(e)		((e)->dte_w[0])
#define	DCT_OBJECT(e)		((e)->dte_w[1] & DCT_OBJ_MAX)
#define	DCT_PROP16(e)		((e)->dte_w[1] >> DCT_OBJ_BITS)
#define	DCT_BLKID(e)		((e)->dte_w[2] & DCT_BLKID_MAX)
#define	DCT_LBIRTH(e)		((e)->dte_w[3] & DCT_LBIRTH_MAX)
#define	DCT_LINEAGE(e)		((e)->dte_w[3] >> DCT_LBIRTH_BITS)

/*
 * One batch of the log, a record of the log ZAP named by the hex of
 * its number.  A receive appends one batch per sub-table it adds to,
 * and a batch numbered higher is newer.  dtg_key and dtg_epoch are
 * the fold cursor when the batch went in, and a batch's entries count
 * as folded only where the cursor has passed since.
 */
typedef struct dsl_clonedup_tbatch {
	uint64_t	dtg_seq;
	uint64_t	dtg_sub;
	uint64_t	dtg_seg;
	uint64_t	dtg_fence;
	uint64_t	dtg_count;
	uint64_t	dtg_policy;
	uint64_t	dtg_key;
	uint64_t	dtg_epoch;
} dsl_clonedup_tbatch_t;

#define	DCT_BATCH_WORDS		(sizeof (dsl_clonedup_tbatch_t) / \
	sizeof (uint64_t))
/* batches a receive's merges keep a sub-table's log at */
#define	DCT_LOG_MAX		8
/* the zthr merges a sub-table's log that holds more batches */
#define	DCT_LOG_SOFT		16
/*
 * Batches a reader takes before it calls the rest damage, and the
 * most a sub-table's log holds.  A receive that finds no place
 * waits for the zthr to merge, and drops its batch when the merge
 * fails or a run's phase holds the zthr.
 */
#define	DCT_LOG_SLOTS		32

/* A dictionary record, by lineage, four words. */
typedef struct dsl_clonedup_tlin_phys {
	uint64_t	dlp_head;	/* head dataset object */
	uint64_t	dlp_guid;	/* its guid */
	uint64_t	dlp_from;	/* see DLP_F_FROM */
	uint64_t	dlp_flags;
} dsl_clonedup_tlin_phys_t;

#define	DLP_F_DEAD		1	/* the head is gone */
#define	DLP_F_FROM		2	/* dlp_from holds a txg */

/*
 * A group's pick before its lineage is known.  The DVA, physical
 * birth and prop find the copy the apply took instead, if the pick
 * turned out stale.
 */
typedef struct dsl_clonedup_tcand {
	dsl_clonedup_tent_t dtc_ent;	/* word 3 without lineage */
	uint64_t	dtc_objset;
	uint64_t	dtc_prop;
	dva_t		dtc_dva;
	uint64_t	dtc_birth;
} dsl_clonedup_tcand_t;

/* a lineage a run knows */
typedef struct dsl_clonedup_tlin {
	avl_node_t	dln_node;
	uint64_t	dln_idx;
	dsl_clonedup_tlin_phys_t dln_phys;
	uint32_t	dln_run;	/* DLN_* */
} dsl_clonedup_tlin_t;

#define	DLN_VISITED		0x01	/* a walk entered it */
#define	DLN_SKIPPED		0x02	/* a walk left it out */
#define	DLN_ALIVE		0x04	/* its head checked out */
#define	DLN_DIRTY		0x08	/* record to write */
#define	DLN_LEFT_OUT		0x10	/* not in LOAD's floor */

/*
 * A source record of a dups run's matching spill: a key and prop,
 * the best source the walk found by dsl_clonedup_src_better(), and
 * the best one at another place.  A second source with dcs_birth 0
 * is none.
 */
typedef struct dsl_clonedup_tsrc {
	uint64_t	dsr_key;
	uint64_t	dsr_prop;
	dsl_clonedup_src_t dsr_src[2];
} dsl_clonedup_tsrc_t;

/* A record of the takeover list, after its first word. */
typedef struct dsl_clonedup_ttake {
	uint64_t	dtk_key;
	uint64_t	dtk_prop;
	uint64_t	dtk_dsize;	/* the new block's DVA[0] */
} dsl_clonedup_ttake_t;

/*
 * A key LOOKUP found stale, or one whose group damage hid from it,
 * with the group's prop word.  The dsize is a singleton's, which the
 * order pass stores for a takeover.
 */
typedef struct dsl_clonedup_tstale {
	uint64_t	dsk_key;
	uint32_t	dsk_prop16;
	uint32_t	dsk_flags;	/* DSK_* */
	uint64_t	dsk_prop;
	uint64_t	dsk_dsize;
} dsl_clonedup_tstale_t;

#define	DSK_SHARED		0x01	/* in the shared sub-table */
#define	DSK_HIDDEN		0x02	/* damage hid the key */
#define	DSK_DSIZE		0x04	/* dsk_dsize is set */
/* the entry of sub-table s is stale */
#define	DSK_STALE(s)		(0x08U << (s))

/*
 * A key and prop of the takeover set, which the prune walk indexes.
 * DTQ_DROPPED marks one the index let go, as a place of it would
 * take the index past its budget.  DTQ_WAIT marks one whose own
 * places fit the budget.  Its records wait on the list for the next
 * prune.
 */
typedef struct dsl_clonedup_tkey {
	uint64_t	dtq_key;
	uint64_t	dtq_prop;
	uint64_t	dtq_flags;	/* DTQ_* */
} dsl_clonedup_tkey_t;

#define	DTQ_DROPPED		0x01
#define	DTQ_WAIT		0x02

/* A dataset the walk entered, and its lineage. */
typedef struct dsl_clonedup_tdslin {
	uint64_t	dsn_ds;
	uint64_t	dsn_lin;
} dsl_clonedup_tdslin_t;

/* The prune and churn record as LOAD read it. */
typedef struct dsl_clonedup_tprune {
	uint64_t	dpr_prune_alloc;
	uint64_t	dpr_prune_records;
	uint64_t	dpr_churn_txg;
	uint64_t	dpr_churn_base;
	uint64_t	dpr_churn_freed;
	uint64_t	dpr_churn_apply;
	uint64_t	dpr_end_txg;
	uint64_t	dpr_prune_due;
	uint64_t	dpr_tko[DCT_TKO_WORDS];
	uint64_t	dpr_tko_bytes;
} dsl_clonedup_tprune_t;

#define	DCT_MAX_BAD		64

/*
 * What one reader remembers: the blocks it failed to read, the
 * sub-tables it gave up on, and the bytes it read.  A reader with
 * trs_keep never gives a sub-table up.  No reader reads a block
 * that trs_also lists, see dct_bad_add().
 */
typedef struct dsl_clonedup_trs {
	uint64_t	trs_bad[DCT_MAX_BAD][2]; /* obj, blkid */
	uint_t		trs_nbad;
	boolean_t	trs_abandon[DCT_NSUB];
	boolean_t	trs_damaged;	/* met damage */
	boolean_t	trs_ent_bad;	/* listed an entry block */
	boolean_t	trs_ext;	/* a send's or a receive's */
	boolean_t	trs_keep;
	const struct dsl_clonedup_trs *trs_also;
	uint64_t	trs_bytes;	/* segment and fence bytes */
	uint64_t	trs_skips;	/* bad blocks passed over */
} dsl_clonedup_trs_t;

/*
 * A walk's spill, see "The walk's spill" in dsl_clonedup_table.c.
 * A kind of record, places (dsl_clonedup_tent_t) or sources
 * (dsl_clonedup_tsrc_t), fills one half while the zthr writes the
 * other as a sorted run.
 */
#define	DCT_SP_PLACE		0
#define	DCT_SP_SOURCE		1
#define	DCT_SP_NKIND		2

/* A sorted run: an object on "pending", or records in memory. */
typedef struct dsl_clonedup_trun {
	uint64_t	dru_obj;	/* 0 until its write syncs */
	uint64_t	dru_count;	/* records */
	void		*dru_bld;	/* its write, until synced */
	uint8_t		*dru_mem;	/* or the records */
	uint64_t	dru_memsz;
	uint64_t	dru_pos;	/* the next span's start */
} dsl_clonedup_trun_t;

typedef struct dsl_clonedup_tspk {
	uint8_t		*spk_half[2];
	uint64_t	spk_n[2];	/* records in each */
	boolean_t	spk_full[2];	/* the zthr's to write */
	uint_t		spk_fill;	/* the half the walk fills */
	uint64_t	spk_cap;	/* records that fill a half */
	uint64_t	spk_recs;	/* records the walk put */
	dsl_clonedup_trun_t *spk_runs;
	uint64_t	spk_nruns;
	uint64_t	spk_runcap;
} dsl_clonedup_tspk_t;

typedef struct dsl_clonedup_tspill {
	uint32_t	dsp_hold;	/* the walk waits */
	boolean_t	dsp_on;		/* a walk spills, or did */
	boolean_t	dsp_ready;	/* the halves are there */
	boolean_t	dsp_ended;	/* its walk ended */
	boolean_t	dsp_done;	/* every run is written */
	boolean_t	dsp_keep;	/* keep a half in memory */
	int		dsp_err;	/* it failed */
	uint64_t	dsp_kinds;	/* 1 << DCT_SP_* */
	uint64_t	dsp_gen;	/* bumped by each start */
	uint64_t	dsp_txg;	/* its walk ended in */
	uint64_t	dsp_bytes;	/* bytes in tw_mem_run */
	uint64_t	dsp_leave;	/* B leaves the index */
	boolean_t	dsp_bad;	/* a block did not read */
	uint64_t	dsp_bad_hi;	/* keys it may have held */
	struct dct_writer *dsp_w;
	zfs_btree_t	dsp_objs;	/* its objects on "pending" */
	dsl_clonedup_tspk_t dsp_k[DCT_SP_NKIND];
} dsl_clonedup_tspill_t;

/* One run's table state, see dsl_clonedup_table.c. */
typedef struct dsl_clonedup_tw {
	boolean_t	tw_active;	/* the run keeps the table */
	boolean_t	tw_kept;	/* its start took the table */
	boolean_t	tw_busy;	/* the zthr works on it */
	boolean_t	tw_orphan;	/* its run ended meanwhile */
	boolean_t	tw_walks;	/* walks at txg 0 */
	boolean_t	tw_fresh;	/* -f drops the old entries */
	boolean_t	tw_dry;		/* a dry run: reads only */
	boolean_t	tw_all;		/* scope all */
	boolean_t	tw_count_next;	/* a counting walk is due */
	boolean_t	tw_started;	/* run-wide state is read */
	boolean_t	tw_defer;	/* start waits for the zthr */
	uint64_t	tw_defer_flags;
	boolean_t	tw_defer_count;
	uint64_t	tw_policy;	/* DCT_POLICY_* to write */
	uint64_t	tw_epoch;	/* dtb_epoch at the start */
	uint64_t	tw_gen;		/* generation pinned, or 0 */

	avl_tree_t	tw_heads;	/* lineages by head */
	dsl_clonedup_tlin_t **tw_lin;	/* by index */
	uint64_t	tw_nlin;
	uint64_t	tw_lincap;
	uint64_t	tw_mem_run;	/* bytes held all run */
	/* of them, tw_stale's, tw_dslin's and LOOKUP's caches' */
	uint64_t	tw_mem_look;
	/* a spill writer's unsynced bytes, counted with tw_mem_run */
	uint64_t	tw_mem_sfly;

	boolean_t	tw_seed;	/* index from txg 0 */
	boolean_t	tw_walking;	/* the hook runs */
	boolean_t	tw_done;	/* the zthr's work is done */
	zfs_btree_t	tw_spill;	/* dsl_clonedup_tent_t */
	zfs_btree_t	tw_cand;	/* dsl_clonedup_tcand_t */
	uint64_t	tw_mem_part;	/* bytes in dcl_mem_used */
	uint64_t	tw_mem_fly;	/* and of unsynced writes */
	uint64_t	tw_mem_rd;	/* and of open readers */

	uint64_t	tw_ds_lin;	/* dataset's lineage */
	boolean_t	tw_ds_off;	/* it is clonedup=off */
	uint64_t	tw_cut;		/* its index window */
	boolean_t	tw_cut_valid;

	dsl_clonedup_trs_t tw_rs;
	/* MERGE's and the dups key filter's, see dct_prs_reset() */
	dsl_clonedup_trs_t tw_prs;

	uint64_t	tw_logseq;	/* batches before the run */
	boolean_t	tw_log_ok;	/* every TABLE took the log */
	boolean_t	tw_seed_ok;	/* each partition went in */
	uint64_t	tw_from;	/* its window for the table */
	boolean_t	tw_install_ok;	/* the last install went in */
	uint64_t	tw_install_seq;	/* install that may go in */

	dsl_clonedup_tprune_t tw_pr;	/* read at LOAD */
	boolean_t	tw_pr_valid;	/* churn of the last run */
	boolean_t	tw_fill;	/* all waits for a fill */
	zfs_btree_t	tw_stale;	/* dsl_clonedup_tstale_t */
	uint64_t	tw_stale_mem;	/* its bytes in tw_mem_run */
	zfs_btree_t	tw_dslin;	/* dsl_clonedup_tdslin_t */
	uint64_t	tw_unserved;	/* groups LOOKUP left */
	boolean_t	tw_lk_damaged;	/* LOOKUP met damage */
	boolean_t	tw_lk_short;	/* LOOKUP did not finish */
	boolean_t	tw_damage_due;	/* so prune_due stays 1 */
	dsl_clonedup_tspill_t tw_sp;	/* the walk's spill */
	boolean_t	tw_sp_match;	/* the spill walk matched */
	boolean_t	tw_span_bad;	/* its span did not read */

	boolean_t	tw_prune_room;	/* a due prune has room */
	boolean_t	tw_pruning;	/* the walk prunes */
	boolean_t	tw_prune_walked; /* the prune's walk ended */
	uint8_t		*tw_kf;		/* the dups key filter */
	uint64_t	tw_kf_bytes;
	zfs_btree_t	tw_tko;		/* dsl_clonedup_tkey_t */
	boolean_t	tw_tko_ready;	/* tw_tko is loaded */
	uint64_t	tw_tko_mem;	/* its bytes in tw_mem_run */
	uint64_t	tw_tko_loaded;	/* list records read in */
	uint64_t	tw_tko_room;	/* the takeover index's */
	uint64_t	tw_tko_left;	/* keys the index let go */
	boolean_t	tw_merged;	/* MERGE installed it all */
} dsl_clonedup_tw_t;

/* A pin on a generation, so its objects stay. */
typedef struct dsl_clonedup_tpin {
	list_node_t	dtp_node;
	uint64_t	dtp_gen;
	uint64_t	dtp_count;
} dsl_clonedup_tpin_t;

/* For the life of the pool. */
typedef struct dsl_clonedup_tbl {
	kmutex_t	dtb_lock;
	uint64_t	dtb_epoch;	/* bumped by each discard */
	uint64_t	dtb_gen;	/* the root's generation */
	boolean_t	dtb_gen_ok;	/* dtb_gen has been read */
	boolean_t	dtb_freeing;	/* frees may be left */
	list_t		dtb_pins;
	list_t		dtb_holds;	/* indirects a free read */
	dsl_clonedup_tw_t dtb_tw;
	uint64_t	dtb_sync_max;	/* DCK_TABLE_SYNC_MAX_US */
	/*
	 * Where the free pass stopped in the freeing ZAP, whether the
	 * pass that cursor is in found anything to free, the ZAP's
	 * count and the oldest pin when that pass began, and, after a
	 * pass that found nothing with neither changed, the count and
	 * the pin.  Nothing can be freed until one of those changes.
	 * Syncing context only.
	 */
	uint64_t	dtb_free_cookie;
	boolean_t	dtb_free_hits;
	uint64_t	dtb_free_scnt;
	uint64_t	dtb_free_smin;
	boolean_t	dtb_free_idle;
	uint64_t	dtb_free_cnt;
	uint64_t	dtb_free_min;
	boolean_t	dtb_stuck_retried; /* once an import */
	boolean_t	dtb_newer_seen;	/* logged, once an import */
	int		dtb_discard_err; /* logged, syncing context */
	int		dtb_merge_err;	/* logged, the zthr's merge */

	/*
	 * One receive at a time builds its write and hands it to
	 * sync, and none waits for a txg while it does.  A fold and
	 * a run's TABLE phase both rewrite range records, so they
	 * take turns too.  The flags and the counts change under
	 * dtb_lock.
	 *
	 * Installs handed to sync and not run yet: all of them, the
	 * ones that drop batches or rewrite records, the batches
	 * they add to each sub-table, and the dictionary's end after
	 * them with the lineages they add.  A receive builds on
	 * them, and leaves the merges and the fold to one that comes
	 * once they have run.
	 */
	kcondvar_t	dtb_cv;
	boolean_t	dtb_appending;
	boolean_t	dtb_ranges_busy;
	uint64_t	dtb_app_pend;
	uint64_t	dtb_app_spend;
	uint64_t	dtb_app_nadd[DCT_NSUB];
	uint64_t	dtb_app_nlin;
	list_t		dtb_app_lins;
	uint64_t	dtb_app_seq;	/* numbers each install */
	/*
	 * Bumped, in syncing context, by every change to the range
	 * records.  An install made from a view checks it.
	 */
	uint64_t	dtb_rgen;
	/*
	 * A record may have an overlay past 1/8 of its base, so the
	 * zthr looks for one to rewrite, from dtb_rewrite_key on.
	 * The flag is set and cleared with atomics, and the key is
	 * the zthr's alone.
	 */
	uint32_t	dtb_rewrite;
	uint64_t	dtb_rewrite_key;
	/*
	 * A sub-table's log may hold more than DCT_LOG_SOFT batches,
	 * so the zthr looks for batches to merge.  Set and cleared
	 * with atomics.  While dtb_merging, from the zthr's decision
	 * to merge until its install has run, a receive neither
	 * merges nor folds, and the zthr starts once the receive
	 * with dtb_app_srights, which may do both, has handed its
	 * install and no install that drops batches is in flight.
	 * dtb_lgen is bumped, in syncing context, whenever batches
	 * leave the log, and dtb_merge_fail whenever a merge of the
	 * zthr's fails, which ends the wait of a receive that found
	 * the log full.  All four under dtb_lock.  The zthr looks
	 * again once dtb_merge_txg has synced, which only it sets:
	 * after its install, after a failure, and when only installs
	 * in flight would take the log past DCT_LOG_SOFT.
	 */
	uint32_t	dtb_merge;
	boolean_t	dtb_merging;
	boolean_t	dtb_app_srights;
	uint64_t	dtb_lgen;
	uint64_t	dtb_merge_fail;
	uint64_t	dtb_merge_txg;
	/*
	 * A run ended or the pool was imported, so a stopped merge
	 * or rewrite may have left objects on rewrite_pending that
	 * no later one would free.  Set and cleared with atomics.
	 */
	uint32_t	dtb_wpclean;
	/*
	 * A merge of the log, a receive's fold or a base rewrite met
	 * a block that does not read.  None of them runs again until
	 * the hold clears: the prune that rebuilds the table, -f or
	 * the first fill clears it at run end, a discard clears it,
	 * and an import starts without it, as it lives in memory
	 * only, see dct_bg_hold().  Set and cleared with atomics.
	 */
	uint32_t	dtb_bg_hold;
	list_t		dtb_copies;	/* in-core copies for sends */
	uint_t		dtb_ncopies;
	/*
	 * Bytes sends and receives hold for the table, under
	 * dcl_lock.  Together they take at most DCT_EXT_SHARE of the
	 * cap, and a run or a pass counts no more than that against
	 * itself.  dcl_mem_used is the run's or the pass's, and each
	 * of those starts it over.
	 */
	uint64_t	dtb_mem_ext;
	uint64_t	dtb_ext_base;	/* counted ext at the cap */
	uint64_t	dtb_look_base;	/* tw_mem_look at the cap */
} dsl_clonedup_tbl_t;

/* The part of the cap sends and receives share. */
#define	DCT_EXT_SHARE(max)	((max) / 4)

/*
 * A receive's additions to the table, made during its pass and
 * written once dmu_recv_end() has taken its snapshot.  An entry's
 * lineage field holds an index into tap_heads until then, and head 0
 * stands for the dataset received into.
 */
#define	DCT_APP_HEADS		64

typedef struct dsl_clonedup_tapp {
	zfs_btree_t	tap_ents[DCT_NSUB];	/* of tent */
	uint64_t	tap_heads[DCT_APP_HEADS][2]; /* obj, guid */
	uint_t		tap_nheads;
	uint64_t	tap_used;	/* heads an entry names */
	uint64_t	tap_bytes;	/* in dcl_mem_used */
	uint64_t	tap_max;
	uint64_t	tap_lost;	/* entries over the cap */
} dsl_clonedup_tapp_t;

/* A reader's snapshot of the table, see dsl_clonedup_table.c. */
typedef struct dsl_clonedup_tview dsl_clonedup_tview_t;
typedef struct dsl_clonedup_tcopy dsl_clonedup_tcopy_t;
typedef struct dsl_clonedup_tlk dsl_clonedup_tlk_t;
typedef struct dsl_clonedup_titer dsl_clonedup_titer_t;

/* shared with dsl_clonedup.c */
uint64_t dsl_clonedup_bp_key(const blkptr_t *bp);
uint64_t dsl_clonedup_bp_prop(const blkptr_t *bp);
int32_t dsl_clonedup_bp_lboff(const blkptr_t *bp);
uint64_t dsl_clonedup_mem_max(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_mem_over(dsl_clonedup_t *dcl, uint64_t add);
boolean_t dsl_clonedup_split_wanted(dsl_clonedup_t *dcl,
    uint64_t key, uint64_t add);
void dsl_clonedup_mem_note(dsl_clonedup_t *dcl);
uint64_t dsl_clonedup_blocks_estimate(dsl_clonedup_t *dcl,
    uint64_t min_txg);
void dsl_clonedup_split(dsl_clonedup_t *dcl);

static inline uint64_t
dsl_clonedup_partition_of(uint64_t key, uint64_t shift)
{
	return (shift == 0 ? 0 : key >> (64 - shift));
}

void dsl_clonedup_table_init(dsl_clonedup_t *dcl);
void dsl_clonedup_table_fini(dsl_clonedup_t *dcl);
void dsl_clonedup_table_prop_sync(struct dsl_pool *dp, dmu_tx_t *tx);
void dsl_clonedup_table_sync(struct dsl_pool *dp, dmu_tx_t *tx);
void dsl_clonedup_table_sync_done(struct dsl_pool *dp);
uint64_t dsl_clonedup_table_min_txg(struct dsl_pool *dp,
    uint64_t flags, uint64_t min_txg);
boolean_t dsl_clonedup_table_run_start(dsl_clonedup_t *dcl,
    uint64_t flags, boolean_t count, dmu_tx_t *tx);
void dsl_clonedup_table_pickup(dsl_clonedup_t *dcl, dmu_tx_t *tx);
void dsl_clonedup_table_run_end(dsl_clonedup_t *dcl,
    boolean_t complete, dmu_tx_t *tx);
boolean_t dsl_clonedup_table_active(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_walks(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_seeding(dsl_clonedup_t *dcl);
uint64_t dsl_clonedup_table_floor(dsl_clonedup_t *dcl);
void dsl_clonedup_table_walk_start(dsl_clonedup_t *dcl);
void dsl_clonedup_table_walk_end(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_walking(dsl_clonedup_t *dcl);
void dsl_clonedup_table_part_reset(dsl_clonedup_t *dcl);
void dsl_clonedup_table_part_end(dsl_clonedup_t *dcl, uint64_t part,
    uint64_t shift, dmu_tx_t *tx);
boolean_t dsl_clonedup_table_work(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_bg_work(dsl_clonedup_t *dcl);
void dsl_clonedup_table_bg_clean(dsl_clonedup_t *dcl);
void dsl_clonedup_table_log_merge(dsl_clonedup_t *dcl, zthr_t *zthr);
void dsl_clonedup_table_rewrite(dsl_clonedup_t *dcl, zthr_t *zthr);
boolean_t dsl_clonedup_table_done(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_count_next(dsl_clonedup_t *dcl);
void dsl_clonedup_table_count_start(dsl_clonedup_t *dcl);
void dsl_clonedup_table_zthr(dsl_clonedup_t *dcl, zthr_t *zthr);
void dsl_clonedup_table_ds(dsl_clonedup_t *dcl,
    struct dsl_dataset *ds, uint64_t mode);
uint64_t dsl_clonedup_table_cut(dsl_clonedup_t *dcl);
uint64_t dsl_clonedup_table_start(dsl_clonedup_t *dcl);
void dsl_clonedup_table_due(dsl_clonedup_t *dcl, dmu_tx_t *tx);
uint64_t dsl_clonedup_table_reserve(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_dups(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_filling(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_unserved(dsl_clonedup_t *dcl);
void dsl_clonedup_table_lookup_done(dsl_clonedup_t *dcl,
    dmu_tx_t *tx);
void dsl_clonedup_table_visit(dsl_clonedup_t *dcl, const blkptr_t *bp,
    const zbookmark_phys_t *zb, const struct dnode_phys *dnp,
    struct dsl_dataset *ds);
void dsl_clonedup_table_trim(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_parts(dsl_clonedup_t *dcl, uint64_t key,
    uint64_t shift);
void dsl_clonedup_table_group(dsl_clonedup_t *dcl, uint64_t gen,
    uint64_t key, uint64_t prop, const dsl_clonedup_src_t *src);
void dsl_clonedup_table_single(dsl_clonedup_t *dcl, uint64_t gen,
    const dsl_clonedup_entry_t *ie);
boolean_t dsl_clonedup_table_lost(dsl_clonedup_t *dcl, uint64_t key,
    uint64_t prop, const dva_t *dva, uint64_t birth,
    dsl_clonedup_src_t *src);
boolean_t dsl_clonedup_table_scrub_bp(const blkptr_t *bp,
    const zbookmark_phys_t *zb);
void dsl_clonedup_table_spill_start(dsl_clonedup_t *dcl,
    uint64_t kinds, boolean_t keep, uint64_t leave);
void dsl_clonedup_table_spill_add(dsl_clonedup_t *dcl, int kind,
    const void *rec);
boolean_t dsl_clonedup_table_spill_end(dsl_clonedup_t *dcl,
    dmu_tx_t *tx);
void dsl_clonedup_table_spill_drop(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_spill_hold(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_spill_room(dsl_clonedup_t *dcl,
    uint64_t bytes);
void dsl_clonedup_table_src_end(dsl_clonedup_t *dcl, dmu_tx_t *tx);
void dsl_clonedup_table_match_set(dsl_clonedup_t *dcl,
    boolean_t spill);
boolean_t dsl_clonedup_table_matched(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_prunes(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_rode(dsl_clonedup_t *dcl);
uint64_t dsl_clonedup_table_ride_bytes(dsl_clonedup_t *dcl);
uint64_t dsl_clonedup_table_kf_bytes(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_ride_prep(dsl_clonedup_t *dcl);
void dsl_clonedup_table_ride_start(dsl_clonedup_t *dcl,
    uint64_t kinds, boolean_t keep, uint64_t leave);
uint64_t dsl_clonedup_table_tko_room(dsl_clonedup_t *dcl);
void dsl_clonedup_table_prune_start(dsl_clonedup_t *dcl);
void dsl_clonedup_table_prune_end(dsl_clonedup_t *dcl, dmu_tx_t *tx);
boolean_t dsl_clonedup_table_prune_walked(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_merged(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_table_tko_has(dsl_clonedup_t *dcl,
    uint64_t key, uint64_t prop);
void dsl_clonedup_table_tko_drop(dsl_clonedup_t *dcl, uint64_t key,
    uint64_t prop, boolean_t wait);

/* readers, for sends and receives */
uint64_t dsl_clonedup_tprop16(uint64_t prop);
int dsl_clonedup_tview_open(dsl_clonedup_t *dcl,
    dsl_clonedup_tview_t **vp);
void dsl_clonedup_tview_close(dsl_clonedup_tview_t *v);
boolean_t dsl_clonedup_tview_stale(dsl_clonedup_tview_t *v);
uint64_t dsl_clonedup_tview_entries(const dsl_clonedup_tview_t *v,
    int sub);
uint64_t dsl_clonedup_tview_levels(const dsl_clonedup_tview_t *v,
    int sub);
uint64_t dsl_clonedup_tview_span_bytes(const dsl_clonedup_tview_t *v,
    int sub, uint64_t lo, uint64_t bits);
boolean_t dsl_clonedup_tview_all(const dsl_clonedup_tview_t *v);
int dsl_clonedup_tview_lineage(dsl_clonedup_tview_t *v, uint64_t lin,
    dsl_clonedup_tlin_phys_t *ph);
int dsl_clonedup_tview_find_lineage(dsl_clonedup_tview_t *v,
    uint64_t head, uint64_t guid, uint64_t *linp);
uint64_t dsl_clonedup_tview_dict(const dsl_clonedup_tview_t *v,
    uint64_t *nlinp);
uint64_t dsl_clonedup_tview_epoch(const dsl_clonedup_tview_t *v);
void dsl_clonedup_table_mem(dsl_clonedup_t *dcl, int64_t delta);
uint64_t dsl_clonedup_table_mem_left(dsl_clonedup_t *dcl);
uint64_t dsl_clonedup_table_ext(dsl_clonedup_t *dcl);
uint64_t dsl_clonedup_table_fly(dsl_clonedup_t *dcl);
uint64_t dsl_clonedup_table_rd(dsl_clonedup_t *dcl);
void dsl_clonedup_tview_unpin(dsl_clonedup_tview_t *v);
boolean_t dsl_clonedup_tview_repin(dsl_clonedup_tview_t *v);
dsl_clonedup_tlk_t *dsl_clonedup_tlk_create(dsl_clonedup_t *dcl,
    dsl_clonedup_trs_t *rs);
void dsl_clonedup_tlk_destroy(dsl_clonedup_tlk_t *lk);
int dsl_clonedup_tlk_find(dsl_clonedup_tlk_t *lk,
    dsl_clonedup_tview_t *v, int sub, uint64_t key, uint64_t prop16,
    dsl_clonedup_tent_t *e);
dsl_clonedup_titer_t *dsl_clonedup_titer_open(dsl_clonedup_t *dcl,
    dsl_clonedup_trs_t *rs, dsl_clonedup_tview_t *v, int sub,
    uint64_t lo, uint64_t bits);
boolean_t dsl_clonedup_titer_next(dsl_clonedup_titer_t *it,
    dsl_clonedup_tent_t *e);
void dsl_clonedup_titer_close(dsl_clonedup_titer_t *it);
dsl_clonedup_tcopy_t *dsl_clonedup_tcopy_hold(dsl_clonedup_t *dcl);
dsl_clonedup_tcopy_t *dsl_clonedup_tcopy_load(dsl_clonedup_t *dcl,
    dsl_clonedup_trs_t *rs, uint64_t max);
void dsl_clonedup_tcopy_rele(dsl_clonedup_t *dcl,
    dsl_clonedup_tcopy_t *c);
boolean_t dsl_clonedup_tcopy_find(const dsl_clonedup_tcopy_t *c,
    uint64_t key, uint64_t prop16, dsl_clonedup_tent_t *e);
uint_t dsl_clonedup_tcopy_count(dsl_clonedup_t *dcl);

/* a receive's additions */
void dsl_clonedup_tapp_init(dsl_clonedup_tapp_t *ap, uint64_t max);
void dsl_clonedup_tapp_fini(dsl_clonedup_t *dcl,
    dsl_clonedup_tapp_t *ap);
int dsl_clonedup_tapp_head(dsl_clonedup_tapp_t *ap, uint64_t head,
    uint64_t guid);
void dsl_clonedup_tapp_add(dsl_clonedup_t *dcl,
    dsl_clonedup_tapp_t *ap, int sub, const dsl_clonedup_tent_t *e);
int dsl_clonedup_table_append(dsl_clonedup_t *dcl,
    dsl_clonedup_tapp_t *ap);

/* for zdb */
typedef void dsl_clonedup_table_obj_cb_t(uint64_t obj, void *arg);
int dsl_clonedup_table_objects(objset_t *mos,
    dsl_clonedup_table_obj_cb_t *cb, void *arg);

#ifdef	__cplusplus
}
#endif

#endif	/* _SYS_DSL_CLONEDUP_TABLE_H */
