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


#include <sys/dmu.h>
#include <sys/dmu_impl.h>
#include <sys/dbuf.h>
#include <sys/dnode.h>
#include <sys/zfs_context.h>
#include <sys/zfs_racct.h>
#include <sys/dsl_dataset.h>
#include <sys/dmu_objset.h>
#include <sys/zio_checksum.h>

static abd_t *
make_abd_for_dbuf(dmu_buf_impl_t *db, abd_t *data, uint64_t offset,
    uint64_t size)
{
	size_t buf_size = db->db.db_size;
	abd_t *pre_buf = NULL, *post_buf = NULL, *mbuf = NULL;
	size_t buf_off = 0;

	ASSERT(MUTEX_HELD(&db->db_mtx));

	if (offset > db->db.db_offset) {
		size_t pre_size = offset - db->db.db_offset;
		pre_buf = abd_alloc_for_io(pre_size, B_TRUE);
		buf_size -= pre_size;
		buf_off = 0;
	} else {
		buf_off = db->db.db_offset - offset;
		size -= buf_off;
	}

	if (size < buf_size) {
		size_t post_size = buf_size - size;
		post_buf = abd_alloc_for_io(post_size, B_TRUE);
		buf_size -= post_size;
	}

	ASSERT3U(buf_size, >, 0);
	abd_t *buf = abd_get_offset_size(data, buf_off, buf_size);

	if (pre_buf || post_buf) {
		mbuf = abd_alloc_gang();
		if (pre_buf)
			abd_gang_add(mbuf, pre_buf, B_TRUE);
		abd_gang_add(mbuf, buf, B_TRUE);
		if (post_buf)
			abd_gang_add(mbuf, post_buf, B_TRUE);
	} else {
		mbuf = buf;
	}

	return (mbuf);
}

static void
dmu_read_abd_done(zio_t *zio)
{
	abd_free(zio->io_abd);
}

/*
 * One block of a Direct I/O write.  The dbuf isn't touched until all blocks
 * of the write are on disk, so the state of the write is kept here.
 */
typedef struct dmu_direct_write {
	blkptr_t	ddw_bp;		/* where the block was written */
	uint32_t	ddw_lsize;
	int		ddw_error;
	uint8_t		ddw_copies;
	uint8_t		ddw_gang_copies;
	boolean_t	ddw_nopwrite;
	boolean_t	ddw_verify_failed;
} dmu_direct_write_t;

static void
dmu_write_direct_ready(zio_t *zio)
{
	dmu_direct_write_t *ddw = zio->io_private;
	blkptr_t *bp = zio->io_bp;

	if (zio->io_error != 0)
		return;

	if (BP_IS_HOLE(bp)) {
		/*
		 * A block of zeros may compress to a hole, but the block
		 * size still needs to be known for ZIL replay.
		 */
		BP_SET_LSIZE(bp, ddw->ddw_lsize);
	} else if (!BP_IS_EMBEDDED(bp)) {
		ASSERT0(BP_GET_LEVEL(bp));
		BP_SET_FILL(bp, 1);
	}
}

static void
dmu_write_direct_done(zio_t *zio)
{
	dmu_direct_write_t *ddw = zio->io_private;

	abd_free(zio->io_abd);

	/* On error zio_done() has already freed what was allocated. */
	ddw->ddw_error = zio->io_error;
	ddw->ddw_copies = zio->io_prop.zp_copies;
	ddw->ddw_gang_copies = zio->io_prop.zp_gang_copies;
	ddw->ddw_nopwrite = !!(zio->io_flags & ZIO_FLAG_NOPWRITE);
	if (zio->io_post & ZIO_POST_DIO_CHKSUM_ERR) {
		ASSERT3U(zio->io_error, ==, EIO);
		ddw->ddw_verify_failed = B_TRUE;
	}

#ifdef ZFS_DEBUG
	if (zio->io_error == 0 && ddw->ddw_nopwrite) {
		uint8_t chksum = BP_GET_CHECKSUM(&zio->io_bp_orig);

		ASSERT(BP_EQUAL(zio->io_bp, &zio->io_bp_orig));
		ASSERT(zio->io_prop.zp_compress != ZIO_COMPRESS_OFF);
		ASSERT(zio_checksum_table[chksum].ci_flags &
		    ZCHECKSUM_FLAG_NOPWRITE);
	}
#endif
}

/*
 * Issue the write of one block as a child of pio.  This leaves the dbuf and
 * its dirty records alone: until the write has succeeded, an earlier change
 * to the block in this TXG is still the block's current contents.
 */
static void
dmu_write_direct(zio_t *pio, dmu_buf_impl_t *db, abd_t *data, dmu_tx_t *tx,
    dmu_direct_write_t *ddw)
{
	objset_t *os = db->db_objset;
	uint64_t txg = dmu_tx_get_txg(tx);
	zbookmark_phys_t zb;
	zio_prop_t zp;

	SET_BOOKMARK(&zb, dmu_objset_ds(os)->ds_object,
	    db->db.db_object, db->db_level, db->db_blkid);

	DB_DNODE_ENTER(db);
	dmu_write_policy(os, DB_DNODE(db), db->db_level,
	    WP_DMU_SYNC | WP_DIRECT_WR, &zp);

	mutex_enter(&db->db_mtx);

	ASSERT3U(txg, >, spa_last_synced_txg(os->os_spa));
	ASSERT3U(txg, >, spa_syncing_txg(os->os_spa));

	/*
	 * Disable nopwrite if the current block pointer could change
	 * before this TXG syncs: by being dirty in an earlier TXG, or by
	 * being freed (see dmu_sync()).  Check this before copying the
	 * block pointer, as dmu_sync() does.  A dirty record of this TXG
	 * doesn't matter, since this write will replace it.
	 */
	if (dbuf_find_dirty_lte(db, txg - 1) != NULL ||
	    dnode_block_freed(DB_DNODE(db), db->db_blkid))
		zp.zp_nopwrite = B_FALSE;

	/*
	 * Fill in the current block pointer so that the nopwrite code can
	 * check if we're writing the same data that's already on disk.
	 */
	if (db->db_blkptr != NULL)
		ddw->ddw_bp = *db->db_blkptr;
	else
		BP_ZERO(&ddw->ddw_bp);

	mutex_exit(&db->db_mtx);
	DB_DNODE_EXIT(db);

	ddw->ddw_lsize = db->db.db_size;
	zio_nowait(zio_write(pio, os->os_spa, txg, &ddw->ddw_bp, data,
	    db->db.db_size, db->db.db_size, &zp,
	    dmu_write_direct_ready, NULL, dmu_write_direct_done, ddw,
	    ZIO_PRIORITY_SYNC_WRITE, ZIO_FLAG_CANFAIL, &zb));
}

/*
 * The write is on disk: make it the block's contents in this TXG, in place
 * of any earlier change.
 */
static void
dmu_write_direct_install(dmu_buf_impl_t *db, dmu_direct_write_t *ddw,
    dmu_tx_t *tx)
{
	dbuf_dirty_record_t *dr;
	struct dirty_leaf *dl;

	/*
	 * Dirty this dbuf with DB_NOFILL since we will not have any data
	 * associated with the dbuf.
	 */
	dmu_buf_will_clone_or_dio(&db->db, tx);

	mutex_enter(&db->db_mtx);

	dr = list_head(&db->db_dirty_records);
	ASSERT3U(dr->dr_txg, ==, dmu_tx_get_txg(tx));
	dl = &dr->dt.dl;
	ASSERT0P(db->db_buf);
	ASSERT0P(db->db.db_data);
	ASSERT0P(dl->dr_data);
	ASSERT0(dl->dr_has_raw_params);
	ASSERT3S(dl->dr_override_state, ==, DR_NOT_OVERRIDDEN);

	if (ddw->ddw_nopwrite)
		VERIFY(BP_EQUAL(&ddw->ddw_bp, db->db_blkptr));

	/*
	 * Undo the BP_SET_LSIZE() of dmu_write_direct_ready() for an old
	 * style hole, which is all zeros (see dmu_sync_done()).
	 */
	if (BP_IS_HOLE(&ddw->ddw_bp) &&
	    BP_GET_LOGICAL_BIRTH(&ddw->ddw_bp) == 0)
		BP_ZERO(&ddw->ddw_bp);

	dr->dr_accounted = db->db.db_size;
	dl->dr_overridden_by = ddw->ddw_bp;
	dl->dr_copies = ddw->ddw_copies;
	dl->dr_gang_copies = ddw->ddw_gang_copies;
	dl->dr_nopwrite = ddw->ddw_nopwrite;
	dl->dr_diowrite = B_TRUE;
	dl->dr_override_state = DR_OVERRIDDEN;
	db->db_state = DB_UNCACHED;

	mutex_exit(&db->db_mtx);

	dmu_objset_willuse_space(db->db_objset, db->db.db_size, tx);
}

/*
 * Write whole blocks with Direct I/O.  Either all of them are written, or on
 * error none: every block then keeps the contents it had, including changes
 * made earlier in this TXG, which the caller may have logged or reported as
 * written.  The caller must keep others from changing or syncing out these
 * blocks meanwhile (the ZPL holds the range lock), and tx keeps the TXG open.
 *
 * With copy, write from a private copy of the data, so the checksum covers the
 * bytes written even if the caller changes its buffer meanwhile.
 */
static int
dmu_write_abd_impl(dnode_t *dn, uint64_t offset, uint64_t size,
    abd_t *data, dmu_flags_t flags, dmu_tx_t *tx, boolean_t copy,
    boolean_t *verify_failed)
{
	/*
	 * abd_alloc_for_io() takes at most SPA_MAXBLOCKSIZE, so the copy of a
	 * larger range consists of pieces of whole blocks.
	 */
	const uint64_t piece = (SPA_MAXBLOCKSIZE / dn->dn_datablksz) *
	    dn->dn_datablksz;
	const int npieces = copy ? DIV_ROUND_UP(size, piece) : 0;
	abd_t **pieces = NULL;
	dmu_buf_t **dbp;
	dmu_direct_write_t *ddws;
	spa_t *spa = dn->dn_objset->os_spa;
	int numbufs, err;

	ASSERT(flags & DMU_DIRECTIO);

	err = dmu_buf_hold_array_by_dnode(dn, offset,
	    size, B_FALSE, FTAG, &numbufs, &dbp, flags);
	if (err)
		return (err);

	if (copy) {
		pieces = kmem_alloc(npieces * sizeof (abd_t *), KM_SLEEP);
		for (int i = 0; i < npieces; i++) {
			uint64_t off = i * piece;
			uint64_t len = MIN(piece, size - off);

			pieces[i] = abd_alloc_for_io(len, B_FALSE);
			abd_copy_off(pieces[i], data, 0, off, len);
		}
	}

	ddws = vmem_zalloc(numbufs * sizeof (dmu_direct_write_t), KM_SLEEP);
	zio_t *pio = zio_root(spa, NULL, NULL, ZIO_FLAG_CANFAIL);

	for (int i = 0; i < numbufs; i++) {
		dmu_buf_impl_t *db = (dmu_buf_impl_t *)dbp[i];

		uint64_t off = db->db.db_offset - offset;
		abd_t *abd = copy ?
		    abd_get_offset_size(pieces[off / piece], off % piece,
		    dn->dn_datablksz) :
		    abd_get_offset_size(data, off, dn->dn_datablksz);

		zfs_racct_write(spa, db->db.db_size, 1, flags);
		dmu_write_direct(pio, db, abd, tx, &ddws[i]);
	}

	err = zio_wait(pio);

	for (int i = 0; i < npieces; i++)
		abd_free(pieces[i]);
	if (copy)
		kmem_free(pieces, npieces * sizeof (abd_t *));

	for (int i = 0; i < numbufs; i++) {
		dmu_direct_write_t *ddw = &ddws[i];

		if (err == 0) {
			ASSERT0(ddw->ddw_error);
			dmu_write_direct_install((dmu_buf_impl_t *)dbp[i],
			    ddw, tx);
			continue;
		}

		if (ddw->ddw_verify_failed && verify_failed != NULL)
			*verify_failed = B_TRUE;

		/* Free the blocks that were written. */
		if (ddw->ddw_error == 0 && !ddw->ddw_nopwrite &&
		    !BP_IS_HOLE(&ddw->ddw_bp))
			zio_free(spa, dmu_tx_get_txg(tx), &ddw->ddw_bp);
	}

	vmem_free(ddws, numbufs * sizeof (dmu_direct_write_t));
	dmu_buf_rele_array(dbp, numbufs, FTAG);

	return (err);
}

int
dmu_write_abd(dnode_t *dn, uint64_t offset, uint64_t size,
    abd_t *data, dmu_flags_t flags, dmu_tx_t *tx)
{
	return (dmu_write_abd_impl(dn, offset, size, data, flags, tx,
	    B_FALSE, NULL));
}

int
dmu_read_abd(dnode_t *dn, uint64_t offset, uint64_t size,
    abd_t *data, dmu_flags_t flags)
{
	objset_t *os = dn->dn_objset;
	spa_t *spa = os->os_spa;
	dmu_buf_t **dbp;
	int numbufs, err;

	ASSERT(flags & DMU_DIRECTIO);

	err = dmu_buf_hold_array_by_dnode(dn, offset,
	    size, B_FALSE, FTAG, &numbufs, &dbp, flags);
	if (err)
		return (err);

	zio_t *rio = zio_root(spa, NULL, NULL, ZIO_FLAG_CANFAIL);

	for (int i = 0; i < numbufs; i++) {
		dmu_buf_impl_t *db = (dmu_buf_impl_t *)dbp[i];
		abd_t *mbuf;
		zbookmark_phys_t zb;
		blkptr_t *bp;

		mutex_enter(&db->db_mtx);

		SET_BOOKMARK(&zb, dmu_objset_ds(os)->ds_object,
		    db->db.db_object, db->db_level, db->db_blkid);

		/*
		 * If there is another read for this dbuf, we will wait for
		 * that to complete first before checking the db_state below.
		 */
		while (db->db_state == DB_READ)
			cv_wait(&db->db_changed, &db->db_mtx);

		err = dmu_buf_get_bp_from_dbuf(db, &bp);
		if (err) {
			mutex_exit(&db->db_mtx);
			goto error;
		}

		/*
		 * There is no need to read if this is a hole or the data is
		 * cached. This will not be considered a direct read for IO
		 * accounting in the same way that an ARC hit is not counted.
		 */
		if (db->db_state == DB_CACHED || dbuf_is_hole(db, dn, bp)) {
			size_t aoff = offset < db->db.db_offset ?
			    db->db.db_offset - offset : 0;
			size_t boff = offset > db->db.db_offset ?
			    offset - db->db.db_offset : 0;
			size_t len = MIN(size - aoff, db->db.db_size - boff);

			if (db->db_state == DB_CACHED) {
				/*
				 * We need to untransformed the ARC buf data
				 * before we copy it over.
				 */
				err = dmu_buf_untransform_direct(db, spa);
				ASSERT0(err);
				abd_copy_from_buf_off(data,
				    (char *)db->db.db_data + boff, aoff, len);
			} else {
				abd_zero_off(data, aoff, len);
			}

			mutex_exit(&db->db_mtx);
			continue;
		}

		mbuf = make_abd_for_dbuf(db, data, offset, size);
		ASSERT3P(mbuf, !=, NULL);

		/*
		 * The dbuf mutex (db_mtx) must be held when creating the ZIO
		 * for the read. The BP returned from
		 * dmu_buf_get_bp_from_dbuf() could be from a pending block
		 * clone or a yet to be synced Direct I/O write that is in the
		 * dbuf's dirty record. When zio_read() is called, zio_create()
		 * will make a copy of the BP. However, if zio_read() is called
		 * without the mutex being held then the dirty record from the
		 * dbuf could be freed in dbuf_write_done() resulting in garbage
		 * being set for the zio BP.
		 */
		zio_t *cio = zio_read(rio, spa, bp, mbuf, db->db.db_size,
		    dmu_read_abd_done, NULL, ZIO_PRIORITY_SYNC_READ,
		    ZIO_FLAG_CANFAIL | ZIO_FLAG_DIO_READ, &zb);
		mutex_exit(&db->db_mtx);

		zfs_racct_read(spa, db->db.db_size, 1, flags);
		zio_nowait(cio);
	}

	dmu_buf_rele_array(dbp, numbufs, FTAG);

	return (zio_wait(rio));

error:
	dmu_buf_rele_array(dbp, numbufs, FTAG);
	(void) zio_wait(rio);
	return (err);
}

#ifdef _KERNEL
int
dmu_read_uio_direct(dnode_t *dn, zfs_uio_t *uio, uint64_t size,
    dmu_flags_t flags)
{
	offset_t offset = zfs_uio_offset(uio);
	offset_t page_index = (offset - zfs_uio_soffset(uio)) >> PAGESHIFT;
	int err;

	ASSERT(uio->uio_extflg & UIO_DIRECT);
	ASSERT3U(page_index, <, uio->uio_dio.npages);

	abd_t *data = abd_alloc_from_pages(&uio->uio_dio.pages[page_index],
	    offset & (PAGESIZE - 1), size);
	err = dmu_read_abd(dn, offset, size, data, flags);
	abd_free(data);

	if (err == 0)
		zfs_uioskip(uio, size);

	return (err);
}

int
dmu_write_uio_direct(dnode_t *dn, zfs_uio_t *uio, uint64_t size,
    dmu_flags_t flags, dmu_tx_t *tx)
{
	offset_t offset = zfs_uio_offset(uio);
	offset_t page_index = (offset - zfs_uio_soffset(uio)) >> PAGESHIFT;
	boolean_t copy = !!(uio->uio_extflg & UIO_DIO_BOUNCE);
	boolean_t verify_failed = B_FALSE;
	int err;

	ASSERT(uio->uio_extflg & UIO_DIRECT);
	ASSERT3U(page_index, <, uio->uio_dio.npages);

	abd_t *data = abd_alloc_from_pages(&uio->uio_dio.pages[page_index],
	    offset & (PAGESIZE - 1), size);
	err = dmu_write_abd_impl(dn, offset, size, data, flags, tx, copy,
	    &verify_failed);
	/*
	 * The verify fails when the caller changes the buffer while the
	 * write is in flight.  Write this range again from a private copy,
	 * and copy for the rest of this request too.
	 */
	if (err != 0 && verify_failed && !copy) {
		uio->uio_extflg |= UIO_DIO_BOUNCE | UIO_DIO_CKSUM_RETRIED;
		err = dmu_write_abd_impl(dn, offset, size, data, flags, tx,
		    B_TRUE, NULL);
	}
	abd_free(data);

	if (err == 0)
		zfs_uioskip(uio, size);

	return (err);
}
#endif /* _KERNEL */

EXPORT_SYMBOL(dmu_read_abd);
EXPORT_SYMBOL(dmu_write_abd);
