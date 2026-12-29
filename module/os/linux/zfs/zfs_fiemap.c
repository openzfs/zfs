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
 * Copyright (c) 2018, Lawrence Livermore National Security, LLC.
 */

/*
 * FS_IOC_FIEMAP for regular files.  The map describes the synced
 * block tree: pages written through mmap() are written back and a
 * dirty file is synced first, and nothing is reported as delayed
 * allocation.  Holes are the gaps between extents.
 *
 * With FIEMAP_FLAG_XATTR the map shows where the file's xattrs are
 * stored instead.  If the file has SA xattrs it starts with the SA
 * area, the bonus buffer and then any spill block.  The block trees
 * of the xattr directory and of each file in it follow, each one
 * starting where the one before ends, rounded up to its block size.
 *
 * A DVA offset locates a block only within its top-level vdev, so
 * the vdev id goes in the high bits of fe_physical, using as few
 * bits as the pool's top-level vdev count needs.  With one top-level
 * vdev fe_physical is the plain offset; otherwise it identifies a
 * block for comparison and is not a device address.
 */

#include <sys/types.h>
#include <sys/sysmacros.h>
#include <sys/kmem.h>
#include <sys/list.h>
#include <sys/dmu.h>
#include <sys/dmu_objset.h>
#include <sys/dmu_traverse.h>
#include <sys/dbuf.h>
#include <sys/dnode.h>
#include <sys/spa.h>
#include <sys/spa_impl.h>
#include <sys/zfeature.h>
#include <sys/vdev_impl.h>
#include <sys/brt.h>
#include <sys/ddt.h>
#include <sys/txg.h>
#include <sys/arc.h>
#include <sys/zio.h>
#include <sys/sa.h>
#include <sys/zap.h>
#include <sys/zfs_znode.h>
#include <sys/zfs_rlock.h>
#include <sys/fiemap.h>
#include <linux/fiemap.h>
#include <linux/uaccess.h>

/*
 * The most extents one call returns, whatever the size of the
 * caller's array.  It bounds the kernel memory a call can hold.
 */
#define	ZFS_FIEMAP_MAX_EXTENTS	8192

typedef struct zfs_fiemap_entry {
	uint64_t fe_logical;
	uint64_t fe_logical_len;
	uint64_t fe_physical;
	uint64_t fe_physical_len;
	uint64_t fe_vdev;
	uint64_t fe_block_size;
	uint32_t fe_flags;
	list_node_t fe_node;
} zfs_fiemap_entry_t;

typedef struct zfs_fiemap {
	list_t fm_extents[SPA_DVAS_PER_BP];	/* per copy */
	uint64_t fm_kept[SPA_DVAS_PER_BP];	/* kept, per list */
	int fm_copies;			/* lists in use */
	uint32_t fm_flags;
	uint32_t fm_extents_max;	/* 0 for a count request */
	uint32_t fm_cap;		/* slots to fill */
	struct fiemap_extent_info *fm_fei;
	uint64_t fm_start;
	uint64_t fm_length;
	uint64_t fm_end;		/* exclusive */
	uint64_t fm_file_size;		/* or an XATTR map's end */
	uint64_t fm_base;		/* object's logical offset */
	uint64_t fm_block_size;
	uint64_t fm_start_blk;
	uint64_t fm_end_blk;
	uint64_t fm_maxblkid;
	uint8_t fm_indblkshift;
	uint8_t fm_nlevels;
	uint8_t fm_nblkptr;
	blkptr_t fm_blkptr[DN_MAX_NBLKPTR];
	uint64_t fm_vdev_bits;
	uint64_t fm_complete;	/* see zfs_fiemap_complete() */
	boolean_t fm_full;
} zfs_fiemap_t;

/*
 * Copy one extent out.  Returns what fiemap_fill_next_extent() does:
 * 1 once no more can follow it, or a negative errno.
 */
static int
zfs_fiemap_emit(zfs_fiemap_t *fm, const zfs_fiemap_entry_t *fe)
{
	uint64_t mask = fe->fe_block_size - 1;
	uint64_t llen = MIN(fe->fe_logical_len,
	    fm->fm_file_size - fe->fe_logical);
	uint64_t phys = fe->fe_physical;
	uint64_t vdev = fe->fe_vdev;
	uint32_t flags = fe->fe_flags;

	/*
	 * A removal that finishes during the walk can remap a block
	 * to a vdev added after fm_vdev_bits was read.
	 */
	if ((vdev >> fm->fm_vdev_bits) != 0) {
		flags |= FIEMAP_EXTENT_UNKNOWN;
		phys = 0;
		vdev = 0;
	}

	if (!ISP2(fe->fe_block_size) ||
	    ((fe->fe_logical | llen | phys) & mask))
		flags |= FIEMAP_EXTENT_NOT_ALIGNED;
	if (fm->fm_vdev_bits != 0)
		phys |= vdev << (64 - fm->fm_vdev_bits);

	return (fiemap_fill_next_extent(fm->fm_fei,
	    fe->fe_logical, phys, llen, flags));
}

/*
 * Nothing more can merge into fe once a later extent has started.
 * A count request counts it, in every list, and frees it, so it
 * holds one extent per list.  A map keeps it, to copy out once the
 * locks are dropped.
 */
static void
zfs_fiemap_complete(zfs_fiemap_t *fm, int idx, zfs_fiemap_entry_t *fe)
{
	if (fm->fm_extents_max != 0)
		return;

	fm->fm_complete++;
	list_remove(&fm->fm_extents[idx], fe);
	kmem_free(fe, sizeof (*fe));
}

/*
 * Whether e extends prev, the last entry of its list, which is NULL
 * if the list is empty.
 */
static boolean_t
zfs_fiemap_merges(const zfs_fiemap_t *fm,
    const zfs_fiemap_entry_t *prev, const zfs_fiemap_entry_t *e)
{
	return (prev != NULL &&
	    !(fm->fm_flags & FIEMAP_FLAG_NOMERGE) &&
	    !(e->fe_flags & FIEMAP_EXTENT_DATA_INLINE) &&
	    prev->fe_logical >= fm->fm_base &&
	    (prev->fe_flags & ~FIEMAP_EXTENT_MERGED) == e->fe_flags &&
	    prev->fe_logical + prev->fe_logical_len ==
	    e->fe_logical &&
	    prev->fe_vdev == e->fe_vdev &&
	    prev->fe_physical + prev->fe_physical_len ==
	    e->fe_physical);
}

static void
zfs_fiemap_add(zfs_fiemap_t *fm, int idx, const zfs_fiemap_entry_t *e)
{
	list_t *l = &fm->fm_extents[idx];
	zfs_fiemap_entry_t *prev = list_tail(l);

	if (prev != NULL) {
		uint64_t pend = prev->fe_logical +
		    prev->fe_logical_len;

		/* Blocks arrive once each, in logical order. */
		if (pend > e->fe_logical) {
			ASSERT(!"fiemap: overlapping extents");
			return;
		}

		if (zfs_fiemap_merges(fm, prev, e)) {
			prev->fe_logical_len += e->fe_logical_len;
			prev->fe_physical_len += e->fe_physical_len;
			prev->fe_flags |= FIEMAP_EXTENT_MERGED;
			return;
		}

		zfs_fiemap_complete(fm, idx, prev);
	}

	/*
	 * At most fm_cap slots of the caller's array are filled, so
	 * an entry past fm_cap + 1 in a list can never reach it.
	 * Without COPIES, one past fm_cap shows there is more, and
	 * the walk stops.  zfs_fiemap_add_block() stops a COPIES map.
	 */
	if (fm->fm_extents_max != 0) {
		if (fm->fm_kept[idx] > fm->fm_cap)
			return;
		fm->fm_kept[idx]++;
		if (idx == 0 && fm->fm_kept[0] > fm->fm_cap)
			fm->fm_full = B_TRUE;
	}

	zfs_fiemap_entry_t *fe = kmem_alloc(sizeof (*fe), KM_SLEEP);
	*fe = *e;
	list_link_init(&fe->fe_node);
	list_insert_tail(l, fe);
}

/*
 * Add the n entries of one block, entry i to list i.  A COPIES map
 * takes all of them or none, and the walk stops at the first block
 * that does not fit in the fm_cap slots with those before it.  The
 * lists then hold every copy of every block before it, and all of
 * them reach the caller.  The first block is taken even if it does
 * not fit, so that each call gets further.
 */
static void
zfs_fiemap_add_block(zfs_fiemap_t *fm, const zfs_fiemap_entry_t *e,
    int n)
{
	if (fm->fm_full)
		return;

	if (fm->fm_extents_max != 0 && fm->fm_copies > 1) {
		uint64_t kept = 0, need = 0;

		for (int i = 0; i < fm->fm_copies; i++)
			kept += fm->fm_kept[i];
		for (int i = 0; i < n; i++) {
			if (!zfs_fiemap_merges(fm,
			    list_tail(&fm->fm_extents[i]), &e[i]))
				need++;
		}
		if (kept != 0 && kept + need > fm->fm_cap) {
			fm->fm_full = B_TRUE;
			return;
		}
	}

	for (int i = 0; i < n; i++)
		zfs_fiemap_add(fm, i, &e[i]);
}

/*
 * The DDT and BRT count synced references only.  A clone waits in
 * the BRT pending trees until its TXG syncs, but it has already
 * returned to its caller.
 */
static int
zfs_fiemap_shared(spa_t *spa, const blkptr_t *bp, boolean_t *shared)
{
	int error = ddt_class_contains_open(spa, DDT_CLASS_DUPLICATE,
	    bp, shared);
	if (error != 0 || *shared)
		return (error);
	return (brt_exists_open(spa, bp, shared));
}

typedef struct zfs_fiemap_remap {
	uint64_t fr_asize;
	uint64_t fr_vdev;
	uint64_t fr_offset;
	boolean_t fr_found;
} zfs_fiemap_remap_t;

/*
 * Called for each segment at each level of indirection.  A segment
 * smaller than the block means that the block was split.
 */
static void
zfs_fiemap_remap_cb(uint64_t inner_offset, vdev_t *vd, uint64_t offset,
    uint64_t size, void *arg)
{
	(void) inner_offset;
	zfs_fiemap_remap_t *fr = arg;

	if (size != fr->fr_asize || vd->vdev_ops == &vdev_indirect_ops)
		return;
	fr->fr_vdev = vd->vdev_id;
	fr->fr_offset = offset;
	fr->fr_found = B_TRUE;
}

static int
zfs_fiemap_block(zfs_fiemap_t *fm, spa_t *spa, const blkptr_t *bp,
    uint64_t blkid)
{
	zfs_fiemap_entry_t e = {
		.fe_logical = fm->fm_base +
		    blkid * fm->fm_block_size,
		.fe_block_size = fm->fm_block_size,
	};

	if (BP_IS_REDACTED(bp)) {
		e.fe_logical_len = fm->fm_block_size;
		e.fe_flags = FIEMAP_EXTENT_UNKNOWN;
		zfs_fiemap_add_block(fm, &e, 1);
		return (0);
	}

	if (BP_IS_EMBEDDED(bp)) {
		e.fe_logical_len = BPE_GET_LSIZE(bp);
		e.fe_physical_len = BPE_GET_PSIZE(bp);
		e.fe_flags = FIEMAP_EXTENT_DATA_INLINE |
		    FIEMAP_EXTENT_NOT_ALIGNED;
		if (BP_GET_COMPRESS(bp) != ZIO_COMPRESS_OFF)
			e.fe_flags |= FIEMAP_EXTENT_ENCODED;
		zfs_fiemap_add_block(fm, &e, 1);
		return (0);
	}

	e.fe_logical_len = BP_GET_LSIZE(bp);
	if (BP_GET_COMPRESS(bp) != ZIO_COMPRESS_OFF)
		e.fe_flags |= FIEMAP_EXTENT_ENCODED;
	if (BP_IS_ENCRYPTED(bp)) {
		e.fe_flags |= FIEMAP_EXTENT_DATA_ENCRYPTED |
		    FIEMAP_EXTENT_ENCODED;
	}

	boolean_t shared;
	int error = zfs_fiemap_shared(spa, bp, &shared);
	if (error != 0)
		return (error);
	if (shared)
		e.fe_flags |= FIEMAP_EXTENT_SHARED;

	/*
	 * After a device removal, report where a block lives now.  A
	 * split block has no single address and is UNKNOWN, like a gang
	 * block.  spa_remap_blkptr() is no use here: it leaves cloned
	 * and dedup blocks, and any block near a clone, as they are,
	 * since the BRT and the DDT key on DVA[0].  Nothing is looked
	 * up by the address reported here.
	 */
	boolean_t removal =
	    spa_feature_is_active(spa, SPA_FEATURE_DEVICE_REMOVAL);
	int ncopies = MIN(fm->fm_copies, BP_GET_NDVAS(bp));
	zfs_fiemap_entry_t c[SPA_DVAS_PER_BP];

	for (int d = 0; d < ncopies; d++) {
		const dva_t *dva = &bp->blk_dva[d];
		zfs_fiemap_remap_t fr = {
			.fr_asize = DVA_GET_ASIZE(dva),
			.fr_vdev = DVA_GET_VDEV(dva),
			.fr_offset = DVA_GET_OFFSET(dva),
			.fr_found = !BP_IS_GANG(bp),
		};

		if (removal && fr.fr_found) {
			spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
			vdev_t *vd = vdev_lookup_top(spa, fr.fr_vdev);
			if (vd != NULL && vd->vdev_ops == &vdev_indirect_ops) {
				fr.fr_found = B_FALSE;
				vd->vdev_ops->vdev_op_remap(vd, fr.fr_offset,
				    fr.fr_asize, zfs_fiemap_remap_cb, &fr);
			}
			spa_config_exit(spa, SCL_VDEV, FTAG);
		}

		c[d] = e;
		if (fr.fr_found) {
			c[d].fe_vdev = fr.fr_vdev;
			c[d].fe_physical = fr.fr_offset;
			c[d].fe_physical_len = fr.fr_asize;
		} else {
			c[d].fe_flags |= FIEMAP_EXTENT_UNKNOWN;
		}
	}
	zfs_fiemap_add_block(fm, c, ncopies);

	return (0);
}

/*
 * Whether the subtree under bp, span level 0 blocks from first,
 * holds anything the request can report.
 */
static boolean_t
zfs_fiemap_want(const zfs_fiemap_t *fm, const blkptr_t *bp,
    uint64_t first, uint64_t span)
{
	return (!BP_IS_HOLE(bp) && first < fm->fm_end_blk &&
	    first <= fm->fm_maxblkid &&
	    (fm->fm_start_blk <= first ||
	    fm->fm_start_blk - first < span));
}

/*
 * Start reads of the indirect children before walking them, so the
 * walk does not wait for each in turn.  Level 0 block pointers are
 * reported from their parent and never read.
 */
static void
zfs_fiemap_prefetch(const zfs_fiemap_t *fm, spa_t *spa,
    const blkptr_t *cbp, const zbookmark_phys_t *zb, int epb)
{
	int clevel = zb->zb_level - 1;

	if (clevel == 0)
		return;

	uint64_t span =
	    bp_span_in_blocks(fm->fm_indblkshift, clevel);

	for (int i = 0; i < epb; i++) {
		uint64_t blkid = zb->zb_blkid * epb + i;
		arc_flags_t aflags = ARC_FLAG_NOWAIT |
		    ARC_FLAG_PREFETCH | ARC_FLAG_PRESCIENT_PREFETCH;
		zbookmark_phys_t czb;

		if (!zfs_fiemap_want(fm, &cbp[i], blkid * span, span))
			continue;

		SET_BOOKMARK(&czb, zb->zb_objset, zb->zb_object,
		    clevel, blkid);
		(void) arc_read(NULL, spa, &cbp[i], NULL, NULL,
		    ZIO_PRIORITY_ASYNC_READ,
		    ZIO_FLAG_CANFAIL | ZIO_FLAG_SPECULATIVE,
		    &aflags, &czb);
	}
}

static int
zfs_fiemap_walk(zfs_fiemap_t *fm, spa_t *spa, const blkptr_t *bp,
    const zbookmark_phys_t *zb)
{
	uint64_t span = bp_span_in_blocks(fm->fm_indblkshift,
	    zb->zb_level);

	if (fm->fm_full ||
	    !zfs_fiemap_want(fm, bp, zb->zb_blkid * span, span))
		return (0);

	if (zb->zb_level == 0)
		return (zfs_fiemap_block(fm, spa, bp, zb->zb_blkid));

	arc_flags_t aflags = ARC_FLAG_WAIT;
	arc_buf_t *buf;
	int epb = BP_GET_LSIZE(bp) >> SPA_BLKPTRSHIFT;
	int error = arc_read(NULL, spa, bp, arc_getbuf_func, &buf,
	    ZIO_PRIORITY_ASYNC_READ, ZIO_FLAG_CANFAIL, &aflags, zb);
	if (error != 0)
		return (error);

	const blkptr_t *cbp = buf->b_data;
	zfs_fiemap_prefetch(fm, spa, cbp, zb, epb);

	for (int i = 0; i < epb && error == 0; i++) {
		zbookmark_phys_t czb;

		cond_resched();
		if (fatal_signal_pending(current)) {
			error = SET_ERROR(EINTR);
			break;
		}

		SET_BOOKMARK(&czb, zb->zb_objset, zb->zb_object,
		    zb->zb_level - 1, zb->zb_blkid * epb + i);
		error = zfs_fiemap_walk(fm, spa, &cbp[i], &czb);
	}

	arc_buf_destroy(buf, &buf);
	return (error);
}

/*
 * A count request completes the last extent of each list.  A map
 * that reached EOF flags LAST on the extent emitted last, which is
 * in the last list holding anything: COPIES emits the lists in
 * order, and a reader stops at LAST.  Then the map emits the lists,
 * as far as the array holds.
 */
static int
zfs_fiemap_finish(zfs_fiemap_t *fm)
{
	zfs_fiemap_entry_t *fe;
	int error = 0;

	if (fm->fm_extents_max == 0) {
		for (int i = 0; i < fm->fm_copies; i++) {
			fe = list_tail(&fm->fm_extents[i]);
			if (fe != NULL)
				zfs_fiemap_complete(fm, i, fe);
		}
		return (0);
	}

	if (!fm->fm_full && fm->fm_end >= fm->fm_file_size) {
		for (int i = fm->fm_copies - 1; i >= 0; i--) {
			fe = list_tail(&fm->fm_extents[i]);
			if (fe != NULL) {
				fe->fe_flags |= FIEMAP_EXTENT_LAST;
				break;
			}
		}
	}

	for (int i = 0; i < fm->fm_copies && error == 0; i++) {
		list_t *l = &fm->fm_extents[i];

		for (fe = list_head(l); fe != NULL && error == 0;
		    fe = list_next(l, fe)) {
			cond_resched();
			error = zfs_fiemap_emit(fm, fe);
		}
	}

	return (error < 0 ? -error : 0);
}

/*
 * Sync a dirty dnode so the walk sees every write.  With the whole
 * file locked this takes at most TXG_CONCURRENT_STATES syncs, as in
 * dmu_offset_next().  On a failmode=continue pool give up rather
 * than hold the lock while the pool is suspended.
 */
static int
zfs_fiemap_sync(spa_t *spa, dnode_t *dn)
{
	int wflags = 0;

	if (spa_get_failmode(spa) == ZIO_FAILURE_MODE_CONTINUE)
		wflags = TXG_WAIT_SUSPEND;

	for (int i = 0; i < TXG_CONCURRENT_STATES; i++) {
		if (!dnode_is_dirty(dn))
			break;

		int error = txg_wait_synced_flags(spa_get_dsl(spa),
		    spa_last_synced_txg(spa) + 1, wflags);
		if (error != 0) {
			ASSERT3U(error, ==, ESHUTDOWN);
			return (SET_ERROR(EIO));
		}
	}

	return (0);
}

/*
 * Map the block tree of an object from *base rounded up to its block
 * size, and move *base past its last block.  An xattr file written
 * on another platform can be sparse up to the largest offset.  If
 * the object would end past UINT64_MAX, *base becomes UINT64_MAX and
 * the object is not mapped.
 */
static int
zfs_fiemap_object(zfs_fiemap_t *fm, objset_t *os, uint64_t object,
    uint64_t *base)
{
	spa_t *spa = dmu_objset_spa(os);
	dnode_phys_t *dnp;
	dnode_t *dn;
	int error;

	if ((error = dnode_hold(os, object, FTAG, &dn)) != 0)
		return (error);
	if ((error = zfs_fiemap_sync(spa, dn)) != 0)
		goto out;

	rw_enter(&dn->dn_struct_rwlock, RW_READER);

	dnp = dn->dn_phys;
	fm->fm_block_size = dn->dn_datablksz;
	fm->fm_maxblkid = dnp->dn_maxblkid;
	fm->fm_indblkshift = dnp->dn_indblkshift;
	fm->fm_nlevels = dnp->dn_nlevels;
	fm->fm_nblkptr = dnp->dn_nblkptr;
	ASSERT3U(fm->fm_nblkptr, <=, DN_MAX_NBLKPTR);

	/* dbuf_write_ready() stores dn_blkptr under db_rwlock. */
	rw_enter(&dn->dn_dbuf->db_rwlock, RW_READER);
	for (int i = 0; i < fm->fm_nblkptr; i++)
		fm->fm_blkptr[i] = dnp->dn_blkptr[i];
	rw_exit(&dn->dn_dbuf->db_rwlock);

	/*
	 * SA and spill changes take dn_struct_rwlock as writer
	 * inside an assigned tx, so holding it across the walk
	 * would stop that txg from quiescing.
	 */
	rw_exit(&dn->dn_struct_rwlock);

	if (*base > UINT64_MAX - (fm->fm_block_size - 1)) {
		*base = UINT64_MAX;
		goto out;
	}
	fm->fm_base = roundup(*base, fm->fm_block_size);
	if (fm->fm_maxblkid >=
	    (UINT64_MAX - fm->fm_base) / fm->fm_block_size) {
		*base = UINT64_MAX;
		goto out;
	}
	*base = fm->fm_base +
	    (fm->fm_maxblkid + 1) * fm->fm_block_size;
	if (fm->fm_base >= fm->fm_end)
		goto out;
	fm->fm_start_blk = (MAX(fm->fm_start, fm->fm_base) -
	    fm->fm_base) / fm->fm_block_size;
	fm->fm_end_blk = howmany(fm->fm_end - fm->fm_base,
	    fm->fm_block_size);

	for (int i = 0; i < fm->fm_nblkptr && error == 0; i++) {
		zbookmark_phys_t zb;

		SET_BOOKMARK(&zb, dmu_objset_id(os), object,
		    fm->fm_nlevels - 1, i);
		error = zfs_fiemap_walk(fm, spa, &fm->fm_blkptr[i],
		    &zb);
	}
out:
	dnode_rele(dn, FTAG);
	return (error);
}

/*
 * Map the SA area from *base: the bonus buffer with a block size of
 * 1, then the spill block with its own size.  Which of the two holds
 * SA_ZPL_DXATTR is private to the SA code, so both are mapped.
 */
static int
zfs_fiemap_sa(zfs_fiemap_t *fm, objset_t *os, uint64_t object,
    uint64_t *base)
{
	spa_t *spa = dmu_objset_spa(os);
	zfs_fiemap_entry_t e = {
		.fe_logical = *base,
		.fe_block_size = 1,
		.fe_flags = FIEMAP_EXTENT_DATA_INLINE |
		    FIEMAP_EXTENT_NOT_ALIGNED,
	};
	blkptr_t spill;
	dnode_t *dn;
	int error;

	if ((error = dnode_hold(os, object, FTAG, &dn)) != 0)
		return (error);
	if ((error = zfs_fiemap_sync(spa, dn)) != 0)
		goto out;

	BP_ZERO(&spill);
	rw_enter(&dn->dn_struct_rwlock, RW_READER);
	rw_enter(&dn->dn_dbuf->db_rwlock, RW_READER);
	e.fe_logical_len = dn->dn_phys->dn_bonuslen;
	/*
	 * The spill pointer shares its bytes with the end of the
	 * bonus buffer.  Under dn_mtx, sync context clears the flag
	 * before it copies a larger bonus over them, and zeroes them
	 * before it sets the flag.
	 */
	mutex_enter(&dn->dn_mtx);
	if (dn->dn_phys->dn_flags & DNODE_FLAG_SPILL_BLKPTR)
		spill = *DN_SPILL_BLKPTR(dn->dn_phys);
	mutex_exit(&dn->dn_mtx);
	rw_exit(&dn->dn_dbuf->db_rwlock);
	rw_exit(&dn->dn_struct_rwlock);

	if (os->os_encrypted) {
		e.fe_flags |= FIEMAP_EXTENT_DATA_ENCRYPTED |
		    FIEMAP_EXTENT_ENCODED;
	}

	fm->fm_base = *base;
	fm->fm_block_size = 1;
	*base += e.fe_logical_len;
	if (e.fe_logical < fm->fm_end && *base > fm->fm_start)
		zfs_fiemap_add_block(fm, &e, 1);

	if (!BP_IS_HOLE(&spill)) {
		fm->fm_base = *base;
		fm->fm_block_size = BP_GET_LSIZE(&spill);
		*base += fm->fm_block_size;
		if (fm->fm_base < fm->fm_end && *base > fm->fm_start)
			error = zfs_fiemap_block(fm, spa, &spill, 0);
	}
out:
	dnode_rele(dn, FTAG);
	return (error);
}

/*
 * Map the SA area if the file has SA xattrs, then the xattr
 * directory and each file in it.  fm_file_size becomes the end of
 * the map only once the walk has passed every object, so a request
 * that stops short of it gets no LAST.
 */
static int
zfs_fiemap_xattr(zfs_fiemap_t *fm, znode_t *zp)
{
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	objset_t *os = zfsvfs->z_os;
	zap_attribute_t *za;
	zap_cursor_t zc;
	nvlist_t *nvl = NULL;
	uint64_t base = 0, obj = 0;
	int error = 0;

	if (zfsvfs->z_use_sa && zp->z_is_sa) {
		mutex_enter(&zp->z_lock);
		if (zp->z_xattr_cached == NULL)
			error = zfs_sa_get_xattr(zp);
		mutex_exit(&zp->z_lock);
		if (error != 0)
			return (error);
		nvl = zp->z_xattr_cached;
	}
	if (nvl != NULL && nvlist_next_nvpair(nvl, NULL) != NULL)
		error = zfs_fiemap_sa(fm, os, zp->z_id, &base);
	if (error != 0)
		return (error);

	error = sa_lookup(zp->z_sa_hdl, SA_ZPL_XATTR(zfsvfs), &obj,
	    sizeof (obj));
	if (error != 0 && error != ENOENT)
		return (error);
	if (obj == 0) {
		fm->fm_file_size = base;
		return (0);
	}

	za = zap_attribute_alloc();
	zap_cursor_init(&zc, os, obj);
	while (!fm->fm_full && base < fm->fm_end) {
		error = zfs_fiemap_object(fm, os, obj, &base);
		if (error != 0)
			break;
		error = zap_cursor_retrieve(&zc, za);
		if (error == ENOENT) {
			fm->fm_file_size = base;
			error = 0;
			break;
		}
		if (error == 0 && (za->za_integer_length != 8 ||
		    za->za_num_integers != 1))
			error = SET_ERROR(ENXIO);
		if (error != 0)
			break;
		obj = ZFS_DIRENT_OBJ(za->za_first_integer);
		zap_cursor_advance(&zc);
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);

	return (error);
}

static int
zfs_fiemap_assemble(struct inode *ip, zfs_fiemap_t *fm)
{
	znode_t *zp = ITOZ(ip);
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	spa_t *spa = dmu_objset_spa(zfsvfs->z_os);
	boolean_t xattr = (fm->fm_flags & FIEMAP_FLAG_XATTR) != 0;
	zfs_locked_range_t *lr = NULL;
	uint64_t base = 0;
	int error;

	if ((error = zfs_enter_verify_zp(zfsvfs, zp, FTAG)) != 0)
		return (error);

	if (xattr) {
		/*
		 * Every xattr change holds z_xattr_lock as writer, so
		 * no block of the xattr directory or of its files is
		 * freed during the walk.
		 */
		rw_enter(&zp->z_xattr_lock, RW_READER);
		fm->fm_file_size = UINT64_MAX;
		fm->fm_end = fm->fm_start + fm->fm_length;
	} else {
		/*
		 * Write back pages dirtied through mmap() before
		 * taking the range lock, which writeback takes as
		 * writer.
		 */
		if (zp->z_size > 0 &&
		    zn_has_cached_data(zp, 0, zp->z_size - 1))
			zn_flush_cached_data(zp, B_TRUE);

		/*
		 * The walk reads indirect blocks by address, so no
		 * part of the file may be rewritten, and its old
		 * blocks freed, until it is done.
		 */
		lr = zfs_rangelock_enter(&zp->z_rangelock, 0,
		    UINT64_MAX, RL_READER);

		fm->fm_file_size = i_size_read(ip);
		if (fm->fm_start >= fm->fm_file_size)
			goto out;
		fm->fm_end = fm->fm_start + MIN(fm->fm_length,
		    fm->fm_file_size - fm->fm_start);
	}

	spa_config_enter(spa, SCL_VDEV, FTAG, RW_READER);
	fm->fm_vdev_bits =
	    highbit64(spa->spa_root_vdev->vdev_children - 1);
	spa_config_exit(spa, SCL_VDEV, FTAG);

	if (xattr)
		error = zfs_fiemap_xattr(fm, zp);
	else
		error = zfs_fiemap_object(fm, zfsvfs->z_os, zp->z_id,
		    &base);

	if (error == ECKSUM)
		error = SET_ERROR(EIO);
out:
	if (xattr)
		rw_exit(&zp->z_xattr_lock);
	else
		zfs_rangelock_exit(lr);
	zfs_exit(zfsvfs, FTAG);

	return (error);
}

/*
 * zfs_fiemap_finish() copies extents out only once every lock is
 * dropped, since a fault on the caller's array can need the range
 * lock of a file mapped there.  Until then they are in kernel memory,
 * so an array of more than ZFS_FIEMAP_MAX_EXTENTS slots is treated as
 * one of that size.  Zeroing the slots first counts the fm_cap of
 * them the caller can write, and a map holds at most fm_cap + 1
 * entries, or those of one block if that is more.
 */
static int
zfs_fiemap_clear(zfs_fiemap_t *fm)
{
	struct fiemap_extent_info *fei = fm->fm_fei;
	char __user *p = (char __user *)fei->fi_extents_start;

	/* fiemap_fill_next_extent() stops at fi_extents_max. */
	fei->fi_extents_max = MIN(fei->fi_extents_max,
	    ZFS_FIEMAP_MAX_EXTENTS);
	fm->fm_extents_max = fei->fi_extents_max;

	size_t len = (size_t)fm->fm_extents_max *
	    sizeof (struct fiemap_extent);
	size_t done = 0;

	while (done < len) {
		if (done > 0) {
			cond_resched();
			if (fatal_signal_pending(current))
				return (SET_ERROR(EINTR));
		}

		size_t n = MIN(len - done, 1UL << 20);
		size_t left = clear_user(p + done, n);

		done += n - left;
		if (left != 0)
			break;
	}

	fm->fm_cap = done / sizeof (struct fiemap_extent);
	return (0);
}

/*
 * Returns a positive errno.  fiemap_fill_next_extent() returns a
 * negative one, which zfs_fiemap_finish() converts.
 */
int
zfs_fiemap(struct inode *ip, struct fiemap_extent_info *fei,
    uint64_t start, uint64_t len, uint32_t flags)
{
	zfs_fiemap_t *fm = kmem_zalloc(sizeof (*fm), KM_SLEEP);
	zfs_fiemap_entry_t *fe;
	int error = 0;

	fm->fm_copies = 1;
	if (flags & FIEMAP_FLAG_COPIES)
		fm->fm_copies = SPA_DVAS_PER_BP;
	fm->fm_flags = flags;
	fm->fm_fei = fei;
	fm->fm_extents_max = fei->fi_extents_max;
	fm->fm_start = start;
	fm->fm_length = len;
	for (int i = 0; i < SPA_DVAS_PER_BP; i++) {
		list_create(&fm->fm_extents[i],
		    sizeof (zfs_fiemap_entry_t),
		    offsetof(zfs_fiemap_entry_t, fe_node));
	}

	if (fm->fm_extents_max != 0)
		error = zfs_fiemap_clear(fm);
	if (error == 0)
		error = zfs_fiemap_assemble(ip, fm);
	if (error == 0)
		error = zfs_fiemap_finish(fm);
	if (error == 0 && fm->fm_extents_max == 0)
		fei->fi_extents_mapped =
		    MIN(fm->fm_complete, UINT32_MAX);

	for (int i = 0; i < SPA_DVAS_PER_BP; i++) {
		list_t *l = &fm->fm_extents[i];

		while ((fe = list_remove_head(l)) != NULL) {
			cond_resched();
			kmem_free(fe, sizeof (*fe));
		}
		list_destroy(l);
	}
	kmem_free(fm, sizeof (*fm));

	return (error);
}
