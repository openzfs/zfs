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

#ifndef	_SYS_DSL_CLONEDUP_H
#define	_SYS_DSL_CLONEDUP_H

#include <sys/zfs_context.h>
#include <sys/avl.h>
#include <sys/dmu.h>
#include <sys/spa.h>
#include <sys/bitops.h>
#include <sys/zthr.h>
#include <sys/wmsum.h>
#include <sys/txg.h>
#include <sys/btree.h>

#ifdef	__cplusplus
extern "C" {
#endif

struct dsl_pool;
struct dnode_phys;
struct dsl_scan_phys;

typedef pool_clonedup_phase_t dsl_clonedup_phase_t;

/*
 * Progress of a clonedup run, stored as a uint64 array under
 * DMU_POOL_CLONEDUP_SCAN in the pool directory.  Every member is a
 * uint64_t so the array byteswaps as a whole.  A reader ignores a
 * stored array of another length.
 */
typedef struct dsl_clonedup_phys {
	uint64_t dclp_version;
	uint64_t dclp_state;		/* dsl_scan_state_t */
	uint64_t dclp_flags;		/* DSF_CLONEDUP_* */
	uint64_t dclp_phase;		/* pool_clonedup_phase_t */
	uint64_t dclp_partition_shift;	/* log2 of partition count */
	uint64_t dclp_partition;	/* partition being worked */
	uint64_t dclp_min_txg;
	uint64_t dclp_max_txg;
	uint64_t dclp_start_time;
	uint64_t dclp_end_time;
	/* max_txg of the last complete run */
	uint64_t dclp_last_txg;
	uint64_t dclp_blocks_examined;
	uint64_t dclp_blocks_indexed;
	uint64_t dclp_groups;
	uint64_t dclp_candidates;
	uint64_t dclp_applied;
	uint64_t dclp_bytes_saved;
	uint64_t dclp_bytes_saved_snapheld;
	uint64_t dclp_skipped_stale;
	uint64_t dclp_skipped_dirty;
	uint64_t dclp_skipped_differs;
	uint64_t dclp_skipped_busy;
	uint64_t dclp_skipped_policy;
	uint64_t dclp_skipped_other;
	/* end of the scrub whose scan record a run took over */
	uint64_t dclp_scrub_end;
	uint64_t dclp_filter_slots;	/* 0 if no pre-pass ran */
	uint64_t dclp_planned_entries;	/* 2*A + B of the pre-pass */
	uint64_t dclp_filter_seen;	/* blocks the pre-pass saw */
	uint64_t dclp_keep_pct;		/* percent the filter kept */
	/* A at the run's setup, see dsl_clonedup_run_setup() */
	uint64_t dclp_alloc;
	uint64_t dclp_new_bytes;	/* n, the window's dsize */
	uint64_t dclp_freed_dsize;	/* f, the applies' frees */
	uint64_t dclp_tflags;		/* DCLP_TF_* */
} dsl_clonedup_phys_t;

/* dclp_tflags: the table's state of a run, kept for a restart */
#define	DCLP_TF_NFINAL		0x01	/* dclp_new_bytes is final */
#define	DCLP_TF_DUE		0x02	/* the prune is due */
#define	DCLP_TF_RIDING		0x04	/* it rides the match walk */
#define	DCLP_TF_COUNTED		0x08	/* the run counted its keys */
#define	DCLP_TF_MERGED		0x10	/* the prune's MERGE ended */
#define	DCLP_TF_HELD		0x20	/* a TABLE held its range */

#define	DSL_CLONEDUP_PHYS_VERSION	1

/* most partitions a run splits its key space into, as a shift */
#define	DCL_MAX_PARTITION_SHIFT	32
#define	DSL_CLONEDUP_PHYS_NUMINTS \
	(sizeof (dsl_clonedup_phys_t) / sizeof (uint64_t))

/*
 * The block properties a clone must match, in one word, so that
 * entries with equal checksum and equal properties sort next to each
 * other.  The word is blk_prop with only its LSIZE, PSIZE, COMPRESS,
 * CHECKSUM and BYTEORDER fields kept.  The DVA count goes in the TYPE
 * field, which the mask clears.
 */
#define	DCE_PROP_FIELD(lo, len)	BF64_ENCODE(UINT64_MAX, lo, len)
#define	DCE_PROP_BP_MASK \
	(DCE_PROP_FIELD(0, SPA_LSIZEBITS) | \
	DCE_PROP_FIELD(16, SPA_PSIZEBITS) | \
	DCE_PROP_FIELD(32, SPA_COMPRESSBITS) | \
	DCE_PROP_FIELD(40, 8) | DCE_PROP_FIELD(63, 1))
#define	DCE_PROP_SET_NDVAS(p, x)	BF64_SET((p), 48, 2, x)

/*
 * dce_lboff and dcs_lboff hold BP_GET_BIRTH() less the physical
 * birth.  zfs rewrite -P makes it negative.  A difference that does
 * not fit above INT32_MIN is stored as DCE_LBOFF_NONE, and such a
 * block gets no entry in the clonedup table.
 */
#define	DCE_LBOFF_NONE		INT32_MIN

/* dce_flags and dcs_flags */
#define	DCE_F_SNAPHELD		0x01	/* held by a snapshot */
#define	DCE_F_SRCONLY		0x02	/* clonedup=source dataset */
#define	DCE_F_MAYBE_SHARED	0x04	/* brt_maybe_exists() true */
#define	DCE_F_ZVOL		0x08	/* DMU_OT_ZVOL object */
#define	DCE_F_SPECIAL		0x10	/* DVA[0] on special class */
#define	DCE_F_REPEAT		0x20	/* block counted already */
#define	DCE_F_REMOVED		0x40	/* DVA[0] on a removed vdev */
#define	DCE_F_KEPT		0x80	/* held at another locator */

/*
 * A block older than the run's window that matched a group.  It is
 * the preferred clone source for that group, unless a copy in the
 * group outranks it as dsl_clonedup_src_serves() says, and hangs off
 * the group's first entry.
 */
typedef struct dsl_clonedup_src {
	dva_t		dcs_dva;	/* DVA[0] */
	uint64_t	dcs_birth;	/* physical birth */
	uint64_t	dcs_objset;
	uint64_t	dcs_object;
	uint64_t	dcs_blkid;
	uint16_t	dcs_blkszsec;
	uint8_t		dcs_dntype;
	uint8_t		dcs_flags;
	int32_t		dcs_lboff;	/* see DCE_LBOFF_NONE */
} dsl_clonedup_src_t;

/*
 * One block born inside the run's window.  Sorted by key, prop, DVA,
 * birth and locator, so a group of equal-content candidates is a run
 * of adjacent entries.
 */
typedef struct dsl_clonedup_entry {
	avl_node_t	dce_node;
	uint64_t	dce_key;	/* cityhash4 of blk_cksum */
	uint64_t	dce_prop;	/* DCE_PROP_* */
	dva_t		dce_dva;	/* DVA[0] */
	uint64_t	dce_birth;	/* physical birth */
	uint64_t	dce_objset;
	uint64_t	dce_object;
	uint64_t	dce_blkid;
	uint16_t	dce_blkszsec;
	uint8_t		dce_dntype;
	uint8_t		dce_flags;
	int32_t		dce_lboff;	/* see DCE_LBOFF_NONE */
	/*
	 * Group source.  In the index only a group's first entry
	 * holds it; in the apply tree every entry holds its own copy.
	 */
	dsl_clonedup_src_t *dce_src;
} dsl_clonedup_entry_t;

struct zfs_clonedup_dst;
struct zfs_clonedup_spin;
struct dsl_dataset;
struct dsl_dir;
struct dsl_clonedup_tbl;
struct dsl_clonedup_rctx;

/* counters exported as the kstat zfs/<pool>/clonedup */
typedef enum dsl_clonedup_kstat_id {
	DCK_VERIFY_READS,	/* blocks read to verify candidates */
	DCK_VERIFY_BYTES,
	DCK_VERIFY_PASSES,	/* verify passes that read pairs */
	/* failed verify reads, by what the recheck found */
	DCK_VERIFY_RECHECK_STALE,
	DCK_VERIFY_RECHECK_DIRTY,
	DCK_VERIFY_RECHECK_OTHER,
	DCK_VERIFY_LOCK_WAITS,	/* waits for a lock holder */
	DCK_SIBLING_WAITS,	/* waits for another worker */
	DCK_CLONES,		/* blocks redirected to a survivor */
	DCK_PUNCHED,		/* all-zero blocks turned to holes */
	DCK_YIELDS,		/* yield requests that found a hold */
	DCK_YIELD_WAITS,	/* holds delayed by a yield */
	DCK_INDEX_WALKS,
	DCK_MATCH_WALKS,
	DCK_DST_MOUNTED,	/* destinations opened as files */
	DCK_DST_ZVOL,		/* destinations opened as volumes */
	DCK_DST_OWNED,		/* destinations opened by ownership */
	DCK_BATCHES,		/* transactions carrying clones */
	DCK_KEY_COLLISIONS,	/* key matched, checksum did not */
	DCK_CKSUM_COLLISIONS,	/* checksum matched, data did not */
	DCK_MEM_PEAK,		/* most index and filter bytes */
	DCK_CANCELED_RUNS,	/* runs ended before finishing */
	DCK_WALK_RESUMES,	/* walks resumed in a later txg */
	DCK_COUNT_WALKS,	/* counting pre-passes run */
	DCK_FILTER_DROPPED,	/* blocks the filter kept out */
	DCK_FILTER_BYTES,	/* bytes of the filters runs took */
	DCK_RECV_RUNS,		/* passes run by zfs receive -k */
	DCK_TABLE_WALKS,	/* walks the table hook ran in */
	DCK_TABLE_LOADED,	/* table entries read into a run */
	DCK_TABLE_ADDED,	/* entries a run added */
	DCK_TABLE_DROPPED,	/* entries a run dropped */
	DCK_TABLE_REHOME_SET,	/* entries given the re-home bit */
	DCK_TABLE_REHOME_MOVED,	/* entries moved by the bit */
	DCK_TABLE_SPILLED,	/* places kept for entries to add */
	DCK_TABLE_NO_ENTRY,	/* blocks no entry can hold */
	DCK_TABLE_BYTES,	/* table bytes written */
	DCK_TABLE_SYNC_MAX_US,	/* longest table write sync task */
	DCK_TABLE_DAMAGED,	/* table blocks a reader skipped */
	DCK_TABLE_ABANDONED,	/* sub-tables a reader gave up */
	DCK_TABLE_FREED,	/* retired table objects freed */
	DCK_TABLE_STUCK,	/* objects a free could not read */
	DCK_TABLE_LOOKUPS,	/* point lookups by sends, receives */
	DCK_TABLE_COPIES,	/* in-core copies sends loaded */
	DCK_TABLE_SEND_BYTES,	/* table bytes sends read */
	DCK_TABLE_RECV_BYTES,	/* table bytes receive -K read */
	DCK_TABLE_APPENDS,	/* receive writes installed */
	DCK_TABLE_APPEND_LOST,	/* receive writes dropped */
	DCK_TABLE_APPEND_RUN_LOST, /* of those, behind a run */
	DCK_TABLE_MERGES,	/* adjacent log batches joined */
	DCK_TABLE_FOLDS,	/* ranges the log folded into */
	DCK_TABLE_REWRITES,	/* bases the zthr rewrote */
	DCK_TABLE_BG_MERGES,	/* log batches the zthr joined */
	DCK_TABLE_BEHIND,	/* runs that left it behind */
	DCK_FULL_WALKS,		/* walks a run began at txg 0 */
	DCK_TABLE_MATCHES,	/* groups LOOKUP gave a source */
	DCK_TABLE_MATCH_STALE,	/* entries a resolve found stale */
	DCK_TABLE_PRUNES_DEFERRED, /* prunes that waited */
	DCK_SPILL_BYTES,	/* bytes walks wrote to spills */
	DCK_SPILL_PASSES,	/* merge passes over a spill */
	DCK_SPILL_STALE,	/* spill sources a check refused */
	DCK_TABLE_TAKEOVERS,	/* records put on the takeover list */
	DCK_TABLE_TAKEOVERS_DROPPED, /* records dropped, not cloned */
	DCK_TABLE_CHURN,	/* churn_freed after the last run */
	DCK_SEND_HINTS,		/* DRR_WRITE records with a hint */
	DCK_SEND_HINT_SKIPS,	/* entries that gave no hint */
	DCK_SEND_NO_TABLE,	/* sends the cap left no table */
	DCK_RECV_WAITS,		/* clone batches that waited */
	DCK_RECV_HINT_BAD,	/* hints the checks dropped */
	DCK_RECV_HINT_LOST,	/* hints over the memory cap */
	DCK_RECV_ENTRY_LOST,	/* table entries over the cap */
	DCK_RECV_HINT_CLONES,	/* blocks cloned from a hint */
	DCK_RECV_TABLE_CLONES,	/* blocks cloned from the table */
	DCK_RECV_MISS_NONE,	/* -K: no entry */
	DCK_RECV_MISS_HEADONLY,	/* -K: no snapshot holds it */
	DCK_RECV_MISS_DEAD,	/* the named place is gone */
	DCK_RECV_MISS_REJECTED,	/* checks or the batch refused */
	DCK_RECV_MISS_WAIT,	/* the wait for a txg ended */
	DCK_RECV_MISS_UNRESOLVED, /* a hint's snapshot not found */
	DCK_NUM
} dsl_clonedup_kstat_id_t;

#define	DCL_BUMP(dcl, id, n)	wmsum_add(&(dcl)->dcl_wsums[id], (n))

/* where a block lives, for the apply's debug lines */
typedef struct dsl_clonedup_loc {
	uint64_t	l_objset;
	uint64_t	l_object;
	uint64_t	l_blkid;
} dsl_clonedup_loc_t;

/* one destination block waiting for its batch transaction */
typedef struct dsl_clonedup_pend {
	struct zfs_clonedup_dst *dcp_dst;
	void		*dcp_lock;	/* range lock, if held */
	void		*dcp_sref;	/* source's lock */
	uint64_t	dcp_blkid;
	uint64_t	dcp_blksz;
	uint64_t	dcp_sobject;
	uint64_t	dcp_sblkid;
	blkptr_t	dcp_sbp;
	uint64_t	dcp_dasize;
	uint64_t	dcp_dobject;
	blkptr_t	dcp_dbp;
	dva_t		dcp_odva;	/* DVA before a remap */
	struct abd	*dcp_sabd;	/* source, one per group */
	struct abd	*dcp_dabd;
	int		dcp_serr;
	int		dcp_derr;
	int		dcp_cerr;	/* a clone's refusal */
	boolean_t	dcp_sowner;	/* issued the source read */
	boolean_t	dcp_locked;	/* read by this pass */
	boolean_t	dcp_punch;
	boolean_t	dcp_trusted;	/* checksums prove equality */
	boolean_t	dcp_drop;	/* done, or failed */
	boolean_t	dcp_retry;	/* clone lock was taken */
	boolean_t	dcp_held;	/* covered by a tx hold */
	uint_t		dcp_waits;	/* verify lock waits */
	boolean_t	dcp_src_punch;	/* punch the source if zero */
	uint64_t	dcp_fsize;	/* f's bytes if it applies */
} dsl_clonedup_pend_t;

/*
 * Clones waiting on their transactions.  A batch stays within one
 * destination dataset and one source dataset, so the pair the yield
 * handshake publishes cannot change while it is open, and the batch
 * costs at most one previous-txg wait per transaction instead of one
 * per block.
 */
typedef struct dsl_clonedup_batch {
	uint64_t	dcb_dsobj;	/* destination dataset */
	uint64_t	dcb_srcobj;	/* source dataset */
	objset_t	*dcb_os;	/* destination objset */
	objset_t	*dcb_sos;	/* source objset */
	boolean_t	dcb_src_stable;	/* source cannot change */
	boolean_t	dcb_dryrun;	/* count, never clone */
	boolean_t	dcb_window;	/* source has no lock */
	uint_t		dcb_count;
	uint_t		dcb_ndst;	/* handles to close */
	uint_t		dcb_max;
	dsl_clonedup_pend_t *dcb_pend;
	struct zfs_clonedup_dst **dcb_dsts;
	uint64_t	*dcb_dstobj;	/* object of each handle */
	uint32_t	*dcb_dsthash;	/* bucket to slot + 1 */
	uint32_t	*dcb_dstnext;	/* slot to next slot + 1 */
	uint_t		dcb_dstmask;	/* buckets - 1 */
} dsl_clonedup_batch_t;

#define	DCL_MAX_WORKERS	64

/* an owner a verify window refused, see dsl_clonedup_src_held() */
typedef struct dsl_clonedup_want {
	list_node_t	dcy_node;
	uint64_t	dcy_dsobj;
	int64_t		dcy_since;	/* refused first at */
	int64_t		dcy_lease;	/* wanted until */
} dsl_clonedup_want_t;

/*
 * The checksum of dcz_size zero bytes under one checksum function
 * and byte order.  A dcz_size of 0 marks an unused slot.
 */
typedef struct dsl_clonedup_zcksum {
	zio_cksum_t	dcz_cksum;
	uint64_t	dcz_size;
	uint8_t		dcz_func;
	uint8_t		dcz_bswap;
} dsl_clonedup_zcksum_t;

#define	DCL_ZCKSUM_SLOTS	8

typedef struct dsl_clonedup_worker {
	dsl_clonedup_batch_t dcw_batch;
	struct zfs_clonedup_dst *dcw_dst; /* cached destination */
	uint64_t	dcw_dst_objset;
	uint64_t	dcw_dst_object;
	struct dsl_dataset *dcw_src_ds; /* cached source dataset */
	objset_t	*dcw_src_os;
	uint64_t	dcw_src_objset;
	struct zfs_clonedup_spin *dcw_spin; /* source pin */
	uint64_t	dcw_spin_for;	/* kept for this dst */
	/* source for a split group */
	boolean_t	dcw_group_src_valid;
	uint64_t	dcw_group_key;
	uint64_t	dcw_group_prop;
	dsl_clonedup_src_t dcw_group_src;
	/* see dsl_clonedup_group_next() and _kind() */
	dsl_clonedup_src_t dcw_group_next;
	uint8_t		dcw_group_kind;
	boolean_t	dcw_group_mixed;
	boolean_t	dcw_group_nolive; /* no live copy left */
	/* see dsl_clonedup_group_spec() */
	dsl_clonedup_src_t dcw_group_spec;
	boolean_t	dcw_group_spec_walked;
	uint64_t	dcw_held_src;	/* dataset held, or being */
	uint64_t	dcw_held_dst;	/* acquired, by this worker */
	uint64_t	dcw_window;	/* source a verify reads */
	uint64_t	dcw_queued_src;	/* source a batch reads */
	uint64_t	dcw_busy_dst;	/* busy destination */
	int64_t		dcw_busy_until;	/* until this lbolt */
	uint64_t	dcw_claim_dst;	/* claimed dataset */
	avl_tree_t	dcw_dscache;	/* per-dataset answers */
	uint64_t	dcw_dscache_txg;
	boolean_t	dcw_dscache_ready;
	kthread_t	*dcw_dscache_owner; /* the thread using it */
	uint64_t	dcw_gen;	/* dcl_gen it serves */
	/* zero checksums, the oldest replaced first */
	dsl_clonedup_zcksum_t dcw_zcksum[DCL_ZCKSUM_SLOTS];
	uint_t		dcw_zcksum_next;
} dsl_clonedup_worker_t;

/*
 * Counting pre-pass.  Two bits a slot, four slots a byte, indexed by
 * the block key: never seen, seen once, seen twice or more.  A key
 * that never repeats cannot pair with anything, so phase 1 declines
 * to store an entry for it.
 *
 * A slot is shared by unrelated keys.  That reports a block as
 * repeated when it is not, which costs one index entry, the cost of
 * every block without the filter.  It never reports a repeated key
 * as unique, so nothing that could pair is lost.
 *
 * dcf_once counts slots that went from one to two and dcf_extra
 * counts blocks that landed on a slot already at two, so
 * 2 * dcf_once + dcf_extra is exactly how many entries phase 1 will
 * store.  That is known before the index is allocated.
 */
typedef struct dsl_clonedup_filter {
	uint8_t		*dcf_bits;
	uint64_t	dcf_slots;	/* power of two */
	uint64_t	dcf_bytes;
	uint64_t	dcf_once;	/* A: slots at two */
	uint64_t	dcf_extra;	/* B: blocks past two */
	uint64_t	dcf_seen;	/* blocks offered */
} dsl_clonedup_filter_t;

typedef struct dsl_clonedup {
	struct dsl_pool	*dcl_dp;
	kmutex_t	dcl_lock;
	dsl_clonedup_phys_t dcl_phys;
	dsl_clonedup_phys_t dcl_phys_written;	/* the copy on disk */
	boolean_t	dcl_index_active;
	uint64_t	dcl_gen;	/* bumped by index_destroy */
	uint_t		dcl_apply_busy;	/* workers holding work */
	avl_tree_t	dcl_index;
	uint64_t	dcl_nentries;
	uint64_t	dcl_apply_total;
	uint64_t	dcl_nsrc;
	uint64_t	dcl_mem_used;
	uint64_t	dcl_mem_max;
	/* index entries after the first of their group */
	uint64_t	dcl_nrepeat;
	/* groups of two entries or more with a phase two source */
	uint64_t	dcl_nnext;
	/* groups, and groups of two entries or more, in the index */
	uint64_t	dcl_ngroups;
	uint64_t	dcl_nmulti;
	/* the largest group measured, see dsl_clonedup_big_group() */
	uint64_t	dcl_big_key;
	uint64_t	dcl_big_bytes;
	/* the walk must end for a count, see dsl_clonedup_cuts() */
	boolean_t	dcl_cut;
	/* MATCH is the spill walk, or waits for its runs */
	boolean_t	dcl_spill_walk;
	/* the zthr prepares the spill walk, which has not started */
	boolean_t	dcl_spill_prep;
	/* a restart counts again and keeps its partitions */
	boolean_t	dcl_recount;
	uint64_t	dcl_mem_peak;	/* DCK_MEM_PEAK */
	uint64_t	dcl_splits;
	dsl_clonedup_filter_t *dcl_filter;
	/*
	 * The walk that sums n: S, the blocks the BRT shares, by
	 * DVA[0], the bytes its leaves take in the cap, the sum so
	 * far without S, and the BRT lookups.  The scan's thread
	 * only.
	 */
	zfs_btree_t	dcl_nsum;
	uint64_t	dcl_nsum_bytes;
	uint64_t	dcl_nsum_n;
	uint64_t	dcl_nsum_lookups;
	/* the BRT lookups of the run's applies for f */
	uint64_t	dcl_flookups;

	/* a receive-time pass owns the index while these are set */
	objset_t	*dcl_recv_os;
	uint64_t	dcl_recv_dsobj;
	/* the record a pass saved, for status to report */
	dsl_clonedup_phys_t *dcl_recv_saved;

	/*
	 * What one apply worker holds while it works: its batch, the
	 * handles it has open and the source it picked for a split
	 * group.  These belong to the worker, not the run, so more
	 * than one worker can apply at once.
	 */
	dsl_clonedup_worker_t dcl_w;
	/*
	 * Live apply workers.  A fixed array, so a reader never races
	 * a reallocation.  dcl_nworkers changes under dcl_yield_lock,
	 * which a yield holds while it walks the array, and a worker
	 * is freed only once the count no longer covers it.  Workers
	 * read the array under dcl_lock while it stands still.
	 */
	dsl_clonedup_worker_t *dcl_workers[DCL_MAX_WORKERS];
	uint_t		dcl_nworkers;

	/* verify reads in flight, see dsl_clonedup_verify_limit() */
	kmutex_t	dcl_verify_lock;
	kcondvar_t	dcl_verify_cv;
	uint64_t	dcl_verify_inflight;

	/* apply state the workers share, written under dcl_lock */
	uint64_t	dcl_apply_txg;	/* newest txg counted */
	uint64_t	dcl_apply_in_txg; /* blocks counted in it */
	/* growth dsl_clonedup_quota_take() booked, by dsl_dir */
	avl_tree_t	dcl_qdirs;
	/* growth applied, see dsl_clonedup_space_towrite() */
	uint64_t	dcl_towrite[TXG_SIZE];
	uint64_t	dcl_towrite_txg[TXG_SIZE];
	uint64_t	dcl_pass_rate;	/* verify bytes per ms */
	avl_tree_t	dcl_apply;	/* entries in apply order */
	avl_tree_t	dcl_punch;	/* zero sources to punch */
	avl_tree_t	dcl_dry;	/* what a dry run took */
	boolean_t	dcl_apply_ready; /* order pass has run */
	/* per group, see dsl_clonedup_gsrc_t */
	avl_tree_t	dcl_gsrc;
	/* last block taken; birth 0 is none */
	dva_t		dcl_take_dva;
	uint64_t	dcl_take_birth;
	/* last block a source-only ref named; birth 0 is none */
	dva_t		dcl_kept_dva;
	uint64_t	dcl_kept_birth;
	/* the walk's dsl_clonedup_unchanged() answers, by dsl_dir */
	avl_tree_t	dcl_unch;
	uint64_t	dcl_unch_txg;	/* the txg they hold for */
	/* apply entries at a locator another already holds */
	uint64_t	dcl_apply_shared;
	struct zthr	*dcl_zthr;
	uint_t		dcl_apply_stop;	/* the zthr saw its cancel */
	uint_t		dcl_apply_running; /* live taskq workers */
	kcondvar_t	dcl_apply_cv;	/* one of them has finished */

	/* yield handshake, see dsl_clonedup_yield_begin() */
	kmutex_t	dcl_yield_lock;
	kcondvar_t	dcl_yield_cv;
	uint_t		dcl_yield_pause; /* operations in progress */
	int64_t		dcl_yield_lease; /* nudged off until */
	int64_t		dcl_yield_since; /* nudges began at */
	/* owners waiting, see dsl_clonedup_src_held() */
	list_t		dcl_wants;

	kstat_t		*dcl_ksp;
	kstat_named_t	dcl_kstat[DCK_NUM];
	wmsum_t		dcl_wsums[DCK_NUM];
	uint32_t	dcl_dbg_left;	/* dbgmsg lines left in run */

	/* the clonedup table, see dsl_clonedup_table.c */
	struct dsl_clonedup_tbl *dcl_tbl;
	/* a receive pass's hints and additions, while it runs */
	struct dsl_clonedup_rctx *dcl_recv_cd;
} dsl_clonedup_t;

/* outcome of one destination block */
typedef enum zfs_clonedup_result {
	ZCR_APPLIED,
	ZCR_SRC_STALE,
	ZCR_SRC_DIRTY,
	ZCR_DST_STALE,
	ZCR_DST_DIRTY,
	ZCR_ERROR,
	ZCR_QUEUED,
} zfs_clonedup_result_t;

/*
 * Whether an error from reading a block pointer means that the block
 * moved.  ENOENT is an object that is gone, and ESTALE one that no
 * longer holds the block at the size the walk saw.  Any other error,
 * an I/O error included, counts as other.
 */
static inline boolean_t
dsl_clonedup_err_moved(int err)
{
	return (err == ENOENT || err == ESTALE);
}

/*
 * Destination side of the apply, implemented in zfs_clonedup_apply.c
 * (kernel only; libzpool stubs return ENOTSUP).  A handle is a file
 * in a mounted filesystem, a block device of an open volume, or an
 * object of a dataset the apply thread owns.
 */
typedef struct zfs_clonedup_dst zfs_clonedup_dst_t;
int zfs_clonedup_dst_wrap(objset_t *os, uint64_t object,
    zfs_clonedup_dst_t **dstp);
int zfs_clonedup_dst_open(spa_t *spa, uint64_t dsobj, uint64_t object,
    zfs_clonedup_dst_t **dstp);
int zfs_clonedup_dst_share(zfs_clonedup_dst_t *dst, uint64_t object,
    zfs_clonedup_dst_t **dstp);
boolean_t zfs_clonedup_bclone_enabled(void);
void zfs_clonedup_dst_close(zfs_clonedup_dst_t *dst);
objset_t *zfs_clonedup_dst_objset(zfs_clonedup_dst_t *dst);
uint64_t zfs_clonedup_dst_object(zfs_clonedup_dst_t *dst);
boolean_t zfs_clonedup_dst_exclusive(zfs_clonedup_dst_t *dst);
dsl_clonedup_kstat_id_t zfs_clonedup_dst_kind(
    zfs_clonedup_dst_t *dst);
int zfs_clonedup_dst_check(zfs_clonedup_dst_t *dst, uint64_t blkid,
    const blkptr_t *dexp, boolean_t bpcheck,
    zfs_clonedup_result_t *resp);
int zfs_clonedup_dst_lock(zfs_clonedup_dst_t *dst, uint64_t blkid,
    uint64_t blksz, boolean_t writer, void **lockp);

/*
 * A destination lock that a commit finds taken is tried up to
 * ZCD_LOCK_TRIES times in all, ZCD_LOCK_NAP_US apart, while the
 * transaction has naps left.  It has ZCD_LOCK_NAPS of them, so the
 * tries keep it open for 16 ms at most.  Each try only tries the
 * lock, since no range lock is waited for while a transaction is
 * held.
 */
#define	ZCD_LOCK_TRIES		4
#define	ZCD_LOCK_NAPS		16
#define	ZCD_LOCK_NAP_US		1000
int zfs_clonedup_dst_lock_tries(zfs_clonedup_dst_t *dst,
    uint64_t blkid, uint64_t blksz, boolean_t writer, uint_t *napsp,
    void **lockp);
boolean_t zfs_clonedup_dst_lock_free(zfs_clonedup_dst_t *dst,
    uint64_t blkid, uint64_t blksz, boolean_t writer);
boolean_t zfs_clonedup_dst_write_waiting(zfs_clonedup_dst_t *dst);
int zfs_clonedup_dst_clone_check(zfs_clonedup_dst_t *dst,
    objset_t *sos);
uint_t zfs_clonedup_dst_epbs(zfs_clonedup_dst_t *dst);
void zfs_clonedup_dst_tx_hold(dmu_tx_t *tx, zfs_clonedup_dst_t *dst,
    uint64_t blkid, uint64_t nb, uint64_t nclone, uint64_t blksz,
    boolean_t punch);
int zfs_clonedup_src_validate(objset_t *sos, uint64_t sobj,
    uint64_t sblkid, const blkptr_t *sexp, blkptr_t *bp,
    zfs_clonedup_result_t *resp);
int zfs_clonedup_dst_finish(zfs_clonedup_dst_t *dst, uint64_t blkid,
    const blkptr_t *dexp, objset_t *sos, uint64_t sobj,
    uint64_t sblkid, const blkptr_t *sexp, const blkptr_t *sval,
    boolean_t punch, dmu_tx_t *tx, zfs_clonedup_result_t *resp);
void zfs_clonedup_dst_unlock(void *lock);
int zfs_clonedup_src_pin(objset_t *sos, zfs_clonedup_dst_t *dst,
    struct zfs_clonedup_spin **pinp);
void zfs_clonedup_src_unpin(struct zfs_clonedup_spin *pin);
int zfs_clonedup_src_ref(struct zfs_clonedup_spin *pin,
    zfs_clonedup_dst_t *dst, objset_t *sos, uint64_t sobj,
    uint64_t sblkid, const blkptr_t *sexp, void **refp,
    boolean_t *windowp, zfs_clonedup_result_t *resp);
int zfs_clonedup_src_lock(void *ref);
boolean_t zfs_clonedup_src_lock_free(void *ref);
boolean_t zfs_clonedup_src_write_waiting(void *ref);
void zfs_clonedup_src_unlock(void *ref);
boolean_t zfs_clonedup_src_unlock_wanted(void *ref);
void zfs_clonedup_src_rele(void *ref);
boolean_t zfs_clonedup_src_unowned(objset_t *sos);
boolean_t zfs_clonedup_held_wanted(zfs_clonedup_dst_t *dst,
    struct zfs_clonedup_spin *pin);
int zfs_clonedup_dst_apply(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, zfs_clonedup_dst_t *dst, uint64_t blkid,
    const blkptr_t *dexp, objset_t *sos, uint64_t sobj,
    uint64_t sblkid, const blkptr_t *sexp, boolean_t punch,
    boolean_t dryrun, zfs_clonedup_result_t *resp);

/* what dsl_scan_sync() should do after a phase completes */
typedef enum dsl_clonedup_next {
	DCLN_WALK,	/* start another walk from *min_txgp */
	DCLN_APPLY,	/* hand the index to the apply thread */
	DCLN_FINISH,	/* the run is complete */
} dsl_clonedup_next_t;

void dsl_clonedup_global_init(void);
void dsl_clonedup_global_fini(void);
int dsl_clonedup_init(struct dsl_pool *dp);
void dsl_clonedup_fini(struct dsl_pool *dp);
void dsl_clonedup_dir_rename(struct dsl_dir *dd,
    struct dsl_dir *newparent, dmu_tx_t *tx);
uint64_t dsl_clonedup_space_towrite(struct dsl_dir *dd,
    uint64_t *growthp);
uint64_t dsl_clonedup_last_txg(struct dsl_pool *dp);
void dsl_clonedup_walk_resumed(struct dsl_pool *dp);
boolean_t dsl_clonedup_walk_hold(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_walk_cut(dsl_clonedup_t *dcl);
void dsl_clonedup_walk_begins(dsl_clonedup_t *dcl, uint64_t min_txg);
uint64_t dsl_clonedup_walk_stat(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_src_better(const dsl_clonedup_src_t *a,
    const dsl_clonedup_src_t *b);
void dsl_clonedup_sync_state(dsl_clonedup_t *dcl, dmu_tx_t *tx);
void dsl_clonedup_note_scrub(dsl_clonedup_t *dcl,
    const struct dsl_scan_phys *sp);

void dsl_clonedup_run_setup(dsl_clonedup_t *dcl, uint64_t flags,
    uint64_t min_txg, uint64_t max_txg, boolean_t restart,
    dsl_clonedup_filter_t **filterp, dmu_tx_t *tx);
dsl_clonedup_filter_t *dsl_clonedup_filter_prepare(
    struct dsl_pool *dp, uint64_t flags);
void dsl_clonedup_filter_free(dsl_clonedup_filter_t *f);
dsl_clonedup_filter_t *dsl_clonedup_count_filter(
    dsl_clonedup_t *dcl);
void dsl_clonedup_run_done(dsl_clonedup_t *dcl, boolean_t complete,
    boolean_t restart, dmu_tx_t *tx);
boolean_t dsl_clonedup_bp_eligible(spa_t *spa, const blkptr_t *bp,
    const struct dnode_phys *dnp, const zbookmark_phys_t *zb,
    uint8_t *flagsp);
boolean_t dsl_clonedup_bp_removing(spa_t *spa, const blkptr_t *bp);
boolean_t dsl_clonedup_wanted(dsl_clonedup_t *dcl,
    const blkptr_t *bp);
boolean_t dsl_clonedup_counting(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_sums_n(dsl_clonedup_t *dcl);
boolean_t dsl_clonedup_attach(dsl_clonedup_t *dcl, uint64_t key,
    uint64_t prop, const dsl_clonedup_src_t *cand);
void dsl_clonedup_n_visit(dsl_clonedup_t *dcl, const blkptr_t *bp);
uint64_t dsl_clonedup_bt_nodes(const zfs_btree_t *bt,
    const zfs_btree_index_t *where);
uint_t dsl_clonedup_batch_max(dsl_clonedup_t *dcl);
uint64_t dsl_clonedup_hold_mem(uint_t epbs, uint64_t lo, uint64_t hi);
void dsl_clonedup_visit(dsl_clonedup_t *dcl, const blkptr_t *bp,
    const zbookmark_phys_t *zb, const struct dnode_phys *dnp,
    uint8_t flags);
dsl_clonedup_next_t dsl_clonedup_walk_done(dsl_clonedup_t *dcl,
    uint64_t *min_txgp, dmu_tx_t *tx);
boolean_t dsl_clonedup_apply_done(dsl_clonedup_t *dcl, uint64_t txg);
int dsl_clonedup_apply_paced(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, dmu_tx_t *tx, uint_t n);
int dsl_clonedup_apply_wait_prev(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, dmu_tx_t *tx);
int dsl_clonedup_punch_held(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, objset_t *os, const blkptr_t *bp,
    dmu_tx_t *tx, boolean_t *heldp);
boolean_t dsl_clonedup_apply_check(void *arg, struct zthr *zthr);
void dsl_clonedup_apply_thread(void *arg, struct zthr *zthr);
void dsl_clonedup_apply_wakeup(spa_t *spa);
int dsl_clonedup_lock_wait(dsl_clonedup_t *dcl,
    dsl_clonedup_worker_t *w, zfs_clonedup_dst_t *dst, uint64_t blkid,
    uint64_t blksz, boolean_t writer);
boolean_t dsl_clonedup_tx_late(dmu_tx_t *tx, const blkptr_t *bp,
    boolean_t *closedp);
int dsl_clonedup_src_held(struct dsl_pool *dp, uint64_t dsobj);
boolean_t dsl_clonedup_copies_kept(dsl_clonedup_t *dcl,
    const blkptr_t *sbp, const blkptr_t *dbp);
void dsl_clonedup_index_drop(dsl_clonedup_t *dcl,
    dsl_clonedup_entry_t *e);
boolean_t dsl_clonedup_walk_unchanged(struct dsl_dataset *ds);
int dsl_clonedup_src_in_range(objset_t *os, uint64_t object,
    uint64_t blkid, uint64_t blksz);
int dsl_clonedup_recv(struct dsl_pool *dp, struct dsl_dataset *ds,
    struct dsl_clonedup_rctx *rc, uint64_t fromobj, uint64_t *clonedp,
    uint64_t *savedp, uint64_t *skipp);
boolean_t dsl_clonedup_recv_active(struct dsl_pool *dp);
boolean_t dsl_clonedup_loading(dsl_clonedup_t *dcl);
dsl_clonedup_next_t dsl_clonedup_partition_done(dsl_clonedup_t *dcl,
    uint64_t *min_txgp, dmu_tx_t *tx);
dsl_clonedup_t *dsl_clonedup_yield_begin(spa_t *spa);
dsl_clonedup_t *dsl_clonedup_yield_begin_name(const char *name);
dsl_clonedup_t *dsl_clonedup_yield_idle(const char *name);
void dsl_clonedup_yield_end(dsl_clonedup_t *dcl);
/* whether dy is a pause of dsl_clonedup_yield_idle() */
#define	DSL_CLONEDUP_IS_IDLE(dy)	(((uintptr_t)(dy) & 1) != 0)
boolean_t dsl_clonedup_yield_nudge(spa_t *spa);
hrtime_t dsl_clonedup_yield_timeout(void);

#ifdef	__cplusplus
}
#endif

#endif	/* _SYS_DSL_CLONEDUP_H */
