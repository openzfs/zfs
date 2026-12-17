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
 * in one dataset, reached one of two ways: a file in a mounted
 * filesystem through its znode, or any object of a dataset nobody
 * else has open by owning the dataset.  The first excludes concurrent
 * writers with the object's range lock; ownership excludes them
 * outright, since mount and receive need ownership too.  Everything
 * that needs a znode lives here; dsl_clonedup.c stays at the DMU
 * level.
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

/*
 * Ownership of a dataset is exclusive, so the handles on one
 * owned dataset share it, and the last of them to close disowns.
 */
typedef struct zfs_clonedup_own {
	objset_t	*zco_os;
	zfsvfs_t	*zco_zfsvfs;	/* filesystem: quotas */
	uint64_t	zco_txg;	/* last txg written */
	uint_t		zco_refs;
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
 * Hold the dataset just long enough to learn its type.  Snapshots
 * are never destinations.
 */
static int
zfs_clonedup_dst_lookup(dsl_pool_t *dp, uint64_t dsobj,
    dmu_objset_type_t *typep)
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
 * A file system nobody has mounted is owned for the duration of the
 * hold.  Ownership is what a mount and a receive take, so no writer
 * can appear and no range lock is needed.  EBUSY means somebody else
 * owns it already, or its log has not been replayed yet and the
 * blocks on disk are not the final content.  EALREADY means that
 * another worker owns it, see dsl_clonedup_dst_hold().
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
	if (err == 0 && doi.doi_type != DMU_OT_PLAIN_FILE_CONTENTS)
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
 * handle shares dst's zfs_enter().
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
 * The mounted path is tried first, ownership second, and the mounted
 * path once more if the file system was mounted between the two.
 * Whatever is left is EBUSY, or EALREADY for a file system that
 * another worker owns.
 */
int
zfs_clonedup_dst_open(spa_t *spa, uint64_t dsobj, uint64_t object,
    zfs_clonedup_dst_t **dstp)
{
	dsl_pool_t *dp = spa_get_dsl(spa);
	dmu_objset_type_t type = DMU_OST_NONE;
	int err;

	*dstp = NULL;
	err = zfs_clonedup_dst_lookup(dp, dsobj, &type);
	if (err != 0)
		return (err);

	if (type == DMU_OST_ZFS) {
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
	if (dst->zcd_os != NULL) {
		zfs_clonedup_own_t *own = dst->zcd_own;

		dnode_rele(dst->zcd_dn, &zfs_clonedup_tag);
		if (own != NULL && --own->zco_refs == 0) {
			zfs_clonedup_wait_written(own->zco_os,
			    own->zco_txg);
			if (own->zco_zfsvfs != NULL)
				zfsvfs_free(own->zco_zfsvfs);
			dmu_objset_disown(own->zco_os, B_FALSE,
			    &zfs_clonedup_tag);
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
	if (dst->zcd_os != NULL)
		return (dst->zcd_os);
	return (dst->zcd_zfsvfs->z_os);
}

uint64_t
zfs_clonedup_dst_object(zfs_clonedup_dst_t *dst)
{
	return (dst->zcd_object);
}

dsl_clonedup_kstat_id_t
zfs_clonedup_dst_kind(zfs_clonedup_dst_t *dst)
{
	if (dst->zcd_os != NULL)
		return (DCK_DST_OWNED);
	return (DCK_DST_MOUNTED);
}

/*
 * True when this handle holds the dataset through dmu_objset_own(),
 * which no second worker can hold.  A mounted filesystem is pinned
 * by a reference, and several workers can hold it at once.
 */
boolean_t
zfs_clonedup_dst_exclusive(zfs_clonedup_dst_t *dst)
{
	return (dst->zcd_own != NULL);
}

/* The switch every block cloning path honours. */
boolean_t
zfs_clonedup_bclone_enabled(void)
{
	return (zfs_bclone_enabled != 0);
}

/*
 * The two check functions run the checks of their kind and confirm
 * the block still exists at that size.  The rest of the checks are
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
 * The checks the check functions leave out.  A clone takes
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

	if (dst->zcd_os != NULL)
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
 */
void
zfs_clonedup_dst_tx_hold(dmu_tx_t *tx, zfs_clonedup_dst_t *dst,
    uint64_t blkid, uint64_t nb, uint64_t nclone, uint64_t blksz)
{
	zfs_clonedup_tx_hold_clone(tx, dst, blkid * blksz, nb * blksz,
	    blksz);
	if (tx->tx_err == 0 && nclone < nb) {
		tx->tx_sync_reserve -= (nb - nclone) *
		    brt_sync_dirty_est(dmu_tx_pool(tx)->dp_spa);
	}
}

static zfs_rangelock_t *
zfs_clonedup_dst_rangelock(zfs_clonedup_dst_t *dst)
{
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
};

/*
 * What locks the source of a pair: the range lock of its znode, which
 * the reference keeps, and the locked range while a verify pass holds
 * it.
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
 * Whether an unmount waits for a file system that dst or pin keeps
 * busy.  FreeBSD's dounmount() sets MNTK_UNMOUNT and then waits for
 * every vfs_busy() count, and a batch holds one from its first block
 * to its commit.
 */
boolean_t
zfs_clonedup_held_wanted(zfs_clonedup_dst_t *dst,
    struct zfs_clonedup_spin *pin)
{
	if (dst != NULL && dst->zcd_os == NULL &&
	    zfs_get_vfs_flag_unmounted(dst->zcd_zfsvfs->z_os))
		return (B_TRUE);
	return (pin != NULL &&
	    zfs_get_vfs_flag_unmounted(pin->zsp_zfsvfs->z_os));
}

int
zfs_clonedup_src_pin(objset_t *sos, zfs_clonedup_dst_t *dst,
    struct zfs_clonedup_spin **pinp)
{
	uintptr_t below = zfs_clonedup_dst_pinned(dst);
	struct zfs_clonedup_spin *pin;
	zfsvfs_t *zfsvfs = NULL;
	int owner;

	*pinp = NULL;
	if (dst != NULL && zfs_clonedup_dst_objset(dst) == sos)
		return (0);
	owner = zfs_clonedup_owner(dmu_objset_ds(sos));
	if (owner == 0)
		return (0);
	if (owner == EALREADY)
		return (SET_ERROR(EALREADY));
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
	}
	if (zfsvfs == NULL)
		return (SET_ERROR(EBUSY));
	pin = kmem_zalloc(sizeof (*pin), KM_SLEEP);
	pin->zsp_zfsvfs = zfsvfs;
	*pinp = pin;
	return (0);
}

void
zfs_clonedup_src_unpin(struct zfs_clonedup_spin *pin)
{
	if (pin == NULL)
		return;
	zfs_exit(pin->zsp_zfsvfs, &zfs_clonedup_tag);
	zfs_vfs_rele(pin->zsp_zfsvfs);
	kmem_free(pin, sizeof (*pin));
}

/*
 * Find what locks the source of a pair: the range lock of its file in
 * a mounted filesystem, reached through pin or through dst, or none.
 * A source in a dataset nobody owns needs none, and *windowp
 * then says the verify must keep owners off the dataset while it
 * reads, see dsl_clonedup_window_open().  The znode stays held until
 * zfs_clonedup_src_rele(), so a remove frees the block only once the
 * batch is done with it.  The pointer is checked here with no lock,
 * and again under the lock.  EBUSY is a source that another owner has
 * and pin does not reach, and EALREADY one that another worker owns.
 */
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
	zfsvfs_t *zfsvfs = NULL;
	znode_t *zp = NULL;
	blkptr_t bp;
	int err;

	*refp = NULL;
	*windowp = B_FALSE;
	*resp = ZCR_ERROR;
	if (pin != NULL) {
		zfsvfs = pin->zsp_zfsvfs;
	} else if (same) {
		if (dst->zcd_os == NULL)
			zfsvfs = dst->zcd_zfsvfs;
	} else if ((err = zfs_clonedup_owner(
	    dmu_objset_ds(sos))) != 0) {
		return (SET_ERROR(err));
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
	}
	err = zfs_clonedup_src_validate(sos, sobj, sblkid, sexp, &bp,
	    resp);
	if (err != 0 || *resp != ZCR_APPLIED) {
		if (zp != NULL)
			zrele(zp);
		return (err);
	}
	*resp = ZCR_QUEUED;
	if (zp == NULL)
		return (0);
	sr = kmem_alloc(sizeof (*sr), KM_SLEEP);
	sr->zsr_rl = &zp->z_rangelock;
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

	if (sr == NULL)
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
}

/*
 * Finish one pair inside a transaction the caller assigned and
 * already waited out the previous txg for.  The caller has just taken
 * the destination's range lock, or owns its dataset, so the block is
 * checked again here, and the source has been checked by the caller
 * when sval is set.  A dry run passes no tx.  It gets the same
 * checks, and nothing changes.
 */
int
zfs_clonedup_dst_finish(zfs_clonedup_dst_t *dst, uint64_t blkid,
    const blkptr_t *dexp, objset_t *sos, uint64_t sobj,
    uint64_t sblkid, const blkptr_t *sexp, const blkptr_t *sval,
    dmu_tx_t *tx, zfs_clonedup_result_t *resp)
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
