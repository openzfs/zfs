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
 * Destination side of "zpool clonedup".  A destination is one object
 * in one dataset, reached one of three ways: a file in a mounted
 * filesystem through its znode, a block of an open volume through
 * its zvol_state_t, or any object of a dataset nobody else has open
 * by owning the dataset.  The first two exclude concurrent writers
 * with the object's range lock; ownership excludes them outright,
 * since mount, volume open and receive all need ownership too.
 * Everything that needs a znode or a zvol_state_t lives here;
 * dsl_clonedup.c stays at the DMU level.
 */

#include <sys/stat.h>
#include <sys/dsl_clonedup.h>
#include <sys/dsl_pool.h>
#include <sys/dsl_dataset.h>
#include <sys/dsl_prop.h>
#include <sys/dmu.h>
#include <sys/dmu_objset.h>
#include <sys/dmu_tx.h>
#include <sys/dbuf.h>
#include <sys/dnode.h>
#include <sys/sa.h>
#include <sys/txg.h>
#include <sys/zil.h>
#include <sys/zfs_znode.h>
#include <sys/zfs_vfsops.h>
#include <sys/zfs_ioctl.h>
#include <sys/zfs_ioctl_impl.h>
#include <sys/zfs_rlock.h>
#include <sys/zfs_quota.h>
#include <sys/zfs_vnops.h>
#include <sys/blkptr.h>
#include <sys/brt.h>
#include <sys/zap.h>
#include <sys/zvol.h>
#include <sys/zvol_impl.h>

/*
 * Ownership of a dataset is exclusive, so the handles on one
 * owned dataset share it, and the last of them to close disowns.
 */
typedef struct zfs_clonedup_own {
	objset_t	*zco_os;
	zfsvfs_t	*zco_zfsvfs;	/* filesystem: quotas */
	uint64_t	zco_txg;	/* last txg written */
	uint_t		zco_refs;
	boolean_t	zco_lent;	/* a receive owns it */
} zfs_clonedup_own_t;

/*
 * zfs_enter() for the file handles of one batch, taken by the
 * first and left by the last to close, the way zfs_enter_two()
 * enters a filesystem once.  On FreeBSD it is rms_rlock(), and a
 * thread that holds the read cannot take it again while a
 * teardown writer waits.
 */
typedef struct zfs_clonedup_enter {
	uint_t		zce_refs;
} zfs_clonedup_enter_t;

struct zfs_clonedup_dst {
	uint64_t	zcd_object;
	zfsvfs_t	*zcd_zfsvfs;	/* file: zfs_vfs_ref() pin */
	zfs_clonedup_enter_t *zcd_enter; /* file: the zfs_enter() */
	znode_t		*zcd_zp;
	zvol_state_t	*zcd_zv;	/* volume: one open count */
	uint64_t	zcd_txg;	/* volume: last txg written */
	objset_t	*zcd_os;	/* owned dataset */
	dnode_t		*zcd_dn;	/* owned: the object */
	zfs_clonedup_own_t *zcd_own;	/* owned: the ownership */
	uint64_t	zcd_pflags;	/* owned file: from its SA */
	uint64_t	zcd_uid;
	uint64_t	zcd_gid;
	uint64_t	zcd_projid;
};

/* zfs_enter() and zfs_exit() must see the same tag */
static char zfs_clonedup_tag;

/*
 * Hold the dataset just long enough to learn its type and, for a
 * volume, its name, which the caller frees.  Snapshots are never
 * destinations.
 */
static int
zfs_clonedup_dst_lookup(dsl_pool_t *dp, uint64_t dsobj,
    dmu_objset_type_t *typep, char **namep)
{
	dsl_dataset_t *ds;
	objset_t *os = NULL;
	int err;

	dsl_pool_config_enter(dp, FTAG);
	err = dsl_dataset_hold_obj(dp, dsobj, FTAG, &ds);
	if (err == 0) {
		if (ds->ds_is_snapshot)
			err = SET_ERROR(EBUSY);
		else
			err = dmu_objset_from_ds(ds, &os);
		if (err == 0)
			*typep = dmu_objset_type(os);
		if (err == 0 && *typep == DMU_OST_ZVOL) {
			*namep = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN,
			    KM_SLEEP);
			dsl_dataset_name(ds, *namep);
		}
		dsl_dataset_rele(ds, FTAG);
	}
	dsl_pool_config_exit(dp, FTAG);
	return (err);
}

/*
 * getzfsvfs_impl() with a reference that never sleeps: an unmount in
 * progress takes os_user_ptr_lock after its vfs_busy() holders have
 * drained, and on FreeBSD a plain vfs_busy() waits for the unmount.
 */
static int
zfs_clonedup_vfs_hold(objset_t *os, zfsvfs_t **zfvp)
{
	int err;

	if (dmu_objset_type(os) != DMU_OST_ZFS)
		return (SET_ERROR(EINVAL));
	mutex_enter(&os->os_user_ptr_lock);
	*zfvp = dmu_objset_get_user(os);
	err = zfs_vfs_ref_nowait(zfvp);
	mutex_exit(&os->os_user_ptr_lock);
	return (err);
}

/*
 * A file of a filesystem the caller has entered, held as a znode.
 * It has to be a regular file the apply may write.  zfs_zget()
 * answers EINVAL for an object that holds no znode, which is ENOENT
 * here, and any other error is returned as it is.
 */
static int
zfs_clonedup_file_get(zfsvfs_t *zfsvfs, uint64_t object,
    znode_t **zpp)
{
	znode_t *zp;
	int err;

	if (zfs_is_readonly(zfsvfs))
		return (SET_ERROR(EROFS));
	err = zfs_zget(zfsvfs, object, &zp);
	if (err == EINVAL)
		return (SET_ERROR(ENOENT));
	if (err != 0)
		return (err);
	if (zfs_verify_zp(zp) != 0 || !S_ISREG(zp->z_mode) ||
	    zp->z_unlinked) {
		zrele(zp);
		return (SET_ERROR(ENOENT));
	}
	if (zp->z_pflags & ZFS_IMMUTABLE) {
		zrele(zp);
		return (SET_ERROR(EPERM));
	}
	*zpp = zp;
	return (0);
}

/*
 * A mounted filesystem is pinned through its zfsvfs, then the file is
 * held as a znode.  EBUSY means not mounted or on its way out.
 */
static int
zfs_clonedup_file_open(spa_t *spa, uint64_t dsobj, uint64_t object,
    zfs_clonedup_dst_t **dstp)
{
	dsl_pool_t *dp = spa_get_dsl(spa);
	dsl_dataset_t *ds;
	objset_t *os = NULL;
	zfsvfs_t *zfsvfs = NULL;
	znode_t *zp;
	zfs_clonedup_dst_t *dst;
	int err;

	dsl_pool_config_enter(dp, FTAG);
	err = dsl_dataset_hold_obj(dp, dsobj, FTAG, &ds);
	if (err == 0) {
		err = dmu_objset_from_ds(ds, &os);
		if (err == 0)
			err = zfs_clonedup_vfs_hold(os, &zfsvfs);
		dsl_dataset_rele(ds, FTAG);
	}
	dsl_pool_config_exit(dp, FTAG);

	if (err == ESRCH || err == EINVAL)
		err = SET_ERROR(EBUSY);
	if (err != 0)
		return (err);

	/* From here the pin keeps the zfsvfs and objset alive. */
	if (zfs_enter(zfsvfs, &zfs_clonedup_tag) != 0) {
		zfs_vfs_rele(zfsvfs);
		return (SET_ERROR(EBUSY));
	}
	err = zfs_clonedup_file_get(zfsvfs, object, &zp);
	if (err != 0) {
		zfs_exit(zfsvfs, &zfs_clonedup_tag);
		zfs_vfs_rele(zfsvfs);
		return (err);
	}

	dst = kmem_zalloc(sizeof (*dst), KM_SLEEP);
	dst->zcd_object = object;
	dst->zcd_zfsvfs = zfsvfs;
	dst->zcd_enter = kmem_alloc(sizeof (*dst->zcd_enter),
	    KM_SLEEP);
	dst->zcd_enter->zce_refs = 1;
	dst->zcd_zp = zp;
	*dstp = dst;
	return (0);
}

/*
 * Whether a thread waits for zv_suspend_lock as a writer, which a
 * batch holds as a reader from its first block to its commit, or the
 * volume is open with O_EXCL.  zvol_remove_minors_impl() sets
 * zv_remove_wanted before it waits, and so does the FreeBSD
 * zvol_wait_close() before the removal that follows it.
 * zvol_suspend_lock_writer() counts the other writers in
 * zv_suspend_wanted.  zvol_suspend() runs inside a yield.  Only
 * FreeBSD sets ZVOL_EXCL, for an O_EXCL open, and its opens refuse
 * every other opener while the flag is set, so the apply takes no
 * count then and lets go of one it holds.  The fields are read with
 * no lock, since a verify pass asks while it holds range locks of the
 * volume, and zfs set volsize holds zv_state_lock while it waits for
 * one of them.
 */
static boolean_t
zfs_clonedup_zvol_wanted(zvol_state_t *zv)
{
	return (atomic_load_32(&zv->zv_remove_wanted) != 0 ||
	    atomic_load_32(&zv->zv_suspend_wanted) != 0 ||
	    (atomic_load_32(&zv->zv_flags) & ZVOL_EXCL) != 0);
}

/*
 * An open volume is held the way a block device opener holds it: one
 * count in zv_open_count under zv_state_lock, with zv_suspend_lock as
 * reader until the apply lets go.  The count is what keeps zv_objset
 * and zv_dn alive; a last close by the real opener would otherwise
 * disown the objset under us.  A closed volume, or one
 * without a minor, is EBUSY here and is written through ownership,
 * unless GEOM can taste it, see zfs_clonedup_zvol_tasted().
 * A worker may hold another volume's zv_suspend_lock, so the lookup
 * only tries zvol_state_lock and zv_suspend_lock, and a volume whose
 * locks are not free at once is EBUSY too.
 */
static int
zfs_clonedup_zvol_open(const char *name, uint64_t dsobj,
    uint64_t object, zfs_clonedup_dst_t **dstp)
{
	zvol_state_t *zv;
	zfs_clonedup_dst_t *dst;
	int err = 0;

	if (object != ZVOL_OBJ)
		return (SET_ERROR(ENOENT));

	zv = zvol_tryfind_by_name_hash(name, zvol_name_hash(name));
	if (zv == NULL)
		return (SET_ERROR(EBUSY));
	if (zv->zv_dsobj != dsobj ||
	    (zv->zv_flags & ZVOL_REMOVING) != 0 ||
	    !rw_tryenter(&zv->zv_suspend_lock, RW_READER)) {
		mutex_exit(&zv->zv_state_lock);
		return (SET_ERROR(EBUSY));
	}

	/*
	 * A volume open with O_EXCL owns its objset, so the fallback
	 * to ownership is refused too, and such a volume is never
	 * deduped, see zfs_clonedup_zvol_wanted().
	 */
	if (zv->zv_open_count == 0 ||
	    (zv->zv_flags & ZVOL_RESUME_FAILED) != 0 ||
	    zfs_clonedup_zvol_wanted(zv)) {
		err = SET_ERROR(EBUSY);
	} else if (zv->zv_flags & ZVOL_RDONLY) {
		err = SET_ERROR(EROFS);
	} else {
		zv->zv_open_count++;
		zv->zv_clonedup_opens++;
	}
	if (err != 0) {
		rw_exit(&zv->zv_suspend_lock);
		mutex_exit(&zv->zv_state_lock);
		return (err);
	}
	mutex_exit(&zv->zv_state_lock);

	dst = kmem_zalloc(sizeof (*dst), KM_SLEEP);
	dst->zcd_object = object;
	dst->zcd_zv = zv;
	*dstp = dst;
	return (0);
}

/*
 * The mirror of zvol_release(): the last count out shuts the zvol.
 * zv_clonedup_opens keeps the apply's counts apart, since a FreeBSD
 * rename of a volume in volmode=dev drops every other count.  The
 * count, not zv_suspend_lock, keeps zv_objset owned, so the lock goes
 * first.  That rename holds zv_state_lock while destroy_dev() waits
 * for a write that waits for the lock as a writer.  The count stays
 * until txg has synced, since zvol_shutdown_zv() waits only for a
 * volume whose own writes opened the ZIL.  The last count takes the
 * lock again in zvol_release()'s order, but drops it before
 * zv_state_lock.  Once the count is gone, only zv_state_lock keeps
 * zv from being freed.
 */
static void
zfs_clonedup_zvol_close(zvol_state_t *zv, uint64_t txg)
{
	dsl_pool_t *dp = dmu_objset_pool(zv->zv_objset);
	boolean_t locked = B_FALSE;

	ASSERT(RW_READ_HELD(&zv->zv_suspend_lock));
	rw_exit(&zv->zv_suspend_lock);
	if (txg != 0) {
		(void) txg_wait_synced_flags(dp, txg,
		    TXG_WAIT_SUSPEND);
	}

	mutex_enter(&zv->zv_state_lock);
	if (zv->zv_open_count == 1) {
		locked = B_TRUE;
		if (!rw_tryenter(&zv->zv_suspend_lock, RW_READER)) {
			mutex_exit(&zv->zv_state_lock);
			rw_enter(&zv->zv_suspend_lock, RW_READER);
			mutex_enter(&zv->zv_state_lock);
			if (zv->zv_open_count != 1) {
				rw_exit(&zv->zv_suspend_lock);
				locked = B_FALSE;
			}
		}
	}
	ASSERT3U(zv->zv_clonedup_opens, >, 0);
	ASSERT3U(zv->zv_open_count, >=, zv->zv_clonedup_opens);
	zv->zv_clonedup_opens--;
	zv->zv_open_count--;
	if (zv->zv_open_count == 0) {
		zvol_last_close(zv);
#ifdef __FreeBSD__
		wakeup(zv);
#endif
	}
	if (locked)
		rw_exit(&zv->zv_suspend_lock);
	mutex_exit(&zv->zv_state_lock);
}

/*
 * The quotas of an owned filesystem, read into a zfsvfs the way
 * zfsvfs_hold() reads them for a filesystem nobody has mounted.
 * zfsvfs_create_impl() drops holds tagged with the zfsvfs when it
 * fails.  zfsvfs_create_hold() takes them by name.  Here they are
 * taken by object, and dropped again once it succeeds, since the
 * ownership keeps the objset.
 */
static int
zfs_clonedup_own_zfsvfs(objset_t *os, zfsvfs_t **zfvp)
{
	dsl_pool_t *dp = dmu_objset_pool(os);
	dsl_dataset_t *ds;
	zfsvfs_t *zfsvfs;
	int err;

	zfsvfs = kmem_zalloc(sizeof (*zfsvfs), KM_SLEEP);
	spa_open_ref(dp->dp_spa, zfsvfs);
	dsl_pool_config_enter(dp, zfsvfs);
	err = dsl_dataset_hold_obj(dp, dmu_objset_id(os), zfsvfs,
	    &ds);
	if (err != 0) {
		dsl_pool_rele(dp, zfsvfs);
		kmem_free(zfsvfs, sizeof (*zfsvfs));
		return (err);
	}
	zfsvfs->z_use_hold = B_TRUE;
	err = zfsvfs_create_impl(zfvp, zfsvfs, os);
	if (err == 0)
		dmu_objset_rele(os, zfsvfs);
	return (err);
}

/*
 * An owned file's flags, owner, mode and links, read from its SA as
 * zfs_znode_alloc() reads them.  Nothing else can change them while
 * the dataset is owned.  Anything but a regular file with a link
 * answers ENOENT, as zfs_clonedup_file_get() does for a mounted one.
 */
static int
zfs_clonedup_own_attrs(zfs_clonedup_dst_t *dst,
    const dmu_object_info_t *doi)
{
	zfsvfs_t *zfsvfs = dst->zcd_own->zco_zfsvfs;
	sa_bulk_attr_t bulk[5];
	sa_handle_t *hdl;
	uint64_t mode = 0, links = 0;
	int count = 0;
	int err;

	if (doi->doi_bonus_type != DMU_OT_SA &&
	    (doi->doi_bonus_type != DMU_OT_ZNODE ||
	    doi->doi_bonus_size < sizeof (znode_phys_t)))
		return (SET_ERROR(ENOENT));
	err = sa_handle_get(dst->zcd_os, dst->zcd_object, NULL,
	    SA_HDL_PRIVATE, &hdl);
	if (err != 0)
		return (err);
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_FLAGS(zfsvfs), NULL,
	    &dst->zcd_pflags, 8);
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_UID(zfsvfs), NULL,
	    &dst->zcd_uid, 8);
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_GID(zfsvfs), NULL,
	    &dst->zcd_gid, 8);
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_MODE(zfsvfs), NULL,
	    &mode, 8);
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_LINKS(zfsvfs), NULL,
	    &links, 8);
	err = sa_bulk_lookup(hdl, bulk, count);
	if (err == 0 && (!S_ISREG(mode) || links == 0))
		err = SET_ERROR(ENOENT);
	dst->zcd_projid = ZFS_DEFAULT_PROJID;
	/*
	 * A project quota check on an objset that keeps no project
	 * usage yet starts the upgrade that adds it, which dirties
	 * every object in the dataset.  The apply must not rewrite a
	 * dataset that way, and until the upgrade runs there is no
	 * project quota to enforce.
	 */
	if (err == 0 && (dst->zcd_pflags & ZFS_PROJID) &&
	    dmu_objset_projectquota_present(dst->zcd_os))
		err = sa_lookup(hdl, SA_ZPL_PROJID(zfsvfs),
		    &dst->zcd_projid, 8);
	sa_handle_destroy(hdl);
	return (err);
}

/*
 * FreeBSD's GEOM tastes a volume in volmode=geom whenever it has
 * cause to: on a resize, a rename, the last close of a writer, a
 * class load or a new partition table.  A taste opens the volume, and
 * the open of a volume the apply owns waits for the apply to let go,
 * with every other GEOM event queued behind it, and fails after
 * zfs_clonedup_yield_timeout_ms.  So the apply never owns a closed
 * volume that has a GEOM provider, and reads one as a source without
 * a window, see zfs_clonedup_src_ref().
 */
static boolean_t
zfs_clonedup_zvol_tasted(dsl_pool_t *dp, uint64_t dsobj)
{
#ifdef __FreeBSD__
	dsl_dataset_t *ds;
	uint64_t mode = ZFS_VOLMODE_DEFAULT;

	if (zvol_inhibit_dev)
		return (B_FALSE);
	if (dsl_dataset_hold_obj(dp, dsobj, FTAG, &ds) != 0)
		return (B_FALSE);
	(void) dsl_prop_get_int_ds(ds,
	    zfs_prop_to_name(ZFS_PROP_VOLMODE), &mode);
	dsl_dataset_rele(ds, FTAG);
	if (mode == ZFS_VOLMODE_DEFAULT)
		mode = zvol_volmode;
	return (mode == ZFS_VOLMODE_GEOM);
#else
	(void) dp, (void) dsobj;
	return (B_FALSE);
#endif
}

/*
 * Who owns ds: 0 for nobody, EALREADY for another apply worker, which
 * owns a dataset only as its destination, and EBUSY for anybody else.
 */
static int
zfs_clonedup_owner(dsl_dataset_t *ds)
{
	int err = 0;

	mutex_enter(&ds->ds_lock);
	if (ds->ds_owner == &zfs_clonedup_tag)
		err = EALREADY;
	else if (ds->ds_owner != NULL)
		err = EBUSY;
	mutex_exit(&ds->ds_lock);
	return (err);
}

/*
 * A dataset nobody has mounted or open is owned for the duration of
 * the hold.  Ownership is what a mount, a volume open and a receive
 * take, so no writer can appear and no range lock is needed.  EBUSY
 * means somebody else owns it already, or its log has not been
 * replayed yet and the blocks on disk are not the final content.
 * EALREADY means that another worker owns it, see
 * dsl_clonedup_dst_hold().
 * EAGAIN is a closed volume that GEOM can taste, see
 * zfs_clonedup_zvol_tasted(), which counts as busy and is not tried
 * again.
 */
static int
zfs_clonedup_own_open(spa_t *spa, uint64_t dsobj, uint64_t object,
    dmu_objset_type_t type, zfs_clonedup_dst_t **dstp)
{
	dsl_pool_t *dp = spa_get_dsl(spa);
	objset_t *os = NULL;
	zfsvfs_t *zfsvfs = NULL;
	dnode_t *dn = NULL;
	dmu_object_info_t doi;
	zfs_clonedup_dst_t *dst;
	dsl_dataset_t *ds;
	uint64_t ro = 1;
	int err;

	dsl_pool_config_enter(dp, FTAG);
	if (type == DMU_OST_ZVOL &&
	    zfs_clonedup_zvol_tasted(dp, dsobj)) {
		dsl_pool_config_exit(dp, FTAG);
		return (SET_ERROR(EAGAIN));
	}
	err = dmu_objset_own_obj(dp, dsobj, type, B_FALSE, B_FALSE,
	    &zfs_clonedup_tag, &os);
	if (err == 0) {
		(void) dsl_prop_get_int_ds(dmu_objset_ds(os),
		    zfs_prop_to_name(ZFS_PROP_READONLY), &ro);
	} else if (err == EBUSY &&
	    dsl_dataset_hold_obj(dp, dsobj, FTAG, &ds) == 0) {
		if (zfs_clonedup_owner(ds) == EALREADY)
			err = SET_ERROR(EALREADY);
		dsl_dataset_rele(ds, FTAG);
	}
	dsl_pool_config_exit(dp, FTAG);
	if (err != 0)
		return (err);

	if (os->os_encrypted) {
		err = SET_ERROR(ENOENT);
		goto fail;
	}
	if (os->os_zil_header.zh_flags & ZIL_REPLAY_NEEDED) {
		err = SET_ERROR(EBUSY);
		goto fail;
	}
	if (ro != 0) {
		err = SET_ERROR(EROFS);
		goto fail;
	}
	err = dmu_object_info(os, object, &doi);
	if (err == 0 && doi.doi_type != (type == DMU_OST_ZVOL ?
	    DMU_OT_ZVOL : DMU_OT_PLAIN_FILE_CONTENTS))
		err = SET_ERROR(ENOENT);
	if (err != 0)
		goto fail;
	if (type == DMU_OST_ZFS) {
		err = zfs_clonedup_own_zfsvfs(os, &zfsvfs);
		if (err != 0)
			goto fail;
	}
	err = dnode_hold(os, object, &zfs_clonedup_tag, &dn);
	if (err != 0)
		goto fail;

	dst = kmem_zalloc(sizeof (*dst), KM_SLEEP);
	dst->zcd_object = object;
	dst->zcd_os = os;
	dst->zcd_dn = dn;
	dst->zcd_own = kmem_alloc(sizeof (*dst->zcd_own), KM_SLEEP);
	dst->zcd_own->zco_os = os;
	dst->zcd_own->zco_zfsvfs = zfsvfs;
	dst->zcd_own->zco_txg = 0;
	dst->zcd_own->zco_refs = 1;
	dst->zcd_own->zco_lent = B_FALSE;
	if (zfsvfs != NULL) {
		err = zfs_clonedup_own_attrs(dst, &doi);
		if (err != 0) {
			zfs_clonedup_dst_close(dst);
			return (err);
		}
	}
	*dstp = dst;
	return (0);

fail:
	if (zfsvfs != NULL)
		zfsvfs_free(zfsvfs);
	dmu_objset_disown(os, B_FALSE, &zfs_clonedup_tag);
	return (err);
}

/*
 * Another file of the filesystem dst has entered.  The new handle
 * shares dst's zfs_enter() and takes a pin of its own, which an
 * unmount in progress refuses as it would refuse a first open.
 */
static int
zfs_clonedup_file_share(zfs_clonedup_dst_t *dst, uint64_t object,
    zfs_clonedup_dst_t **dstp)
{
	zfsvfs_t *zfsvfs = dst->zcd_zfsvfs;
	zfs_clonedup_dst_t *sh;
	znode_t *zp;
	int err;

	if (zfs_vfs_ref_nowait(&zfsvfs) != 0)
		return (SET_ERROR(EBUSY));
	err = zfs_clonedup_file_get(zfsvfs, object, &zp);
	if (err != 0) {
		zfs_vfs_rele(zfsvfs);
		return (err);
	}
	sh = kmem_zalloc(sizeof (*sh), KM_SLEEP);
	sh->zcd_object = object;
	sh->zcd_zfsvfs = zfsvfs;
	sh->zcd_enter = dst->zcd_enter;
	sh->zcd_enter->zce_refs++;
	sh->zcd_zp = zp;
	*dstp = sh;
	return (0);
}

/*
 * Another object of a dataset that dst holds.  A second owner would
 * be refused, so a handle on an owned dataset shares dst's
 * ownership and the dataset stays owned until both close.  A file
 * handle shares dst's zfs_enter().  A volume has no other object.
 */
int
zfs_clonedup_dst_share(zfs_clonedup_dst_t *dst, uint64_t object,
    zfs_clonedup_dst_t **dstp)
{
	zfs_clonedup_own_t *own = dst->zcd_own;
	dmu_object_info_t doi;
	zfs_clonedup_dst_t *sh;
	dnode_t *dn;
	int err;

	*dstp = NULL;
	if (dst->zcd_enter != NULL)
		return (zfs_clonedup_file_share(dst, object, dstp));
	if (own == NULL)
		return (SET_ERROR(ENOENT));
	err = dmu_object_info(own->zco_os, object, &doi);
	if (err == 0 && doi.doi_type != DMU_OT_PLAIN_FILE_CONTENTS)
		err = SET_ERROR(ENOENT);
	if (err != 0)
		return (err);
	err = dnode_hold(own->zco_os, object, &zfs_clonedup_tag, &dn);
	if (err != 0)
		return (err);
	sh = kmem_zalloc(sizeof (*sh), KM_SLEEP);
	sh->zcd_object = object;
	sh->zcd_os = own->zco_os;
	sh->zcd_dn = dn;
	sh->zcd_own = own;
	own->zco_refs++;
	if (own->zco_zfsvfs != NULL) {
		err = zfs_clonedup_own_attrs(sh, &doi);
		if (err != 0) {
			zfs_clonedup_dst_close(sh);
			return (err);
		}
	}
	*dstp = sh;
	return (0);
}

/*
 * A destination in an objset the caller already owns, such as the
 * dataset a receive is writing into.  The handle borrows that
 * ownership, so its last close neither waits nor disowns, and makes
 * the checks of an owned file.  Another object of the batch shares
 * the loan through zfs_clonedup_dst_share() and its quota reader.
 */
int
zfs_clonedup_dst_wrap(objset_t *os, uint64_t object,
    zfs_clonedup_dst_t **dstp)
{
	dmu_object_info_t doi;
	zfs_clonedup_dst_t *dst;
	zfsvfs_t *zfsvfs = NULL;
	dnode_t *dn;
	int err;

	err = dmu_object_info(os, object, &doi);
	if (err == 0 && doi.doi_type != DMU_OT_PLAIN_FILE_CONTENTS &&
	    doi.doi_type != DMU_OT_ZVOL)
		err = SET_ERROR(ENOENT);
	if (err != 0)
		return (err);
	if (dmu_objset_type(os) == DMU_OST_ZFS) {
		err = zfs_clonedup_own_zfsvfs(os, &zfsvfs);
		if (err != 0)
			return (err);
	}
	err = dnode_hold(os, object, &zfs_clonedup_tag, &dn);
	if (err != 0) {
		if (zfsvfs != NULL)
			zfsvfs_free(zfsvfs);
		return (err);
	}
	dst = kmem_zalloc(sizeof (*dst), KM_SLEEP);
	dst->zcd_object = object;
	dst->zcd_os = os;
	dst->zcd_dn = dn;
	dst->zcd_own = kmem_alloc(sizeof (*dst->zcd_own), KM_SLEEP);
	dst->zcd_own->zco_os = os;
	dst->zcd_own->zco_zfsvfs = zfsvfs;
	dst->zcd_own->zco_txg = 0;
	dst->zcd_own->zco_refs = 1;
	dst->zcd_own->zco_lent = B_TRUE;
	if (zfsvfs != NULL) {
		err = zfs_clonedup_own_attrs(dst, &doi);
		if (err != 0) {
			zfs_clonedup_dst_close(dst);
			return (err);
		}
	}
	*dstp = dst;
	return (0);
}

/*
 * The mounted or open path is tried first, ownership second, and the
 * first path once more if the dataset was mounted or opened between
 * the two.  Whatever is left is EBUSY, or EALREADY for a dataset
 * that another worker owns.
 */
int
zfs_clonedup_dst_open(spa_t *spa, uint64_t dsobj, uint64_t object,
    zfs_clonedup_dst_t **dstp)
{
	dsl_pool_t *dp = spa_get_dsl(spa);
	dmu_objset_type_t type = DMU_OST_NONE;
	char *name = NULL;
	int err;

	*dstp = NULL;
	err = zfs_clonedup_dst_lookup(dp, dsobj, &type, &name);
	if (err != 0)
		goto out;

	if (type == DMU_OST_ZVOL) {
		err = zfs_clonedup_zvol_open(name, dsobj, object,
		    dstp);
		if (err == EBUSY)
			err = zfs_clonedup_own_open(spa, dsobj,
			    object, type, dstp);
		if (err == EBUSY)
			err = zfs_clonedup_zvol_open(name, dsobj,
			    object, dstp);
	} else if (type == DMU_OST_ZFS) {
		err = zfs_clonedup_file_open(spa, dsobj, object,
		    dstp);
		if (err == EBUSY)
			err = zfs_clonedup_own_open(spa, dsobj,
			    object, type, dstp);
		if (err == EBUSY)
			err = zfs_clonedup_file_open(spa, dsobj,
			    object, dstp);
	} else {
		err = SET_ERROR(ENOENT);
	}
out:
	if (name != NULL)
		kmem_free(name, ZFS_MAX_DATASET_NAME_LEN);
	return (err);
}

static void
zfs_clonedup_wait_written(objset_t *os, uint64_t txg)
{
	if (txg != 0) {
		(void) txg_wait_synced_flags(dmu_objset_pool(os), txg,
		    TXG_WAIT_SUSPEND);
	}
}

void
zfs_clonedup_dst_close(zfs_clonedup_dst_t *dst)
{
	if (dst->zcd_zv != NULL) {
		zfs_clonedup_zvol_close(dst->zcd_zv, dst->zcd_txg);
	} else if (dst->zcd_os != NULL) {
		zfs_clonedup_own_t *own = dst->zcd_own;

		dnode_rele(dst->zcd_dn, &zfs_clonedup_tag);
		if (own != NULL && --own->zco_refs == 0) {
			if (!own->zco_lent)
				zfs_clonedup_wait_written(own->zco_os,
				    own->zco_txg);
			if (own->zco_zfsvfs != NULL)
				zfsvfs_free(own->zco_zfsvfs);
			if (!own->zco_lent)
				dmu_objset_disown(own->zco_os,
				    B_FALSE, &zfs_clonedup_tag);
			kmem_free(own, sizeof (*own));
		}
	} else {
		zfsvfs_t *zfsvfs = dst->zcd_zfsvfs;
		zfs_clonedup_enter_t *en = dst->zcd_enter;

		zrele(dst->zcd_zp);
		if (--en->zce_refs == 0) {
			kmem_free(en, sizeof (*en));
			zfs_exit(zfsvfs, &zfs_clonedup_tag);
		}
		zfs_vfs_rele(zfsvfs);
	}
	kmem_free(dst, sizeof (*dst));
}

objset_t *
zfs_clonedup_dst_objset(zfs_clonedup_dst_t *dst)
{
	if (dst->zcd_zv != NULL)
		return (dst->zcd_zv->zv_objset);
	if (dst->zcd_os != NULL)
		return (dst->zcd_os);
	return (dst->zcd_zfsvfs->z_os);
}

uint64_t
zfs_clonedup_dst_object(zfs_clonedup_dst_t *dst)
{
	return (dst->zcd_object);
}

static dmu_object_type_t
zfs_clonedup_dst_type(zfs_clonedup_dst_t *dst)
{
	if (dst->zcd_zv != NULL)
		return (DMU_OT_ZVOL);
	if (dst->zcd_os != NULL)
		return (dst->zcd_dn->dn_type);
	return (DMU_OT_PLAIN_FILE_CONTENTS);
}

dsl_clonedup_kstat_id_t
zfs_clonedup_dst_kind(zfs_clonedup_dst_t *dst)
{
	if (dst->zcd_zv != NULL)
		return (DCK_DST_ZVOL);
	if (dst->zcd_os != NULL)
		return (DCK_DST_OWNED);
	return (DCK_DST_MOUNTED);
}

/*
 * True when this handle holds the dataset through dmu_objset_own(),
 * which no second worker can hold.  A mounted filesystem is pinned
 * by a reference and an open volume by a reader, and several
 * workers can hold either at once.  A receive lends its objset to
 * every worker of its pass.
 */
boolean_t
zfs_clonedup_dst_exclusive(zfs_clonedup_dst_t *dst)
{
	return (dst->zcd_own != NULL && !dst->zcd_own->zco_lent);
}

/* The switch every block cloning path honours. */
boolean_t
zfs_clonedup_bclone_enabled(void)
{
	return (zfs_bclone_enabled != 0);
}

/*
 * The three check functions run the checks of their kind that a
 * clone and a punch share, and confirm the block still exists at
 * that size.  The checks only a clone makes are
 * zfs_clonedup_dst_clone_check()'s.  They return a policy errno, or
 * 0 with *resp ZCR_QUEUED when the block may be written, and
 * otherwise saying why not.  They take no lock, and they never write
 * out a file's cached pages.  That is safe: writeback later stores a
 * page dirtied through a mapping over the clone.
 */
static int
zfs_clonedup_file_check(zfs_clonedup_dst_t *dst, uint64_t off,
    uint64_t blksz, zfs_clonedup_result_t *resp)
{
	znode_t *zp = dst->zcd_zp;
	zfsvfs_t *zfsvfs = dst->zcd_zfsvfs;

	*resp = ZCR_DST_STALE;
	if (zfs_verify_zp(zp) != 0 || !S_ISREG(zp->z_mode))
		return (0);
	if (zfs_is_readonly(zfsvfs))
		return (SET_ERROR(EROFS));
	if (zp->z_pflags & ZFS_IMMUTABLE)
		return (SET_ERROR(EPERM));
	if (zp->z_blksz == blksz && off < zp->z_size)
		*resp = ZCR_QUEUED;
	return (0);
}

static int
zfs_clonedup_zvol_check(zfs_clonedup_dst_t *dst, uint64_t off,
    uint64_t blksz, zfs_clonedup_result_t *resp)
{
	zvol_state_t *zv = dst->zcd_zv;

	*resp = ZCR_DST_STALE;
	if (zv->zv_flags & ZVOL_RDONLY)
		return (SET_ERROR(EROFS));
	if (zv->zv_volblocksize == blksz && off < zv->zv_volsize)
		*resp = ZCR_QUEUED;
	return (0);
}

/*
 * zvol_update_volsize() writes the new size, waits for its txg to
 * sync, and then frees the blocks past it under their range lock as
 * a writer.  zv_volsize changes only after the free, and the free
 * never lowers the in-core dn_maxblkid, so neither shows a shrink in
 * progress.  The size in the volume's ZAP does.  A shrink that comes
 * after this read frees the block once the clone lets go of its
 * lock, in the clone's txg or a later one, and frees the clone too.
 * A shrink and a regrow that both came after the block was queued
 * leave a size that covers the block, while the block itself is
 * gone.  Reading the block pointer again catches that.
 */
static int
zfs_clonedup_zvol_recheck(zfs_clonedup_dst_t *dst, uint64_t off,
    const blkptr_t *dexp)
{
	objset_t *os = dst->zcd_zv->zv_objset;
	uint64_t blksz = BP_GET_LSIZE(dexp);
	uint64_t volsize;
	blkptr_t bp;
	size_t nb = 1;
	int err;

	err = zap_lookup(os, ZVOL_ZAP_OBJ, "size", 8, 1, &volsize);
	if (err == 0 && off >= volsize)
		err = SET_ERROR(ESTALE);
	if (err == 0)
		err = dmu_read_l0_bps(os, ZVOL_OBJ, off, blksz, &bp,
		    &nb);
	if (err == 0 && (nb != 1 ||
	    !zfs_dedupe_bp_same_block(&bp, dexp)))
		err = SET_ERROR(ESTALE);
	return (err);
}

static int
zfs_clonedup_own_check(zfs_clonedup_dst_t *dst, uint64_t off,
    uint64_t blksz, zfs_clonedup_result_t *resp)
{
	dmu_object_info_t doi;

	*resp = ZCR_DST_STALE;
	if (dst->zcd_pflags & ZFS_IMMUTABLE)
		return (SET_ERROR(EPERM));
	dmu_object_info_from_dnode(dst->zcd_dn, &doi);
	if (doi.doi_data_block_size == blksz &&
	    off < doi.doi_max_offset)
		*resp = ZCR_QUEUED;
	return (0);
}

/*
 * The checks a clone makes and a punch does not.  A punch only frees
 * the block, as a hole punch through zfs_space() does, and needs
 * neither matching properties nor room under a quota.  A clone takes
 * the source's block whole.  zfs_clone_range() checks properties,
 * special_small_blocks and quotas, and this checks properties and
 * quotas.  It skips special_small_blocks on purpose.  The apply makes
 * these checks when it queues a pair and not again under the writer
 * lock, so a property changed, or a user, group or project quota
 * reached, after that does not stop the clone.
 * dsl_clonedup_src_serves() never lets a copy off the special class
 * replace one on it, so the copy on the special class survives.
 */
int
zfs_clonedup_dst_clone_check(zfs_clonedup_dst_t *dst, objset_t *sos)
{
	objset_t *os = zfs_clonedup_dst_objset(dst);
	znode_t *zp = dst->zcd_zp;
	zfsvfs_t *zfsvfs = dst->zcd_zfsvfs;
	uint64_t uid = dst->zcd_uid;
	uint64_t gid = dst->zcd_gid;
	uint64_t projid = dst->zcd_projid;

	if (!zfs_bclone_props_match(sos, os))
		return (SET_ERROR(EXDEV));
	if (zp != NULL) {
		uid = KUID_TO_SUID(ZTOUID(zp));
		gid = KGID_TO_SGID(ZTOGID(zp));
		projid = zp->z_projid;
	} else if (dst->zcd_own != NULL) {
		zfsvfs = dst->zcd_own->zco_zfsvfs;
	}
	if (zfsvfs == NULL)
		return (0);
	if (zfs_id_overblockquota(zfsvfs, DMU_USERUSED_OBJECT,
	    uid) ||
	    zfs_id_overblockquota(zfsvfs, DMU_GROUPUSED_OBJECT,
	    gid) ||
	    (projid != ZFS_DEFAULT_PROJID &&
	    zfs_id_overblockquota(zfsvfs, DMU_PROJECTUSED_OBJECT,
	    projid)))
		return (SET_ERROR(EDQUOT));
	return (0);
}

static void
zfs_clonedup_tx_hold_clone(dmu_tx_t *tx, zfs_clonedup_dst_t *dst,
    uint64_t off, uint64_t len, uint64_t blksz)
{
	dmu_buf_impl_t *db;

	if (dst->zcd_zv != NULL) {
		dmu_tx_hold_clone_by_dnode(tx, dst->zcd_zv->zv_dn,
		    off, len, blksz);
		return;
	}
	if (dst->zcd_os != NULL) {
		dmu_tx_hold_clone_by_dnode(tx, dst->zcd_dn, off,
		    len, blksz);
		return;
	}
	db = (dmu_buf_impl_t *)sa_get_db(dst->zcd_zp->z_sa_hdl);
	DB_DNODE_ENTER(db);
	dmu_tx_hold_clone_by_dnode(tx, DB_DNODE(db), off, len,
	    blksz);
	DB_DNODE_EXIT(db);
}

/*
 * Whether the destination's block is still dexp, at the size the scan
 * saw.  With bpcheck clear only the checks of its kind run, which is
 * what dsl_clonedup_batch_add() asks for with no lock, right after
 * the caller read the pointer.  The verify pass and the clone ask for
 * all of it under the block's range lock, or with the dataset owned.
 * Returns a policy errno, an I/O errno with *resp ZCR_ERROR, or 0
 * with *resp ZCR_QUEUED, ZCR_DST_STALE or ZCR_DST_DIRTY.
 */
int
zfs_clonedup_dst_check(zfs_clonedup_dst_t *dst, uint64_t blkid,
    const blkptr_t *dexp, boolean_t bpcheck,
    zfs_clonedup_result_t *resp)
{
	objset_t *os = zfs_clonedup_dst_objset(dst);
	uint64_t object = dst->zcd_object;
	uint64_t blksz = BP_GET_LSIZE(dexp);
	uint64_t off = blkid * blksz;
	blkptr_t bp;
	size_t nb = 1;
	int err;

	if (dst->zcd_zv != NULL)
		err = zfs_clonedup_zvol_check(dst, off, blksz, resp);
	else if (dst->zcd_os != NULL)
		err = zfs_clonedup_own_check(dst, off, blksz, resp);
	else
		err = zfs_clonedup_file_check(dst, off, blksz, resp);
	if (err != 0 || *resp != ZCR_QUEUED || !bpcheck)
		return (err);

	err = dsl_clonedup_src_in_range(os, object, blkid, blksz);
	if (err == 0) {
		err = dmu_read_l0_bps(os, object, off, blksz, &bp,
		    &nb);
		if (err == EINVAL)
			err = SET_ERROR(ESTALE);
	}
	if (err == EAGAIN) {
		*resp = ZCR_DST_DIRTY;
		return (0);
	}
	if (err != 0 && !dsl_clonedup_err_moved(err)) {
		*resp = ZCR_ERROR;
		return (err);
	}
	if (err != 0 || nb != 1 ||
	    !zfs_dedupe_bp_same_block(&bp, dexp))
		*resp = ZCR_DST_STALE;
	return (0);
}

/*
 * The shift from the id of a destination block to the id of its
 * level-1 indirect block, 0 once the object is gone.
 */
uint_t
zfs_clonedup_dst_epbs(zfs_clonedup_dst_t *dst)
{
	dmu_object_info_t doi;

	if (dmu_object_info(zfs_clonedup_dst_objset(dst),
	    dst->zcd_object, &doi) != 0)
		return (0);
	return (highbit64(doi.doi_metadata_block_size) - 1 -
	    SPA_BLKPTRSHIFT);
}

/*
 * Hold blocks blkid to blkid + nb - 1 of the destination, nclone
 * of which get a clone.  dmu_tx_hold_clone_by_dnode() reserves
 * sync space for every block of the range, so the hold gives back
 * the reserve of the blocks that get no clone.  A hold whose count
 * failed has set tx_err and reserved nothing.
 * With punch set the blocks are freed instead, and a free hold
 * reserves nothing for each block.
 */
void
zfs_clonedup_dst_tx_hold(dmu_tx_t *tx, zfs_clonedup_dst_t *dst,
    uint64_t blkid, uint64_t nb, uint64_t nclone, uint64_t blksz,
    boolean_t punch)
{
	uint64_t off = blkid * blksz;

	if (punch) {
		dmu_tx_hold_free(tx, dst->zcd_object, off,
		    nb * blksz);
		return;
	}
	zfs_clonedup_tx_hold_clone(tx, dst, off, nb * blksz, blksz);
	if (tx->tx_err == 0 && nclone < nb) {
		tx->tx_sync_reserve -= (nb - nclone) *
		    brt_sync_dirty_est(dmu_tx_pool(tx)->dp_spa);
	}
}

static zfs_rangelock_t *
zfs_clonedup_dst_rangelock(zfs_clonedup_dst_t *dst)
{
	if (dst->zcd_zv != NULL)
		return (&dst->zcd_zv->zv_rangelock);
	if (dst->zcd_os != NULL)
		return (NULL);
	return (&dst->zcd_zp->z_rangelock);
}

/*
 * Range locks are only ever tried.  A worker holds a block's lock for
 * one verify pass or for one clone, and never while it waits for
 * anything else, so whoever wants the block waits no longer than for
 * those reads or that clone.  EAGAIN means somebody else holds the
 * block, and the caller waits for them once it holds nothing, see
 * dsl_clonedup_lock_wait().  An owned dataset needs no lock, and
 * *lockp stays NULL.
 */
int
zfs_clonedup_dst_lock(zfs_clonedup_dst_t *dst, uint64_t blkid,
    uint64_t blksz, boolean_t writer, void **lockp)
{
	zfs_rangelock_t *rl = zfs_clonedup_dst_rangelock(dst);

	*lockp = NULL;
	if (rl == NULL)
		return (0);
	*lockp = zfs_rangelock_tryenter(rl, blkid * blksz, blksz,
	    writer ? RL_WRITER : RL_READER);
	return (*lockp == NULL ? SET_ERROR(EAGAIN) : 0);
}

/* zfs_clonedup_dst_lock() for a commit, see ZCD_LOCK_TRIES. */
int
zfs_clonedup_dst_lock_tries(zfs_clonedup_dst_t *dst, uint64_t blkid,
    uint64_t blksz, boolean_t writer, uint_t *napsp, void **lockp)
{
	int err;

	err = zfs_clonedup_dst_lock(dst, blkid, blksz, writer, lockp);
	for (uint_t t = 1; err != 0 && t < ZCD_LOCK_TRIES &&
	    *napsp > 0; t++) {
		(*napsp)--;
		zfs_sleep_until(gethrtime() +
		    USEC2NSEC(ZCD_LOCK_NAP_US));
		err = zfs_clonedup_dst_lock(dst, blkid, blksz, writer,
		    lockp);
	}
	return (err);
}

/*
 * Whether the block's lock is free now: it is tried and dropped
 * again, and nothing is kept.  The caller holds no range lock and no
 * transaction, see dsl_clonedup_lock_wait().
 */
boolean_t
zfs_clonedup_dst_lock_free(zfs_clonedup_dst_t *dst, uint64_t blkid,
    uint64_t blksz, boolean_t writer)
{
	void *lock;

	if (zfs_clonedup_dst_lock(dst, blkid, blksz, writer,
	    &lock) != 0)
		return (B_FALSE);
	zfs_clonedup_dst_unlock(lock);
	return (B_TRUE);
}

/*
 * Whether a writer waits for a range of dst's file or volume, see
 * dsl_clonedup_verify_lock().
 */
boolean_t
zfs_clonedup_dst_write_waiting(zfs_clonedup_dst_t *dst)
{
	zfs_rangelock_t *rl = zfs_clonedup_dst_rangelock(dst);

	return (rl != NULL && zfs_rangelock_write_waiting(rl));
}

void
zfs_clonedup_dst_unlock(void *lock)
{
	if (lock != NULL)
		zfs_rangelock_exit((zfs_locked_range_t *)lock);
}

struct zfs_clonedup_spin {
	zfsvfs_t	*zsp_zfsvfs;
	zvol_state_t	*zsp_zv;
	boolean_t	zsp_closed;	/* zv: no open count */
};

/*
 * What locks the source of a pair: the range lock of its znode, which
 * the reference keeps, or of the volume that a pin or the destination
 * holds, and the locked range while a verify pass holds it.
 */
typedef struct zfs_clonedup_sref {
	zfs_rangelock_t		*zsr_rl;
	zfs_locked_range_t	*zsr_lr;
	znode_t			*zsr_zp;
	uint64_t		zsr_off;
	uint64_t		zsr_len;
} zfs_clonedup_sref_t;

static uintptr_t
zfs_clonedup_dst_pinned(const zfs_clonedup_dst_t *dst)
{
	if (dst == NULL || dst->zcd_os != NULL)
		return (0);
	if (dst->zcd_zv != NULL)
		return ((uintptr_t)dst->zcd_zv);
	return ((uintptr_t)dst->zcd_zfsvfs);
}

/*
 * Whether nobody owns the source's dataset.  Another worker that owns
 * it as a destination writes it with no range lock, so that counts
 * as an owner too.
 */
boolean_t
zfs_clonedup_src_unowned(objset_t *sos)
{
	dsl_dataset_t *ds = dmu_objset_ds(sos);
	boolean_t ok;

	mutex_enter(&ds->ds_lock);
	ok = ds->ds_owner == NULL;
	mutex_exit(&ds->ds_lock);
	return (ok);
}

/*
 * Whether an unmount or a writer of a volume's zv_suspend_lock waits
 * for what dst or pin holds.  FreeBSD's dounmount() sets MNTK_UNMOUNT
 * and then waits for every vfs_busy() count, and for a volume see
 * zfs_clonedup_zvol_wanted().
 */
boolean_t
zfs_clonedup_held_wanted(zfs_clonedup_dst_t *dst,
    struct zfs_clonedup_spin *pin)
{
	boolean_t wanted = B_FALSE;

	if (dst != NULL && dst->zcd_zv != NULL)
		wanted = zfs_clonedup_zvol_wanted(dst->zcd_zv);
	else if (dst != NULL && dst->zcd_os == NULL)
		wanted = zfs_get_vfs_flag_unmounted(
		    dst->zcd_zfsvfs->z_os);
	if (wanted || pin == NULL)
		return (wanted);
	if (pin->zsp_zv != NULL)
		return (zfs_clonedup_zvol_wanted(pin->zsp_zv));
	return (zfs_get_vfs_flag_unmounted(pin->zsp_zfsvfs->z_os));
}

static zvol_state_t *
zfs_clonedup_zvol_pin(const char *name, uint64_t dsobj,
    uintptr_t want)
{
	zvol_state_t *zv;

	zv = zvol_tryfind_by_name_hash(name, zvol_name_hash(name));
	if (zv == NULL)
		return (NULL);
	if ((uintptr_t)zv != want || zv->zv_dsobj != dsobj ||
	    zv->zv_open_count == 0 ||
	    (zv->zv_flags & ZVOL_RESUME_FAILED) != 0 ||
	    (zv->zv_flags & ZVOL_REMOVING) != 0 ||
	    zfs_clonedup_zvol_wanted(zv) ||
	    !rw_tryenter(&zv->zv_suspend_lock, RW_READER)) {
		mutex_exit(&zv->zv_state_lock);
		return (NULL);
	}
	zv->zv_open_count++;
	zv->zv_clonedup_opens++;
	mutex_exit(&zv->zv_state_lock);
	return (zv);
}

static boolean_t zfs_clonedup_src_tasted(objset_t *sos);

/*
 * A closed volume that GEOM can taste is read with no ownership and
 * no window, see zfs_clonedup_zvol_tasted(), and with no open count,
 * since a count would make GEOM's open of the volume skip
 * zvol_first_open().  The pin holds zv_suspend_lock as a reader
 * instead, found and tried as the other volume pins find and try it,
 * and the volume's range lock keeps a writer off a block while a
 * verify pass reads it.  zvol_remove_minors_impl() takes
 * zv_suspend_lock as a writer before it frees the zvol_state_t, so
 * the pin keeps the zv and its range lock alive.  A resize frees a
 * block of the volume only under its range lock, and an opener
 * writes one only under that lock.
 */
static int
zfs_clonedup_zvol_pin_closed(objset_t *sos,
    struct zfs_clonedup_spin **pinp)
{
	dsl_dataset_t *ds = dmu_objset_ds(sos);
	dsl_pool_t *dp = dmu_objset_pool(sos);
	struct zfs_clonedup_spin *pin;
	zvol_state_t *zv;
	char *name;

	name = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);
	dsl_pool_config_enter(dp, FTAG);
	dsl_dataset_name(ds, name);
	dsl_pool_config_exit(dp, FTAG);
	zv = zvol_tryfind_by_name_hash(name, zvol_name_hash(name));
	kmem_free(name, ZFS_MAX_DATASET_NAME_LEN);
	if (zv == NULL)
		return (SET_ERROR(EBUSY));
	if (zv->zv_dsobj != ds->ds_object ||
	    (zv->zv_flags & ZVOL_REMOVING) != 0 ||
	    zfs_clonedup_zvol_wanted(zv) ||
	    !rw_tryenter(&zv->zv_suspend_lock, RW_READER)) {
		mutex_exit(&zv->zv_state_lock);
		return (SET_ERROR(EBUSY));
	}
	mutex_exit(&zv->zv_state_lock);
	pin = kmem_zalloc(sizeof (*pin), KM_SLEEP);
	pin->zsp_zv = zv;
	pin->zsp_closed = B_TRUE;
	*pinp = pin;
	return (0);
}

int
zfs_clonedup_src_pin(objset_t *sos, zfs_clonedup_dst_t *dst,
    struct zfs_clonedup_spin **pinp)
{
	dsl_dataset_t *ds = dmu_objset_ds(sos);
	dsl_pool_t *dp = dmu_objset_pool(sos);
	uintptr_t below = zfs_clonedup_dst_pinned(dst);
	struct zfs_clonedup_spin *pin;
	zfsvfs_t *zfsvfs = NULL;
	zvol_state_t *zv = NULL;
	uintptr_t at = 0;
	char *name;
	int owner;

	*pinp = NULL;
	if (ds->ds_is_snapshot ||
	    (dst != NULL && zfs_clonedup_dst_objset(dst) == sos))
		return (0);
	owner = zfs_clonedup_owner(ds);
	if (owner == EALREADY)
		return (SET_ERROR(EALREADY));
	if (owner == 0) {
		if (!zfs_clonedup_src_tasted(sos))
			return (0);
		return (zfs_clonedup_zvol_pin_closed(sos, pinp));
	}
	if (dmu_objset_type(sos) == DMU_OST_ZFS &&
	    zfs_clonedup_vfs_hold(sos, &zfsvfs) != 0)
		zfsvfs = NULL;
	if (zfsvfs != NULL) {
		/* address order, as zfs_enter_two() takes two */
		if ((uintptr_t)zfsvfs < below) {
			zfs_vfs_rele(zfsvfs);
			return (SET_ERROR(EDEADLK));
		}
		if (zfs_enter(zfsvfs, &zfs_clonedup_tag) != 0) {
			zfs_vfs_rele(zfsvfs);
			return (SET_ERROR(EBUSY));
		}
	} else if (dmu_objset_type(sos) == DMU_OST_ZVOL) {
		name = kmem_alloc(ZFS_MAX_DATASET_NAME_LEN, KM_SLEEP);
		dsl_pool_config_enter(dp, FTAG);
		dsl_dataset_name(ds, name);
		dsl_pool_config_exit(dp, FTAG);
		zv = zvol_tryfind_by_name_hash(name,
		    zvol_name_hash(name));
		if (zv != NULL) {
			if (zv->zv_dsobj == ds->ds_object &&
			    zv->zv_open_count > 0 &&
			    !(zv->zv_flags & ZVOL_RESUME_FAILED) &&
			    (zv->zv_flags & ZVOL_REMOVING) == 0 &&
			    !zfs_clonedup_zvol_wanted(zv))
				at = (uintptr_t)zv;
			mutex_exit(&zv->zv_state_lock);
		}
		zv = NULL;
		if (at != 0 && at > below)
			zv = zfs_clonedup_zvol_pin(name,
			    ds->ds_object, at);
		kmem_free(name, ZFS_MAX_DATASET_NAME_LEN);
		if (at != 0 && at < below)
			return (SET_ERROR(EDEADLK));
	}
	if (zfsvfs == NULL && zv == NULL)
		return (SET_ERROR(EBUSY));
	pin = kmem_zalloc(sizeof (*pin), KM_SLEEP);
	pin->zsp_zfsvfs = zfsvfs;
	pin->zsp_zv = zv;
	*pinp = pin;
	return (0);
}

void
zfs_clonedup_src_unpin(struct zfs_clonedup_spin *pin)
{
	if (pin == NULL)
		return;
	if (pin->zsp_zv != NULL && pin->zsp_closed) {
		rw_exit(&pin->zsp_zv->zv_suspend_lock);
	} else if (pin->zsp_zv != NULL) {
		zfs_clonedup_zvol_close(pin->zsp_zv, 0);
	} else {
		zfs_exit(pin->zsp_zfsvfs, &zfs_clonedup_tag);
		zfs_vfs_rele(pin->zsp_zfsvfs);
	}
	kmem_free(pin, sizeof (*pin));
}

/*
 * Find what locks the source of a pair: the range lock of its file in
 * a mounted filesystem or of its volume, reached through pin or
 * through dst, or none.  A source in a dataset nobody owns needs
 * none, and *windowp then says the verify must keep owners off the
 * dataset while it reads, see dsl_clonedup_window_open().  A closed
 * volume that GEOM can taste gets no window, since a taste must
 * never wait, see zfs_clonedup_zvol_tasted(), and pin locks it
 * instead, see zfs_clonedup_zvol_pin_closed().  The znode stays held
 * until zfs_clonedup_src_rele(), so a remove frees the block only
 * once the batch is done with it.  The pointer is checked here with
 * no lock, and again under the lock.  EBUSY is a source that another
 * owner has, or a closed volume GEOM can taste, that pin does not
 * reach.  EALREADY is one that another worker owns.
 */
static boolean_t
zfs_clonedup_src_tasted(objset_t *sos)
{
	dsl_pool_t *dp = dmu_objset_pool(sos);
	boolean_t tasted;

	if (dmu_objset_type(sos) != DMU_OST_ZVOL)
		return (B_FALSE);
	dsl_pool_config_enter(dp, FTAG);
	tasted = zfs_clonedup_zvol_tasted(dp,
	    dmu_objset_ds(sos)->ds_object);
	dsl_pool_config_exit(dp, FTAG);
	return (tasted);
}

int
zfs_clonedup_src_ref(struct zfs_clonedup_spin *pin,
    zfs_clonedup_dst_t *dst, objset_t *sos, uint64_t sobj,
    uint64_t sblkid, const blkptr_t *sexp, void **refp,
    boolean_t *windowp, zfs_clonedup_result_t *resp)
{
	uint64_t sblksz = BP_GET_LSIZE(sexp);
	boolean_t same = dst != NULL &&
	    zfs_clonedup_dst_objset(dst) == sos;
	zfs_clonedup_sref_t *sr;
	zfs_rangelock_t *rl = NULL;
	zfsvfs_t *zfsvfs = NULL;
	znode_t *zp = NULL;
	blkptr_t bp;
	int err;

	*refp = NULL;
	*windowp = B_FALSE;
	*resp = ZCR_ERROR;
	if (pin != NULL) {
		if (pin->zsp_zv != NULL)
			rl = &pin->zsp_zv->zv_rangelock;
		zfsvfs = pin->zsp_zfsvfs;
	} else if (same && dst->zcd_zv != NULL) {
		rl = &dst->zcd_zv->zv_rangelock;
	} else if (same) {
		if (dst->zcd_os == NULL)
			zfsvfs = dst->zcd_zfsvfs;
	} else if (dmu_objset_ds(sos)->ds_is_snapshot) {
		/* nothing writes a snapshot, owned or not */
	} else if ((err = zfs_clonedup_owner(
	    dmu_objset_ds(sos))) != 0) {
		return (SET_ERROR(err));
	} else if (zfs_clonedup_src_tasted(sos)) {
		return (SET_ERROR(EBUSY));
	} else {
		*windowp = B_TRUE;
	}
	if (zfsvfs != NULL) {
		err = zfs_zget(zfsvfs, sobj, &zp);
		if (err == ENOENT || err == EINVAL) {
			*resp = ZCR_SRC_STALE;
			return (0);
		}
		if (err != 0)
			return (err);
		rl = &zp->z_rangelock;
	}
	err = zfs_clonedup_src_validate(sos, sobj, sblkid, sexp, &bp,
	    resp);
	if (err != 0 || *resp != ZCR_APPLIED) {
		if (zp != NULL)
			zrele(zp);
		return (err);
	}
	*resp = ZCR_QUEUED;
	if (rl == NULL)
		return (0);
	sr = kmem_alloc(sizeof (*sr), KM_SLEEP);
	sr->zsr_rl = rl;
	sr->zsr_lr = NULL;
	sr->zsr_zp = zp;
	sr->zsr_off = sblkid * sblksz;
	sr->zsr_len = sblksz;
	*refp = sr;
	return (0);
}

/* Try the source's range lock as a reader; EAGAIN if it is taken. */
int
zfs_clonedup_src_lock(void *ref)
{
	zfs_clonedup_sref_t *sr = ref;

	if (sr == NULL || sr->zsr_rl == NULL)
		return (0);
	ASSERT0P(sr->zsr_lr);
	sr->zsr_lr = zfs_rangelock_tryenter(sr->zsr_rl, sr->zsr_off,
	    sr->zsr_len, RL_READER);
	return (sr->zsr_lr == NULL ? SET_ERROR(EAGAIN) : 0);
}

/* zfs_clonedup_dst_lock_free() for the source. */
boolean_t
zfs_clonedup_src_lock_free(void *ref)
{
	if (zfs_clonedup_src_lock(ref) != 0)
		return (B_FALSE);
	zfs_clonedup_src_unlock(ref);
	return (B_TRUE);
}

/* zfs_clonedup_dst_write_waiting() for the source. */
boolean_t
zfs_clonedup_src_write_waiting(void *ref)
{
	zfs_clonedup_sref_t *sr = ref;

	return (sr != NULL && sr->zsr_rl != NULL &&
	    zfs_rangelock_write_waiting(sr->zsr_rl));
}

void
zfs_clonedup_src_unlock(void *ref)
{
	zfs_clonedup_sref_t *sr = ref;

	if (sr != NULL && sr->zsr_lr != NULL) {
		zfs_rangelock_exit(sr->zsr_lr);
		sr->zsr_lr = NULL;
	}
}

/* The same, and whether a writer waited for the lock meanwhile. */
boolean_t
zfs_clonedup_src_unlock_wanted(void *ref)
{
	zfs_clonedup_sref_t *sr = ref;
	boolean_t wanted = B_FALSE;

	if (sr != NULL && sr->zsr_lr != NULL) {
		wanted = zfs_rangelock_exit_wanted(sr->zsr_lr);
		sr->zsr_lr = NULL;
	}
	return (wanted);
}

void
zfs_clonedup_src_rele(void *ref)
{
	zfs_clonedup_sref_t *sr = ref;

	if (sr == NULL)
		return;
	zfs_clonedup_src_unlock(sr);
	if (sr->zsr_zp != NULL)
		zrele(sr->zsr_zp);
	kmem_free(sr, sizeof (*sr));
}

/*
 * Read and check one source block pointer.  The clone calls this
 * once inside the transaction for a run of destinations that share a
 * source, after the wait for the previous txg: the apply visits them
 * together, and a writer that changes the source after the check
 * does so in this txg or a later one, which brt_pending_apply()
 * orders after the clone.  A source whose object is gone or whose
 * pointer changed is stale.  A read that fails for another reason
 * returns its error, with ZCR_ERROR.  The verify pass checks every
 * pair with it too, under the source's range lock, before its reads
 * go out and again after a read fails, see
 * dsl_clonedup_verify_failed().
 */
int
zfs_clonedup_src_validate(objset_t *sos, uint64_t sobj,
    uint64_t sblkid, const blkptr_t *sexp, blkptr_t *bp,
    zfs_clonedup_result_t *resp)
{
	uint64_t sblksz = BP_GET_LSIZE(sexp);
	uint64_t soff = sblkid * sblksz;
	size_t nb = 1;
	int err;

	err = dsl_clonedup_src_in_range(sos, sobj, sblkid, sblksz);
	if (err == 0) {
		err = dmu_read_l0_bps(sos, sobj, soff, sblksz, bp,
		    &nb);
		if (err == EINVAL)
			err = SET_ERROR(ESTALE);
	}
	if (err == EAGAIN) {
		*resp = ZCR_SRC_DIRTY;
		return (0);
	}
	if (err != 0 && !dsl_clonedup_err_moved(err)) {
		*resp = ZCR_ERROR;
		return (err);
	}
	if (err != 0 || nb != 1 ||
	    !zfs_dedupe_bp_same_block(bp, sexp)) {
		*resp = ZCR_SRC_STALE;
		return (0);
	}
	*resp = ZCR_APPLIED;
	return (0);
}

static void
zfs_clonedup_dst_wrote(zfs_clonedup_dst_t *dst, dmu_tx_t *tx)
{
	zfs_clonedup_own_t *own = dst->zcd_own;
	uint64_t txg = dmu_tx_get_txg(tx);

	if (own != NULL)
		own->zco_txg = MAX(own->zco_txg, txg);
	else if (dst->zcd_zv != NULL)
		dst->zcd_txg = MAX(dst->zcd_txg, txg);
}

/*
 * Finish one pair inside a transaction the caller assigned and,
 * unless the source is a snapshot, already waited out the previous
 * txg for.  The caller has just taken the destination's range lock,
 * or owns its dataset, so the block is checked again here, and the
 * source has been checked by the caller when sval is set.  A volume
 * that shrank behind the range lock needs its size read again too.
 * A dry run passes no tx.  It gets the same checks, and nothing
 * changes.
 */
int
zfs_clonedup_dst_finish(zfs_clonedup_dst_t *dst, uint64_t blkid,
    const blkptr_t *dexp, objset_t *sos, uint64_t sobj,
    uint64_t sblkid, const blkptr_t *sexp, const blkptr_t *sval,
    boolean_t punch, dmu_tx_t *tx, zfs_clonedup_result_t *resp)
{
	objset_t *os = zfs_clonedup_dst_objset(dst);
	uint64_t object = dst->zcd_object;
	uint64_t blksz = BP_GET_LSIZE(dexp);
	uint64_t off = blkid * blksz;
	blkptr_t bp;
	dmu_buf_t *db;
	int err;

	err = zfs_clonedup_dst_check(dst, blkid, dexp, B_TRUE, resp);
	if (err != 0 || *resp != ZCR_QUEUED)
		return (err);
	*resp = ZCR_ERROR;

	if (punch && tx == NULL) {
		*resp = ZCR_APPLIED;
		return (0);
	}
	if (punch) {
		err = dmu_free_range(os, object, off, blksz, tx);
		zfs_clonedup_dst_wrote(dst, tx);
		*resp = (err == 0) ? ZCR_APPLIED : ZCR_ERROR;
		return (err);
	}

	if (sval != NULL) {
		bp = *sval;
	} else {
		err = zfs_clonedup_src_validate(sos, sobj, sblkid,
		    sexp, &bp, resp);
		if (err != 0 || *resp != ZCR_APPLIED)
			return (err);
	}
	/*
	 * A snapshot keeps the DVA of a block that dbuf_remap()
	 * moves in its head.  A clone of the snapshot's pointer
	 * counts in the BRT under that DVA, and a free of the head's
	 * pointer frees the block under the new one.  The walk gives
	 * a source on a removing or indirect vdev no pairs, see
	 * dsl_clonedup_src_serves(), and a source whose vdev has
	 * become one since is stale.  A vdev that is neither here
	 * turns indirect only in vdev_remove_complete(), after it
	 * waits for every open txg to sync, this clone's among them.
	 * By then the BRT counts the block, and spa_remap_blkptr()
	 * leaves it alone.
	 */
	if (dsl_clonedup_bp_removing(dmu_objset_spa(os), &bp)) {
		*resp = ZCR_SRC_STALE;
		return (0);
	}
	err = dst->zcd_zv == NULL ? 0 :
	    zfs_clonedup_zvol_recheck(dst, off, dexp);
	if (err == EAGAIN) {
		*resp = ZCR_DST_DIRTY;
		return (0);
	}
	if (err != 0 && !dsl_clonedup_err_moved(err)) {
		*resp = ZCR_ERROR;
		return (err);
	}
	if (err != 0) {
		*resp = ZCR_DST_STALE;
		return (0);
	}
	/*
	 * A pointer's type names the object holding it, so the copy a
	 * volume takes of a file's block, or a file of a volume's,
	 * carries the destination's.  The data and checksum are one.
	 */
	BP_SET_TYPE(&bp, zfs_clonedup_dst_type(dst));
	/*
	 * dmu_brt_clone() holds the destination's buffer under
	 * VERIFY0.  The indirect above it may have left the cache
	 * since the tx hold read it, while the batch waited for the
	 * previous txg.  Hold the buffer here, where a failed read is
	 * an error for this block, and keep it until the clone is in.
	 */
	err = dmu_buf_hold_noread(os, object, off, FTAG, &db);
	if (err != 0)
		return (err);
	if (tx != NULL) {
		err = dmu_brt_clone(os, object, off, blksz, tx,
		    &bp, 1);
		zfs_clonedup_dst_wrote(dst, tx);
	}
	dmu_buf_rele(db, FTAG);
	*resp = (err == 0) ? ZCR_APPLIED : ZCR_ERROR;
	return (err);
}

/*
 * Replace block blkid of the destination, expected to still be dexp,
 * with a clone of the source block, expected to still be sexp.  With
 * punch set the block is known to be all zeros and is freed instead.
 * Returns a policy errno (EPERM, EROFS, and for a clone EDQUOT or
 * EXDEV) or an I/O errno; *resp says what happened otherwise.  With
 * dryrun set it makes the same checks and writes nothing.
 *
 * The destination is protected by its range lock, which this takes as
 * a writer, or as a reader in a dry run, only once the transaction is
 * assigned and the wait below is over, and keeps for the checks and
 * the change alone, or by ownership.  A lock somebody else holds is
 * tried a few more times while the transaction is held, see
 * ZCD_LOCK_TRIES, then waited for with nothing held, for DCL_PASS_MS
 * at most, and tried once more, and then the block is busy: EBUSY, as
 * it is when the worker must let go during that wait, see
 * dsl_clonedup_lock_wait().  A block that a clone in a later txg
 * references counts as one whose lock somebody else holds, see
 * dsl_clonedup_tx_late().  The source is not
 * locked at all: a writer may already hold a transaction in the txg
 * before ours without having dirtied the block yet, and a clone of
 * the bp it is about to free would reference freed space once both
 * txgs sync.  Waiting for
 * the previous txg after assigning ours makes every such writer
 * visible, either as a dirty record or as a changed bp.  Writers in
 * our own txg dirty after our clone, and brt_pending_apply() runs
 * before any free of a txg, so those are safe.  A writer in a later
 * txg either dirtied the block before we read its bp, which
 * dmu_read_l0_bps() reports as EAGAIN, or frees it in a txg that
 * syncs after ours.  A punch frees a block of its own dataset, so it
 * waits only to learn whether a snapshot holds that block, see
 * dsl_clonedup_punch_held().  The waits for a txg go a nap at a time
 * and end with EBUSY once the worker w must let go.
 */
int
zfs_clonedup_dst_apply(dsl_clonedup_t *dcl, dsl_clonedup_worker_t *w,
    zfs_clonedup_dst_t *dst, uint64_t blkid,
    const blkptr_t *dexp, objset_t *sos, uint64_t sobj,
    uint64_t sblkid, const blkptr_t *sexp, boolean_t punch,
    boolean_t dryrun, zfs_clonedup_result_t *resp)
{
	objset_t *os = zfs_clonedup_dst_objset(dst);
	uint64_t blksz = BP_GET_LSIZE(dexp);
	boolean_t held = B_FALSE;
	boolean_t closed = B_FALSE;
	void *lock = NULL;
	dmu_tx_t *tx = NULL;
	uint_t naps = ZCD_LOCK_NAPS;
	int err;

	err = zfs_clonedup_dst_check(dst, blkid, dexp, B_FALSE, resp);
	if (err == 0 && *resp == ZCR_QUEUED && !punch)
		err = zfs_clonedup_dst_clone_check(dst, sos);
	if (err != 0 || *resp != ZCR_QUEUED)
		return (err);

	for (int tries = 0; ; tries++) {
		while (!dryrun) {
			tx = dmu_tx_create(os);
			zfs_clonedup_dst_tx_hold(tx, dst, blkid,
			    1, 1, blksz, punch);
			/* as dmu_free_long_range() marks its frees */
			if (punch)
				dmu_tx_mark_netfree(tx);
			err = dmu_tx_assign(tx, DMU_TX_WAIT);
			if (err != 0) {
				dmu_tx_abort(tx);
				return (err);
			}
			err = dsl_clonedup_apply_paced(dcl, w, tx, 1);
			if (err == 0)
				break;
			if (err != ERESTART)
				return (err);
		}
		if (tx != NULL && punch) {
			err = dsl_clonedup_punch_held(dcl, w, os,
			    dexp, tx, &held);
		} else if (tx != NULL) {
			err = dsl_clonedup_apply_wait_prev(dcl, w,
			    tx);
		}
		if (err != 0) {
			dmu_tx_commit(tx);
			return (err);
		}
		if (zfs_clonedup_dst_lock_tries(dst, blkid, blksz,
		    !dryrun, &naps, &lock) == 0) {
			if (tx == NULL || lock == NULL ||
			    !dsl_clonedup_tx_late(tx, dexp, &closed))
				break;
			zfs_clonedup_dst_unlock(lock);
			lock = NULL;
		}
		if (tx != NULL)
			dmu_tx_commit(tx);
		tx = NULL;
		if (tries != 0 || dsl_clonedup_lock_wait(dcl, w, dst,
		    blkid, blksz, !dryrun) != 0)
			return (SET_ERROR(EBUSY));
	}
	if (held) {
		*resp = ZCR_SRC_STALE;
	} else {
		err = zfs_clonedup_dst_finish(dst, blkid, dexp, sos,
		    sobj, sblkid, sexp, NULL, punch, tx, resp);
	}
	zfs_clonedup_dst_unlock(lock);
	if (tx != NULL)
		dmu_tx_commit(tx);
	return (err);
}
