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
 * Copyright (c) 2012 Cyril Plisko. All rights reserved.
 * Copyright (c) 2013, 2017 by Delphix. All rights reserved.
 * Copyright (c) 2021, 2022 by Pawel Jakub Dawidek
 * Copyright (c) 2026, TrueNAS.
 * Copyright 2026 Oxide Computer Company
 */

#include <sys/types.h>
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/cmn_err.h>
#include <sys/kmem.h>
#include <sys/thread.h>
#include <sys/file.h>
#include <sys/fcntl.h>
#include <sys/vfs.h>
#include <sys/fs/zfs.h>
#include <sys/zfs_znode.h>
#include <sys/zfs_dir.h>
#include <sys/zfs_acl.h>
#include <sys/zfs_fuid.h>
#include <sys/zfs_vnops.h>
#include <sys/spa.h>
#include <sys/zil.h>
#include <sys/zil_impl.h>
#include <sys/byteorder.h>
#include <sys/stat.h>
#include <sys/acl.h>
#include <sys/atomic.h>
#include <sys/cred.h>
#include <sys/zpl.h>
#include <sys/dmu_objset.h>
#include <sys/dsl_dataset.h>
#include <sys/zfeature.h>

/*
 * NB: FreeBSD expects to be able to do vnode locking in lookup and
 * hold the locks across all subsequent VOPs until vput is called.
 * This means that its zfs vnops routines can't do any internal locking.
 * In order to have the same contract as the Linux vnops there would
 * needed to be duplicate locked vnops. If the vnops were used more widely
 * in common code this would likely be preferable. However, currently
 * this is the only file where this is the case.
 */

/*
 * Functions to replay ZFS intent log (ZIL) records
 * The functions are called through a function vector (zfs_replay_vector)
 * which is indexed by the transaction type.
 */

static void
zfs_init_vattr(vattr_t *vap, uint64_t mask, uint64_t mode,
    uint64_t uid, uint64_t gid, uint64_t rdev, uint64_t nodeid)
{
	memset(vap, 0, sizeof (*vap));
	vap->va_mask = (uint_t)mask;
	vap->va_mode = mode;
#if defined(__FreeBSD__) || defined(__APPLE__)
	vap->va_type = IFTOVT(mode);
#endif
	vap->va_uid = (uid_t)(IS_EPHEMERAL(uid)) ? -1 : uid;
	vap->va_gid = (gid_t)(IS_EPHEMERAL(gid)) ? -1 : gid;
	vap->va_rdev = zfs_cmpldev(rdev);
	vap->va_nodeid = nodeid;
}

static int
zfs_replay_error(void *arg1, void *arg2, boolean_t byteswap)
{
	(void) arg1, (void) arg2, (void) byteswap;
	return (SET_ERROR(ENOTSUP));
}

static void
zfs_replay_xvattr(lr_attr_t *lrattr, xvattr_t *xvap)
{
	xoptattr_t *xoap = NULL;
	uint64_t *attrs;
	uint64_t *crtime;
	uint32_t *bitmap;
	void *scanstamp;
	int i;

	xvap->xva_vattr.va_mask |= ATTR_XVATTR;
	if ((xoap = xva_getxoptattr(xvap)) == NULL) {
		xvap->xva_vattr.va_mask &= ~ATTR_XVATTR; /* shouldn't happen */
		return;
	}

	ASSERT(lrattr->lr_attr_masksize == xvap->xva_mapsize);

	bitmap = &lrattr->lr_attr_bitmap;
	for (i = 0; i != lrattr->lr_attr_masksize; i++, bitmap++)
		xvap->xva_reqattrmap[i] = *bitmap;

	attrs = (uint64_t *)(lrattr + lrattr->lr_attr_masksize - 1);
	crtime = attrs + 1;
	scanstamp = (caddr_t)(crtime + 2);

	if (XVA_ISSET_REQ(xvap, XAT_HIDDEN))
		xoap->xoa_hidden = ((*attrs & XAT0_HIDDEN) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_SYSTEM))
		xoap->xoa_system = ((*attrs & XAT0_SYSTEM) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_ARCHIVE))
		xoap->xoa_archive = ((*attrs & XAT0_ARCHIVE) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_READONLY))
		xoap->xoa_readonly = ((*attrs & XAT0_READONLY) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_IMMUTABLE))
		xoap->xoa_immutable = ((*attrs & XAT0_IMMUTABLE) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_NOUNLINK))
		xoap->xoa_nounlink = ((*attrs & XAT0_NOUNLINK) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_APPENDONLY))
		xoap->xoa_appendonly = ((*attrs & XAT0_APPENDONLY) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_NODUMP))
		xoap->xoa_nodump = ((*attrs & XAT0_NODUMP) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_OPAQUE))
		xoap->xoa_opaque = ((*attrs & XAT0_OPAQUE) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_AV_MODIFIED))
		xoap->xoa_av_modified = ((*attrs & XAT0_AV_MODIFIED) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_AV_QUARANTINED))
		xoap->xoa_av_quarantined =
		    ((*attrs & XAT0_AV_QUARANTINED) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_CREATETIME))
		ZFS_TIME_DECODE(&xoap->xoa_createtime, crtime);
	if (XVA_ISSET_REQ(xvap, XAT_AV_SCANSTAMP)) {
		ASSERT(!XVA_ISSET_REQ(xvap, XAT_PROJID));

		memcpy(xoap->xoa_av_scanstamp, scanstamp, AV_SCANSTAMP_SZ);
	} else if (XVA_ISSET_REQ(xvap, XAT_PROJID)) {
		/*
		 * XAT_PROJID and XAT_AV_SCANSTAMP will never be valid
		 * at the same time, so we can share the same space.
		 */
		memcpy(&xoap->xoa_projid, scanstamp, sizeof (uint64_t));
	}
	if (XVA_ISSET_REQ(xvap, XAT_REPARSE))
		xoap->xoa_reparse = ((*attrs & XAT0_REPARSE) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_OFFLINE))
		xoap->xoa_offline = ((*attrs & XAT0_OFFLINE) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_SPARSE))
		xoap->xoa_sparse = ((*attrs & XAT0_SPARSE) != 0);
	if (XVA_ISSET_REQ(xvap, XAT_PROJINHERIT))
		xoap->xoa_projinherit = ((*attrs & XAT0_PROJINHERIT) != 0);
}

static int
zfs_replay_domain_cnt(uint64_t uid, uint64_t gid)
{
	uint64_t uid_idx;
	uint64_t gid_idx;
	int domcnt = 0;

	uid_idx = FUID_INDEX(uid);
	gid_idx = FUID_INDEX(gid);
	if (uid_idx)
		domcnt++;
	if (gid_idx > 0 && gid_idx != uid_idx)
		domcnt++;

	return (domcnt);
}

static void *
zfs_replay_fuid_domain_common(zfs_fuid_info_t *fuid_infop, void *start,
    int domcnt)
{
	int i;

	for (i = 0; i != domcnt; i++) {
		fuid_infop->z_domain_table[i] = start;
		start = (caddr_t)start + strlen(start) + 1;
	}

	return (start);
}

/*
 * Set the uid/gid in the fuid_info structure.
 */
static void
zfs_replay_fuid_ugid(zfs_fuid_info_t *fuid_infop, uint64_t uid, uint64_t gid)
{
	/*
	 * If owner or group are log specific FUIDs then slurp up
	 * domain information and build zfs_fuid_info_t
	 */
	if (IS_EPHEMERAL(uid))
		fuid_infop->z_fuid_owner = uid;

	if (IS_EPHEMERAL(gid))
		fuid_infop->z_fuid_group = gid;
}

/*
 * Load fuid domains into fuid_info_t
 */
static zfs_fuid_info_t *
zfs_replay_fuid_domain(void *buf, void **end, uint64_t uid, uint64_t gid)
{
	int domcnt;

	zfs_fuid_info_t *fuid_infop;

	fuid_infop = zfs_fuid_info_alloc();

	domcnt = zfs_replay_domain_cnt(uid, gid);

	if (domcnt == 0)
		return (fuid_infop);

	fuid_infop->z_domain_table =
	    kmem_zalloc(domcnt * sizeof (char *), KM_SLEEP);

	zfs_replay_fuid_ugid(fuid_infop, uid, gid);

	fuid_infop->z_domain_cnt = domcnt;
	*end = zfs_replay_fuid_domain_common(fuid_infop, buf, domcnt);
	return (fuid_infop);
}

/*
 * load zfs_fuid_t's and fuid_domains into fuid_info_t
 */
static zfs_fuid_info_t *
zfs_replay_fuids(void *start, void **end, int idcnt, int domcnt, uint64_t uid,
    uint64_t gid)
{
	uint64_t *log_fuid = (uint64_t *)start;
	zfs_fuid_info_t *fuid_infop;
	int i;

	fuid_infop = zfs_fuid_info_alloc();
	fuid_infop->z_domain_cnt = domcnt;

	fuid_infop->z_domain_table =
	    kmem_zalloc(domcnt * sizeof (char *), KM_SLEEP);

	for (i = 0; i != idcnt; i++) {
		zfs_fuid_t *zfuid;

		zfuid = kmem_alloc(sizeof (zfs_fuid_t), KM_SLEEP);
		zfuid->z_logfuid = *log_fuid;
		zfuid->z_id = -1;
		zfuid->z_domidx = 0;
		list_insert_tail(&fuid_infop->z_fuids, zfuid);
		log_fuid++;
	}

	zfs_replay_fuid_ugid(fuid_infop, uid, gid);

	*end = zfs_replay_fuid_domain_common(fuid_infop, log_fuid, domcnt);
	return (fuid_infop);
}

static void
zfs_replay_swap_attrs(lr_attr_t *lrattr)
{
	/* swap the lr_attr structure */
	byteswap_uint32_array(lrattr, sizeof (*lrattr));
	/* swap the bitmap */
	byteswap_uint32_array(lrattr + 1, (lrattr->lr_attr_masksize - 1) *
	    sizeof (uint32_t));
	/* swap the attributes, create time + 64 bit word for attributes */
	byteswap_uint64_array((caddr_t)(lrattr + 1) + (sizeof (uint32_t) *
	    (lrattr->lr_attr_masksize - 1)), 3 * sizeof (uint64_t));
}

/*
 * Replay file create with optional ACL, xvattr information as well
 * as option FUID information.
 */
static int
zfs_replay_create_acl(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_acl_create_t *lracl = arg2;
	_lr_create_t *lr = &lracl->lr_create;
	char *name = NULL;		/* location determined later */
	znode_t *dzp;
	znode_t *zp;
	xvattr_t xva;
	int vflg = 0;
	vsecattr_t vsec = { 0 };
	lr_attr_t *lrattr;
	uint8_t *aclstart;
	uint8_t *fuidstart;
	size_t xvatlen = 0;
	uint64_t txtype;
	uint64_t objid;
	uint64_t dnodesize;
	int error;

	ASSERT3U(lr->lr_common.lrc_reclen, >=, sizeof (*lracl));

	txtype = (lr->lr_common.lrc_txtype & ~TX_CI);
	if (byteswap) {
		byteswap_uint64_array(lracl, sizeof (*lracl));
		if (txtype == TX_CREATE_ACL_ATTR ||
		    txtype == TX_MKDIR_ACL_ATTR) {
			lrattr = (lr_attr_t *)&lracl->lr_data[0];
			zfs_replay_swap_attrs(lrattr);
			xvatlen = ZIL_XVAT_SIZE(lrattr->lr_attr_masksize);
		}

		aclstart = &lracl->lr_data[xvatlen];
		zfs_ace_byteswap(aclstart, lracl->lr_acl_bytes, B_FALSE);

		/* swap fuids */
		if (lracl->lr_fuidcnt) {
			byteswap_uint64_array(
			    &aclstart[ZIL_ACE_LENGTH(lracl->lr_acl_bytes)],
			    lracl->lr_fuidcnt * sizeof (uint64_t));
		}
	}

	if ((error = zfs_zget(zfsvfs, lr->lr_doid, &dzp)) != 0)
		return (error);

	objid = LR_FOID_GET_OBJ(lr->lr_foid);
	dnodesize = LR_FOID_GET_SLOTS(lr->lr_foid) << DNODE_SHIFT;

	xva_init(&xva);
	zfs_init_vattr(&xva.xva_vattr, ATTR_MODE | ATTR_UID | ATTR_GID,
	    lr->lr_mode, lr->lr_uid, lr->lr_gid, lr->lr_rdev, objid);

	/*
	 * All forms of zfs create (create, mkdir, mkxattrdir, symlink)
	 * eventually end up in zfs_mknode(), which assigns the object's
	 * creation time, generation number, and dnode size. The generic
	 * zfs_create() has no concept of these attributes, so we smuggle
	 * the values inside the vattr's otherwise unused va_ctime,
	 * va_nblocks, and va_fsid fields.
	 */
	ZFS_TIME_DECODE(&xva.xva_vattr.va_ctime, lr->lr_crtime);
	xva.xva_vattr.va_nblocks = lr->lr_gen;
	xva.xva_vattr.va_fsid = dnodesize;

	error = dnode_try_claim(zfsvfs->z_os, objid, dnodesize >> DNODE_SHIFT);
	if (error)
		goto bail;

	if (lr->lr_common.lrc_txtype & TX_CI)
		vflg |= FIGNORECASE;
	switch (txtype) {
	case TX_CREATE_ACL:
		aclstart = &lracl->lr_data[0];
		fuidstart = &aclstart[ZIL_ACE_LENGTH(lracl->lr_acl_bytes)];
		zfsvfs->z_fuid_replay = zfs_replay_fuids(fuidstart,
		    (void *)&name, lracl->lr_fuidcnt, lracl->lr_domcnt,
		    lr->lr_uid, lr->lr_gid);
		zfs_fallthrough;
	case TX_CREATE_ACL_ATTR:
		if (name == NULL) {
			lrattr = (lr_attr_t *)&lracl->lr_data[0];
			xvatlen = ZIL_XVAT_SIZE(lrattr->lr_attr_masksize);
			xva.xva_vattr.va_mask |= ATTR_XVATTR;
			zfs_replay_xvattr(lrattr, &xva);
		}
		vsec.vsa_mask = VSA_ACE | VSA_ACE_ACLFLAGS;
		vsec.vsa_aclentp = &lracl->lr_data[xvatlen];
		vsec.vsa_aclcnt = lracl->lr_aclcnt;
		vsec.vsa_aclentsz = lracl->lr_acl_bytes;
		vsec.vsa_aclflags = lracl->lr_acl_flags;
		if (zfsvfs->z_fuid_replay == NULL) {
			fuidstart = &lracl->lr_data[xvatlen +
			    ZIL_ACE_LENGTH(lracl->lr_acl_bytes)];
			zfsvfs->z_fuid_replay =
			    zfs_replay_fuids(fuidstart,
			    (void *)&name, lracl->lr_fuidcnt, lracl->lr_domcnt,
			    lr->lr_uid, lr->lr_gid);
		}
		error = zfs_create(dzp, name, &xva.xva_vattr,
		    0, 0, &zp, kcred, vflg, &vsec);
		break;
	case TX_MKDIR_ACL:
		aclstart = &lracl->lr_data[0];
		fuidstart = &aclstart[ZIL_ACE_LENGTH(lracl->lr_acl_bytes)];
		zfsvfs->z_fuid_replay = zfs_replay_fuids(fuidstart,
		    (void *)&name, lracl->lr_fuidcnt, lracl->lr_domcnt,
		    lr->lr_uid, lr->lr_gid);
		zfs_fallthrough;
	case TX_MKDIR_ACL_ATTR:
		if (name == NULL) {
			lrattr = (lr_attr_t *)(caddr_t)(lracl + 1);
			xvatlen = ZIL_XVAT_SIZE(lrattr->lr_attr_masksize);
			zfs_replay_xvattr(lrattr, &xva);
		}
		vsec.vsa_mask = VSA_ACE | VSA_ACE_ACLFLAGS;
		vsec.vsa_aclentp = &lracl->lr_data[xvatlen];
		vsec.vsa_aclcnt = lracl->lr_aclcnt;
		vsec.vsa_aclentsz = lracl->lr_acl_bytes;
		vsec.vsa_aclflags = lracl->lr_acl_flags;
		if (zfsvfs->z_fuid_replay == NULL) {
			fuidstart = &lracl->lr_data[xvatlen +
			    ZIL_ACE_LENGTH(lracl->lr_acl_bytes)];
			zfsvfs->z_fuid_replay =
			    zfs_replay_fuids(fuidstart,
			    (void *)&name, lracl->lr_fuidcnt, lracl->lr_domcnt,
			    lr->lr_uid, lr->lr_gid);
		}
		error = zfs_mkdir(dzp, name, &xva.xva_vattr,
		    &zp, kcred, vflg, &vsec);
		break;
	default:
		error = SET_ERROR(ENOTSUP);
	}

bail:
	if (error == 0 && zp != NULL) {
#ifdef __FreeBSD__
		VOP_UNLOCK(ZTOV(zp));
#endif
		zrele(zp);
	}
	zrele(dzp);

	if (zfsvfs->z_fuid_replay)
		zfs_fuid_info_free(zfsvfs->z_fuid_replay);
	zfsvfs->z_fuid_replay = NULL;

	return (error);
}

static int
zfs_replay_create(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_create_t *lrc = arg2;
	_lr_create_t *lr = &lrc->lr_create;
	char *name = NULL;		/* location determined later */
	char *link;			/* symlink content follows name */
	znode_t *dzp;
	znode_t *zp = NULL;
	xvattr_t xva;
	int vflg = 0;
	lr_attr_t *lrattr;
	void *start;
	size_t xvatlen;
	uint64_t txtype;
	uint64_t objid;
	uint64_t dnodesize;
	int error;

	ASSERT3U(lr->lr_common.lrc_reclen, >, sizeof (*lr));

	txtype = (lr->lr_common.lrc_txtype & ~TX_CI);
	if (byteswap) {
		byteswap_uint64_array(lrc, sizeof (*lrc));
		if (txtype == TX_CREATE_ATTR || txtype == TX_MKDIR_ATTR)
			zfs_replay_swap_attrs((lr_attr_t *)&lrc->lr_data[0]);
	}


	if ((error = zfs_zget(zfsvfs, lr->lr_doid, &dzp)) != 0)
		return (error);

	objid = LR_FOID_GET_OBJ(lr->lr_foid);
	dnodesize = LR_FOID_GET_SLOTS(lr->lr_foid) << DNODE_SHIFT;

	xva_init(&xva);
	zfs_init_vattr(&xva.xva_vattr, ATTR_MODE | ATTR_UID | ATTR_GID,
	    lr->lr_mode, lr->lr_uid, lr->lr_gid, lr->lr_rdev, objid);

	/*
	 * All forms of zfs create (create, mkdir, mkxattrdir, symlink)
	 * eventually end up in zfs_mknode(), which assigns the object's
	 * creation time, generation number, and dnode slot count. The
	 * generic zfs_create() has no concept of these attributes, so
	 * we smuggle the values inside the vattr's otherwise unused
	 * va_ctime, va_nblocks, and va_fsid fields.
	 */
	ZFS_TIME_DECODE(&xva.xva_vattr.va_ctime, lr->lr_crtime);
	xva.xva_vattr.va_nblocks = lr->lr_gen;
	xva.xva_vattr.va_fsid = dnodesize;

	error = dnode_try_claim(zfsvfs->z_os, objid, dnodesize >> DNODE_SHIFT);
	if (error)
		goto out;

	if (lr->lr_common.lrc_txtype & TX_CI)
		vflg |= FIGNORECASE;

	/*
	 * Symlinks don't have fuid info, and CIFS never creates
	 * symlinks.
	 *
	 * The _ATTR versions will grab the fuid info in their subcases.
	 */
	if (txtype != TX_SYMLINK &&
	    txtype != TX_MKDIR_ATTR &&
	    txtype != TX_CREATE_ATTR) {
		start = (void *)&lrc->lr_data[0];
		zfsvfs->z_fuid_replay =
		    zfs_replay_fuid_domain(start, &start,
		    lr->lr_uid, lr->lr_gid);
	}

	switch (txtype) {
	case TX_CREATE_ATTR:
		lrattr = (lr_attr_t *)&lrc->lr_data[0];
		xvatlen = ZIL_XVAT_SIZE(lrattr->lr_attr_masksize);
		zfs_replay_xvattr(lrattr, &xva);
		start = (void *)&lrc->lr_data[xvatlen];
		zfsvfs->z_fuid_replay =
		    zfs_replay_fuid_domain(start, &start,
		    lr->lr_uid, lr->lr_gid);
		name = (char *)start;
		zfs_fallthrough;

	case TX_CREATE:
		if (name == NULL)
			name = (char *)start;
		error = zfs_create(dzp, name, &xva.xva_vattr,
		    0, 0, &zp, kcred, vflg, NULL);
		break;
	case TX_MKDIR_ATTR:
		lrattr = (lr_attr_t *)&lrc->lr_data[0];
		xvatlen = ZIL_XVAT_SIZE(lrattr->lr_attr_masksize);
		zfs_replay_xvattr(lrattr, &xva);
		start = &lrc->lr_data[xvatlen];
		zfsvfs->z_fuid_replay =
		    zfs_replay_fuid_domain(start, &start,
		    lr->lr_uid, lr->lr_gid);
		name = (char *)start;
		zfs_fallthrough;

	case TX_MKDIR:
		if (name == NULL)
			name = (char *)&lrc->lr_data[0];
		error = zfs_mkdir(dzp, name, &xva.xva_vattr,
		    &zp, kcred, vflg, NULL);
		break;
	case TX_MKXATTR:
		error = zfs_make_xattrdir(dzp, &xva.xva_vattr, &zp, kcred);
		break;
	case TX_SYMLINK:
		name = &lrc->lr_data[0];
		link = &lrc->lr_data[strlen(name) + 1];
		error = zfs_symlink(dzp, name, &xva.xva_vattr,
		    link, &zp, kcred, vflg);
		break;
	default:
		error = SET_ERROR(ENOTSUP);
	}

out:
	if (error == 0 && zp != NULL) {
#ifdef __FreeBSD__
		VOP_UNLOCK(ZTOV(zp));
#endif
		zrele(zp);
	}
	zrele(dzp);

	if (zfsvfs->z_fuid_replay)
		zfs_fuid_info_free(zfsvfs->z_fuid_replay);
	zfsvfs->z_fuid_replay = NULL;
	return (error);
}

/*
 * Unnamed (O_TMPFILE) files during replay.
 *
 * A published tmpfile is logged as TX_TMPFILE (create the object unnamed,
 * in the unlinked set), the records that rebuild its contents, and a final
 * TX_LINK.  Between those records the object has no name and no links, so
 * the usual zfs_zget()/zrele() of each replay function would destroy it on
 * release.  Replay therefore holds it, from TX_TMPFILE until its TX_LINK
 * (or the end of replay), on zfsvfs->z_replay_tmpfiles.  The unlinked-set
 * drain skips held znodes.  Whatever is still held when replay finishes was
 * never published and is released unlinked, which frees it.
 *
 * If replay is interrupted after TX_TMPFILE has been replayed and synced,
 * that record is not replayed again, but the object must survive the drain
 * that starts at the next mount; zfs_replay_tmpfile_adopt() finds such
 * objects before the drain and holds them again: those of replayed
 * TX_TMPFILE records whose TX_LINK has not been replayed, if the object's
 * generation matches the record and it has no links.
 *
 * Each of these replay steps records its replay progress in its own
 * transaction (zil_replaying()), so a later replay resumes after the last
 * step that reached disk and never repeats a TX_LINK whose name exists.
 */
static void
zfs_replay_tmpfile_hold(zfsvfs_t *zfsvfs, znode_t *zp)
{
	zfs_replay_tmpfile_linkable(zp, B_TRUE);

	mutex_enter(&zp->z_lock);
	zp->z_replay_tmpfile = B_TRUE;
	mutex_exit(&zp->z_lock);

	mutex_enter(&zfsvfs->z_znodes_lock);
	list_insert_tail(&zfsvfs->z_replay_tmpfiles, zp);
	mutex_exit(&zfsvfs->z_znodes_lock);
}

/* Drop the hold taken by zfs_replay_tmpfile_hold(). */
static void
zfs_replay_tmpfile_release(zfsvfs_t *zfsvfs, znode_t *zp, boolean_t unlinked)
{
	mutex_enter(&zfsvfs->z_znodes_lock);
	list_remove(&zfsvfs->z_replay_tmpfiles, zp);
	mutex_exit(&zfsvfs->z_znodes_lock);

	mutex_enter(&zp->z_lock);
	zp->z_replay_tmpfile = B_FALSE;
	if (unlinked)
		zp->z_unlinked = B_TRUE;
	mutex_exit(&zp->z_lock);
	if (!unlinked)
		zfs_replay_tmpfile_linkable(zp, B_FALSE);
	zrele(zp);
}

/* Hold an existing object for a replayed TX_TMPFILE, if it is that one. */
static boolean_t
zfs_replay_tmpfile_adopt_obj(zfsvfs_t *zfsvfs, uint64_t objid, uint64_t gen)
{
	znode_t *zp;
	uint64_t zgen = 0;

	if (zfs_zget(zfsvfs, objid, &zp) != 0)
		return (B_FALSE);
	/*
	 * A held object with this generation is the one the record
	 * created (or an adopted copy of it); one with another generation
	 * is not, and must not stand in for it.
	 */
	if (sa_lookup(zp->z_sa_hdl, SA_ZPL_GEN(zfsvfs), &zgen,
	    sizeof (zgen)) != 0 || zgen != gen) {
		zrele(zp);
		return (B_FALSE);
	}
	if (zp->z_replay_tmpfile) {
		zrele(zp);
		return (B_TRUE);
	}
	if (zfs_znode_nlink(zp) == 0) {
		zfs_replay_tmpfile_hold(zfsvfs, zp);
		return (B_TRUE);
	}
	zrele(zp);
	return (B_FALSE);
}

/*
 * An object created by a replayed TX_TMPFILE whose TX_LINK has not been
 * replayed.  Once its TX_LINK has been replayed, the object was named, and
 * if it is unlinked again (TX_REMOVE), it is an ordinary unlinked-set entry
 * that the drain must free, even though its generation still matches.
 */
typedef struct zfs_replay_adopt {
	list_node_t	za_node;
	uint64_t	za_obj;
	uint64_t	za_gen;
} zfs_replay_adopt_t;

static zfs_replay_adopt_t *
zfs_replay_tmpfile_adopt_find(list_t *l, uint64_t obj)
{
	for (zfs_replay_adopt_t *za = list_head(l); za != NULL;
	    za = list_next(l, za)) {
		if (za->za_obj == obj)
			return (za);
	}
	return (NULL);
}

static int
zfs_replay_tmpfile_adopt_cb(zilog_t *zilog, const lr_t *lr, void *arg,
    uint64_t claim_txg)
{
	list_t *l = arg;
	zfs_replay_adopt_t *za;
	uint64_t obj;

	/* Only records already replayed, and not committed by a TXG. */
	if (lr->lrc_seq > zilog->zl_header->zh_replay_seq ||
	    lr->lrc_txg < claim_txg)
		return (0);
	switch (lr->lrc_txtype & ~TX_CI) {
	case TX_TMPFILE: {
		const _lr_create_t *lrc = &((const lr_create_t *)lr)->lr_create;

		/* A record too short for its fields is malformed. */
		if (lr->lrc_reclen < sizeof (lr_create_t))
			return (SET_ERROR(EINVAL));
		obj = LR_FOID_GET_OBJ(lrc->lr_foid);
		if ((za = zfs_replay_tmpfile_adopt_find(l, obj)) == NULL) {
			za = kmem_alloc(sizeof (*za), KM_SLEEP);
			za->za_obj = obj;
			list_insert_tail(l, za);
		}
		za->za_gen = lrc->lr_gen;
		break;
	}
	case TX_LINK:
		if (lr->lrc_reclen < sizeof (lr_link_t))
			return (SET_ERROR(EINVAL));
		obj = ((const lr_link_t *)lr)->lr_link_obj;
		if ((za = zfs_replay_tmpfile_adopt_find(l, obj)) != NULL) {
			list_remove(l, za);
			kmem_free(za, sizeof (*za));
		}
		break;
	}
	return (0);
}

static int
zfs_replay_tmpfile_adopt_blk(zilog_t *zilog, const blkptr_t *bp, void *arg,
    uint64_t claim_txg)
{
	(void) zilog, (void) bp, (void) arg, (void) claim_txg;
	return (0);
}

/*
 * Called before the unlinked-set drain at mount: hold again the unnamed
 * objects of already-replayed TX_TMPFILE records.
 */
void
zfs_replay_tmpfile_adopt(zfsvfs_t *zfsvfs)
{
	zilog_t *zilog = zfsvfs->z_log;
	const zil_header_t *zh = zilog->zl_header;

	list_t l;
	zfs_replay_adopt_t *za;
	int error;

	if (BP_IS_HOLE(&zh->zh_log) || zh->zh_replay_seq == 0)
		return;
	list_create(&l, sizeof (zfs_replay_adopt_t),
	    offsetof(zfs_replay_adopt_t, za_node));
	/* A malformed record ends the scan; adopt nothing from it. */
	error = zil_parse(zilog, zfs_replay_tmpfile_adopt_blk,
	    zfs_replay_tmpfile_adopt_cb, &l, zh->zh_claim_txg, B_TRUE);
	while ((za = list_remove_head(&l)) != NULL) {
		if (error == 0) {
			(void) zfs_replay_tmpfile_adopt_obj(zfsvfs, za->za_obj,
			    za->za_gen);
		}
		kmem_free(za, sizeof (*za));
	}
	list_destroy(&l);
}

/*
 * Called when replay has finished: release unnamed objects whose TX_LINK
 * was never replayed.  They are unlinked, so this frees them.
 */
void
zfs_replay_tmpfile_fini(zfsvfs_t *zfsvfs)
{
	znode_t *zp;

	for (;;) {
		mutex_enter(&zfsvfs->z_znodes_lock);
		zp = list_head(&zfsvfs->z_replay_tmpfiles);
		mutex_exit(&zfsvfs->z_znodes_lock);
		if (zp == NULL)
			break;
		zfs_replay_tmpfile_release(zfsvfs, zp, B_TRUE);
	}
}

/*
 * Create the unnamed object of a published O_TMPFILE inode.  Its contents
 * follow in later records, and TX_LINK finally names it.
 */
static int
zfs_replay_tmpfile(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_create_t *lrc = arg2;
	_lr_create_t *lr = &lrc->lr_create;
	znode_t *dzp, *zp = NULL;
	xvattr_t xva;
	uint64_t objid, dnodesize;
	int error;

	/*
	 * TX_TMPFILE is only written while ziltmpfile is active on the
	 * dataset whose log holds it, always with its full fixed part and
	 * only for a regular file; a log that holds one without the
	 * dataset's reference, a record too short for its fields or one for
	 * another file type is malformed.  Fail the record, as for an
	 * unknown record type, rather than assert.  The fields are checked
	 * after the fixed part is swapped.
	 */
	if (byteswap)
		byteswap_uint64_array(lrc, sizeof (*lrc));

	if (lr->lr_common.lrc_reclen < sizeof (*lrc) ||
	    !S_ISREG(lr->lr_mode) ||
	    !dsl_dataset_feature_is_active(dmu_objset_ds(zfsvfs->z_os),
	    SPA_FEATURE_ZILTMPFILE))
		return (SET_ERROR(EINVAL));

	objid = LR_FOID_GET_OBJ(lr->lr_foid);
	dnodesize = LR_FOID_GET_SLOTS(lr->lr_foid) << DNODE_SHIFT;

	/*
	 * The object may already exist if replay was interrupted after this
	 * record's transaction reached disk.
	 */
	if (zfs_replay_tmpfile_adopt_obj(zfsvfs, objid, lr->lr_gen))
		return (0);

	if ((error = zfs_zget(zfsvfs, lr->lr_doid, &dzp)) != 0)
		return (error);

	xva_init(&xva);
	zfs_init_vattr(&xva.xva_vattr, ATTR_MODE | ATTR_UID | ATTR_GID,
	    lr->lr_mode, lr->lr_uid, lr->lr_gid, lr->lr_rdev, objid);
	/* See zfs_replay_create() for these uses of vattr fields. */
	ZFS_TIME_DECODE(&xva.xva_vattr.va_ctime, lr->lr_crtime);
	xva.xva_vattr.va_nblocks = lr->lr_gen;
	xva.xva_vattr.va_fsid = dnodesize;

	error = dnode_try_claim(zfsvfs->z_os, objid, dnodesize >> DNODE_SHIFT);
	if (error == 0) {
		error = zfs_replay_create_unnamed(dzp, &xva.xva_vattr,
		    lr->lr_mode, &zp);
	}
	if (error == 0)
		zfs_replay_tmpfile_hold(zfsvfs, zp);
	zrele(dzp);
	return (error);
}

static int
zfs_replay_remove(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_remove_t *lr = arg2;
	char *name = (char *)&lr->lr_data[0];	/* name follows lr_remove_t */
	znode_t *dzp;
	int error;
	int vflg = 0;

	ASSERT3U(lr->lr_common.lrc_reclen, >, sizeof (*lr));

	if (byteswap)
		byteswap_uint64_array(lr, sizeof (*lr));

	if ((error = zfs_zget(zfsvfs, lr->lr_doid, &dzp)) != 0)
		return (error);

	if (lr->lr_common.lrc_txtype & TX_CI)
		vflg |= FIGNORECASE;

	switch ((int)lr->lr_common.lrc_txtype) {
	case TX_REMOVE:
		error = zfs_remove(dzp, name, kcred, vflg);
		break;
	case TX_RMDIR:
		error = zfs_rmdir(dzp, name, NULL, kcred, vflg);
		break;
	default:
		error = SET_ERROR(ENOTSUP);
	}

	zrele(dzp);

	return (error);
}

static int
zfs_replay_link(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_link_t *lr = arg2;
	char *name = &lr->lr_data[0];	/* name follows lr_link_t */
	znode_t *dzp, *zp;
	int error;
	int vflg = 0;

	ASSERT3U(lr->lr_common.lrc_reclen, >, sizeof (*lr));

	if (byteswap)
		byteswap_uint64_array(lr, sizeof (*lr));

	if ((error = zfs_zget(zfsvfs, lr->lr_doid, &dzp)) != 0)
		return (error);

	if ((error = zfs_zget(zfsvfs, lr->lr_link_obj, &zp)) != 0) {
		zrele(dzp);
		return (error);
	}

	if (lr->lr_common.lrc_txtype & TX_CI)
		vflg |= FIGNORECASE;

	error = zfs_link(dzp, zp, name, kcred, vflg);
	/* A replayed TX_TMPFILE object is now published: drop its hold. */
	if (error == 0 && zp->z_replay_tmpfile)
		zfs_replay_tmpfile_release(zfsvfs, zp, B_FALSE);
	zrele(zp);
	zrele(dzp);

	return (error);
}

/*
 * The flag that asks zfs_rename() for an exchange.  FreeBSD has its own,
 * on the kernels that can exchange at all.
 */
#if defined(__linux__)
#define	ZFS_REPLAY_RENAME_EXCHANGE	RENAME_EXCHANGE
#elif defined(AT_RENAME_EXCHANGE)
#define	ZFS_REPLAY_RENAME_EXCHANGE	AT_RENAME_EXCHANGE
#endif

static int
do_zfs_replay_rename(zfsvfs_t *zfsvfs, _lr_rename_t *lr, char *sname,
    char *tname, uint64_t rflags, vattr_t *wo_vap)
{
	znode_t *sdzp, *tdzp;
	int error, vflg = 0;

	/* Only Linux supports RENAME_* flags other than the exchange. */
#ifdef __linux__
	VERIFY0(rflags & ~(RENAME_EXCHANGE | RENAME_WHITEOUT));

	/* wo_vap must be non-NULL iff. we're doing RENAME_WHITEOUT */
	VERIFY_EQUIV(rflags & RENAME_WHITEOUT, wo_vap != NULL);
#elif defined(ZFS_REPLAY_RENAME_EXCHANGE)
	VERIFY0(rflags & ~ZFS_REPLAY_RENAME_EXCHANGE);
#else
	VERIFY0(rflags);
#endif

	if ((error = zfs_zget(zfsvfs, lr->lr_sdoid, &sdzp)) != 0)
		return (error);

	if ((error = zfs_zget(zfsvfs, lr->lr_tdoid, &tdzp)) != 0) {
		zrele(sdzp);
		return (error);
	}

	if (lr->lr_common.lrc_txtype & TX_CI)
		vflg |= FIGNORECASE;

#ifdef __linux__
	error = zfs_rename(sdzp, sname, tdzp, tname, kcred, vflg, rflags,
	    wo_vap);
#else
	/* FreeBSD takes the AT_RENAME_* flags of its own renameat2(2). */
	error = zfs_rename(sdzp, sname, tdzp, tname, kcred, vflg, 0,
	    (uint_t)rflags, wo_vap);
#endif

	zrele(tdzp);
	zrele(sdzp);
	return (error);
}

static int
zfs_replay_rename(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_rename_t *lrr = arg2;
	_lr_rename_t *lr = &lrr->lr_rename;

	ASSERT3U(lr->lr_common.lrc_reclen, >, sizeof (*lr));

	if (byteswap)
		byteswap_uint64_array(lrr, sizeof (*lrr));

	/* sname and tname follow lr_rename_t */
	char *sname = (char *)&lrr->lr_data[0];
	char *tname = (char *)&lrr->lr_data[strlen(sname)+1];
	return (do_zfs_replay_rename(zfsvfs, lr, sname, tname, 0, NULL));
}

static int
zfs_replay_rename_exchange(void *arg1, void *arg2, boolean_t byteswap)
{
#ifdef ZFS_REPLAY_RENAME_EXCHANGE
	zfsvfs_t *zfsvfs = arg1;
	lr_rename_t *lrr = arg2;
	_lr_rename_t *lr = &lrr->lr_rename;

	ASSERT3U(lr->lr_common.lrc_reclen, >, sizeof (*lr));

	if (byteswap)
		byteswap_uint64_array(lrr, sizeof (*lrr));

	/* sname and tname follow lr_rename_t */
	char *sname = (char *)&lrr->lr_data[0];
	char *tname = (char *)&lrr->lr_data[strlen(sname)+1];
	return (do_zfs_replay_rename(zfsvfs, lr, sname, tname,
	    ZFS_REPLAY_RENAME_EXCHANGE, NULL));
#else
	return (SET_ERROR(ENOTSUP));
#endif
}

static int
zfs_replay_rename_whiteout(void *arg1, void *arg2, boolean_t byteswap)
{
#ifdef __linux__
	zfsvfs_t *zfsvfs = arg1;
	lr_rename_whiteout_t *lrrw = arg2;
	_lr_rename_t *lr = &lrrw->lr_rename;
	int error;
	/* For the whiteout file. */
	xvattr_t xva;
	uint64_t objid;
	uint64_t dnodesize;

	ASSERT3U(lr->lr_common.lrc_reclen, >, sizeof (*lr));

	if (byteswap)
		byteswap_uint64_array(lrrw, sizeof (*lrrw));

	objid = LR_FOID_GET_OBJ(lrrw->lr_wfoid);
	dnodesize = LR_FOID_GET_SLOTS(lrrw->lr_wfoid) << DNODE_SHIFT;

	xva_init(&xva);
	zfs_init_vattr(&xva.xva_vattr, ATTR_MODE | ATTR_UID | ATTR_GID,
	    lrrw->lr_wmode, lrrw->lr_wuid, lrrw->lr_wgid, lrrw->lr_wrdev,
	    objid);

	/*
	 * As with TX_CREATE, RENAME_WHITEOUT ends up in zfs_mknode(), which
	 * assigns the object's creation time, generation number, and dnode
	 * slot count. The generic zfs_rename() has no concept of these
	 * attributes, so we smuggle the values inside the vattr's otherwise
	 * unused va_ctime, va_nblocks, and va_fsid fields.
	 */
	ZFS_TIME_DECODE(&xva.xva_vattr.va_ctime, lrrw->lr_wcrtime);
	xva.xva_vattr.va_nblocks = lrrw->lr_wgen;
	xva.xva_vattr.va_fsid = dnodesize;

	error = dnode_try_claim(zfsvfs->z_os, objid, dnodesize >> DNODE_SHIFT);
	if (error)
		return (error);

	/* sname and tname follow lr_rename_whiteout_t */
	char *sname = (char *)&lrrw->lr_data[0];
	char *tname = (char *)&lrrw->lr_data[strlen(sname)+1];
	return (do_zfs_replay_rename(zfsvfs, lr, sname, tname,
	    RENAME_WHITEOUT, &xva.xva_vattr));
#else
	return (SET_ERROR(ENOTSUP));
#endif
}

static int
zfs_replay_write(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_write_t *lr = arg2;
	char *data = &lr->lr_data[0];	/* data follows lr_write_t */
	znode_t	*zp;
	int error;
	uint64_t offset, length;

	ASSERT3U(lr->lr_common.lrc_reclen, >=, sizeof (*lr));

	if (byteswap)
		byteswap_uint64_array(lr, sizeof (*lr));

	if ((error = zfs_zget(zfsvfs, lr->lr_foid, &zp)) != 0) {
		/*
		 * As we can log writes out of order, it's possible the
		 * file has been removed. In this case just drop the write
		 * and return success.
		 */
		if (error == ENOENT)
			error = 0;
		return (error);
	}

	offset = lr->lr_offset;
	length = lr->lr_length;

	zfsvfs->z_replay_eof = 0; /* 0 means don't change end of file */

	/*
	 * If no data follows the record, it's a dmu_sync() block, which
	 * holds the whole block.  We write only this record's range of it.
	 * The rest of the block can hold later writes whose own records
	 * aren't in the log, and the block can extend past the end of the
	 * file.  A hole reads as zeros (zil_read_log_data()), and an old-style
	 * hole's blkptr is all zeros, without the block size.
	 *
	 * In a log with TX_WRITE2s, from older software, write the whole
	 * block instead, as that software did, because a TX_WRITE2's data is
	 * only in the block of a TX_WRITE.  A later TX_WRITE2 may extend the
	 * eof over data in the block, so reduce the eof to this write's end,
	 * within the zfs_write() transaction, through z_replay_eof.
	 */
	if (lr->lr_common.lrc_reclen == sizeof (lr_write_t) &&
	    zil_replay_whole_blocks(zfsvfs->z_log)) {
		uint64_t eod = offset + length;
		uint64_t blocksize = BP_GET_LSIZE(&lr->lr_blkptr);

		if (length < blocksize) {
			offset -= offset % blocksize;
			length = blocksize;
		}
		if (zp->z_size < eod)
			zfsvfs->z_replay_eof = eod;
	} else if (lr->lr_common.lrc_reclen == sizeof (lr_write_t) &&
	    !BP_IS_HOLE(&lr->lr_blkptr)) {
		uint64_t blocksize = BP_GET_LSIZE(&lr->lr_blkptr);
		uint64_t blkoff = offset % blocksize;

		/*
		 * zfs_log_write() splits indirect records at block
		 * boundaries, so only a damaged record or one from old (2017
		 * or earlier) software can extend past the block.
		 */
		if (length > blocksize - blkoff) {
			zrele(zp);
			return (SET_ERROR(EINVAL));
		}
		data += blkoff;
	}
	error = zfs_write_simple(zp, data, length, offset, NULL);
	zrele(zp);
	zfsvfs->z_replay_eof = 0;	/* safety */

	return (error);
}

/*
 * TX_WRITE2 are only generated by older software, when dmu_sync() returned
 * EALREADY, meaning the block was already being, or had been, written for
 * an indirect TX_WRITE of the same block in the same txg.  Their logs are
 * replayed writing whole blocks (zil_replay_whole_blocks()), so all we have
 * to do is expand the eof if the file is grown.
 */
static int
zfs_replay_write2(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_write_t *lr = arg2;
	znode_t	*zp;
	int error;
	uint64_t end;

	ASSERT3U(lr->lr_common.lrc_reclen, >=, sizeof (*lr));

	if (byteswap)
		byteswap_uint64_array(lr, sizeof (*lr));

	if ((error = zfs_zget(zfsvfs, lr->lr_foid, &zp)) != 0)
		return (error);

top:
	end = lr->lr_offset + lr->lr_length;
	if (end > zp->z_size) {
		dmu_tx_t *tx = dmu_tx_create(zfsvfs->z_os);

		zp->z_size = end;
		dmu_tx_hold_sa(tx, zp->z_sa_hdl, B_FALSE);
		error = dmu_tx_assign(tx, DMU_TX_WAIT);
		if (error) {
			zrele(zp);
			if (error == ERESTART) {
				dmu_tx_wait(tx);
				dmu_tx_abort(tx);
				goto top;
			}
			dmu_tx_abort(tx);
			return (error);
		}
		(void) sa_update(zp->z_sa_hdl, SA_ZPL_SIZE(zfsvfs),
		    (void *)&zp->z_size, sizeof (uint64_t), tx);

		/* Ensure the replayed seq is updated */
		(void) zil_replaying(zfsvfs->z_log, tx);

		dmu_tx_commit(tx);
	}

	zrele(zp);

	return (error);
}

static int
zfs_replay_truncate(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_truncate_t *lr = arg2;
	znode_t *zp;
	flock64_t fl = {0};
	int error;

	ASSERT3U(lr->lr_common.lrc_reclen, >=, sizeof (*lr));

	if (byteswap)
		byteswap_uint64_array(lr, sizeof (*lr));

	if ((error = zfs_zget(zfsvfs, lr->lr_foid, &zp)) != 0)
		return (error);

	fl.l_type = F_WRLCK;
	fl.l_whence = SEEK_SET;
	fl.l_start = lr->lr_offset;
	fl.l_len = lr->lr_length;

	error = zfs_space(zp, F_FREESP, &fl, O_RDWR | O_LARGEFILE,
	    lr->lr_offset, kcred);

	zrele(zp);

	return (error);
}

static int
zfs_replay_setattr(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_setattr_t *lr = arg2;
	znode_t *zp;
	xvattr_t xva;
	vattr_t *vap = &xva.xva_vattr;
	int error;
	void *start;

	ASSERT3U(lr->lr_common.lrc_reclen, >=, sizeof (*lr));

	xva_init(&xva);
	if (byteswap)
		byteswap_uint64_array(lr, sizeof (*lr));

	/*
	 * The mask says whether an optional payload follows, so decode and
	 * validate it before anything uses it.  lr_mask stays as stored: a
	 * retry (with the record already swapped) decodes it again.
	 */
	uint64_t mask = lr->lr_mask;
	if (mask & ZIL_SETATTR_PORTABLE) {
		uint_t native;
		if ((error = zfs_setattr_mask_native(mask, &native)) != 0)
			return (error);
		mask = native;
	}

	if (byteswap && (mask & ATTR_XVATTR) &&
	    zfsvfs->z_version >= ZPL_VERSION_INITIAL)
		zfs_replay_swap_attrs((lr_attr_t *)&lr->lr_data[0]);

	if ((error = zfs_zget(zfsvfs, lr->lr_foid, &zp)) != 0)
		return (error);

	zfs_init_vattr(vap, mask, lr->lr_mode,
	    lr->lr_uid, lr->lr_gid, 0, lr->lr_foid);

	vap->va_size = lr->lr_size;
	ZFS_TIME_DECODE(&vap->va_atime, lr->lr_atime);
	ZFS_TIME_DECODE(&vap->va_mtime, lr->lr_mtime);
	gethrestime(&vap->va_ctime);
	vap->va_mask |= ATTR_CTIME;

	/*
	 * Fill in xvattr_t portions if necessary.
	 */

	start = (void *)&lr->lr_data[0];
	if (vap->va_mask & ATTR_XVATTR) {
		zfs_replay_xvattr((lr_attr_t *)start, &xva);
		start = &lr->lr_data[
		    ZIL_XVAT_SIZE(((lr_attr_t *)start)->lr_attr_masksize)];
	} else
		xva.xva_vattr.va_mask &= ~ATTR_XVATTR;

	zfsvfs->z_fuid_replay = zfs_replay_fuid_domain(start, &start,
	    lr->lr_uid, lr->lr_gid);

	error = zfs_setattr(zp, vap, 0, kcred);

	zfs_fuid_info_free(zfsvfs->z_fuid_replay);
	zfsvfs->z_fuid_replay = NULL;
	zrele(zp);

	return (error);
}

static int
zfs_replay_setsaxattr(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_setsaxattr_t *lr = arg2;
	znode_t *zp;
	nvlist_t *nvl;
	size_t sa_size;
	char *name;
	char *value;
	size_t size;
	int error = 0;

	ASSERT3U(lr->lr_common.lrc_reclen, >=, sizeof (*lr));
	ASSERT3U(lr->lr_common.lrc_reclen, >, sizeof (*lr) + lr->lr_size);

	ASSERT(spa_feature_is_active(zfsvfs->z_os->os_spa,
	    SPA_FEATURE_ZILSAXATTR));
	if (byteswap)
		byteswap_uint64_array(lr, sizeof (*lr));

	if ((error = zfs_zget(zfsvfs, lr->lr_foid, &zp)) != 0)
		return (error);

	rw_enter(&zp->z_xattr_lock, RW_WRITER);
	mutex_enter(&zp->z_lock);
	if (zp->z_xattr_cached == NULL)
		error = zfs_sa_get_xattr(zp);
	mutex_exit(&zp->z_lock);

	if (error)
		goto out;

	ASSERT(zp->z_xattr_cached);
	nvl = zp->z_xattr_cached;

	/* Get xattr name, value and size from log record */
	size = lr->lr_size;
	name = (char *)&lr->lr_data[0];
	if (size == 0 && lr->lr_common.lrc_reclen <
	    LR_SETSAXATTR_EMPTY_RECLEN(strlen(name) + 1)) {
		value = NULL;
		error = nvlist_remove(nvl, name, DATA_TYPE_BYTE_ARRAY);
		/*
		 * The system attributes may not hold the name.  Older
		 * versions logged this record when removing an xattr kept
		 * in the xattr directory and when setting an empty value,
		 * and a name set while zfs_zil_saxattr was off is not in
		 * the log either.  There is nothing to remove then, and
		 * failing here would discard the rest of the log.
		 */
		if (error == ENOENT) {
			error = 0;
			goto out;
		}
	} else {
		/* An lr_size of zero here is an empty value. */
		value = &lr->lr_data[strlen(name) + 1];
		/* Limited to 32k to keep nvpair memory allocations small */
		if (size > DXATTR_MAX_ENTRY_SIZE) {
			error = SET_ERROR(EFBIG);
			goto out;
		}

		/* Prevent the DXATTR SA from consuming the entire SA region */
		error = nvlist_size(nvl, &sa_size, NV_ENCODE_XDR);
		if (error)
			goto out;

		if (sa_size > DXATTR_MAX_SA_SIZE) {
			error = SET_ERROR(EFBIG);
			goto out;
		}

		error = nvlist_add_byte_array(nvl, name, (uchar_t *)value,
		    size);
	}

	/*
	 * Update the SA for additions, modifications, and removals. On
	 * error drop the inconsistent cached version of the nvlist, it
	 * will be reconstructed from the ARC when next accessed.
	 */
	if (error == 0)
		error = zfs_sa_set_xattr(zp, name, value, size);

	if (error) {
		nvlist_free(nvl);
		zp->z_xattr_cached = NULL;
	}

out:
	rw_exit(&zp->z_xattr_lock);
	zrele(zp);
	return (error);
}

static int
zfs_replay_acl_v0(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_acl_v0_t *lr = arg2;
	ace_t *ace = (ace_t *)&lr->lr_data[0];
	vsecattr_t vsa = {0};
	znode_t *zp;
	int error;

	ASSERT3U(lr->lr_common.lrc_reclen, >=, sizeof (*lr));
	ASSERT3U(lr->lr_common.lrc_reclen, >=, sizeof (*lr) +
	    sizeof (ace_t) * lr->lr_aclcnt);

	if (byteswap) {
		byteswap_uint64_array(lr, sizeof (*lr));
		zfs_oldace_byteswap(ace, lr->lr_aclcnt);
	}

	if ((error = zfs_zget(zfsvfs, lr->lr_foid, &zp)) != 0)
		return (error);

	vsa.vsa_mask = VSA_ACE | VSA_ACECNT;
	vsa.vsa_aclcnt = lr->lr_aclcnt;
	vsa.vsa_aclentsz = sizeof (ace_t) * vsa.vsa_aclcnt;
	vsa.vsa_aclflags = 0;
	vsa.vsa_aclentp = ace;

	error = zfs_setsecattr(zp, &vsa, 0, kcred);

	zrele(zp);

	return (error);
}

/*
 * Replaying ACLs is complicated by FUID support.
 * The log record may contain some optional data
 * to be used for replaying FUID's.  These pieces
 * are the actual FUIDs that were created initially.
 * The FUID table index may no longer be valid and
 * during zfs_create() a new index may be assigned.
 * Because of this the log will contain the original
 * domain+rid in order to create a new FUID.
 *
 * The individual ACEs may contain an ephemeral uid/gid which is no
 * longer valid and will need to be replaced with an actual FUID.
 *
 */
static int
zfs_replay_acl(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_acl_t *lr = arg2;
	ace_t *ace = (ace_t *)&lr->lr_data[0];
	vsecattr_t vsa = {0};
	znode_t *zp;
	int error;

	ASSERT3U(lr->lr_common.lrc_reclen, >=, sizeof (*lr));
	ASSERT3U(lr->lr_common.lrc_reclen, >=, sizeof (*lr) + lr->lr_acl_bytes);

	if (byteswap) {
		byteswap_uint64_array(lr, sizeof (*lr));
		zfs_ace_byteswap(ace, lr->lr_acl_bytes, B_FALSE);
		if (lr->lr_fuidcnt) {
			byteswap_uint64_array(&lr->lr_data[
			    ZIL_ACE_LENGTH(lr->lr_acl_bytes)],
			    lr->lr_fuidcnt * sizeof (uint64_t));
		}
	}

	if ((error = zfs_zget(zfsvfs, lr->lr_foid, &zp)) != 0)
		return (error);

	vsa.vsa_mask = VSA_ACE | VSA_ACECNT | VSA_ACE_ACLFLAGS;
	vsa.vsa_aclcnt = lr->lr_aclcnt;
	vsa.vsa_aclentp = ace;
	vsa.vsa_aclentsz = lr->lr_acl_bytes;
	vsa.vsa_aclflags = lr->lr_acl_flags;

	if (lr->lr_fuidcnt) {
		void *fuidstart = &lr->lr_data[
		    ZIL_ACE_LENGTH(lr->lr_acl_bytes)];

		zfsvfs->z_fuid_replay =
		    zfs_replay_fuids(fuidstart, &fuidstart,
		    lr->lr_fuidcnt, lr->lr_domcnt, 0, 0);
	}

	error = zfs_setsecattr(zp, &vsa, 0, kcred);

	if (zfsvfs->z_fuid_replay)
		zfs_fuid_info_free(zfsvfs->z_fuid_replay);

	zfsvfs->z_fuid_replay = NULL;
	zrele(zp);

	return (error);
}

static int
zfs_replay_clone_range(void *arg1, void *arg2, boolean_t byteswap)
{
	zfsvfs_t *zfsvfs = arg1;
	lr_clone_range_t *lr = arg2;
	znode_t *zp;
	int error;

	if (byteswap)
		byteswap_uint64_array(lr, sizeof (*lr));

	/*
	 * The block pointers follow the fixed part; the record must hold
	 * them before they are swapped or used.
	 */
	if (lr->lr_common.lrc_reclen < sizeof (*lr) ||
	    lr->lr_nbps > (lr->lr_common.lrc_reclen - sizeof (*lr)) /
	    sizeof (lr->lr_bps[0]))
		return (SET_ERROR(EINVAL));

	if (byteswap) {
		byteswap_uint64_array(&lr->lr_bps[0],
		    sizeof (lr->lr_bps[0]) * lr->lr_nbps);
	}

	if ((error = zfs_zget(zfsvfs, lr->lr_foid, &zp)) != 0) {
		/*
		 * Clones can be logged out of order, so don't be surprised if
		 * the file is gone - just return success.
		 */
		if (error == ENOENT)
			error = 0;
		return (error);
	}

	error = zfs_clone_range_replay(zp, lr->lr_offset, lr->lr_length,
	    lr->lr_blksz, lr->lr_bps, lr->lr_nbps);

	zrele(zp);
	return (error);
}

/*
 * Callback vectors for replaying records
 */
zil_replay_func_t *const zfs_replay_vector[TX_MAX_TYPE] = {
	zfs_replay_error,	/* no such type */
	zfs_replay_create,	/* TX_CREATE */
	zfs_replay_create,	/* TX_MKDIR */
	zfs_replay_create,	/* TX_MKXATTR */
	zfs_replay_create,	/* TX_SYMLINK */
	zfs_replay_remove,	/* TX_REMOVE */
	zfs_replay_remove,	/* TX_RMDIR */
	zfs_replay_link,	/* TX_LINK */
	zfs_replay_rename,	/* TX_RENAME */
	zfs_replay_write,	/* TX_WRITE */
	zfs_replay_truncate,	/* TX_TRUNCATE */
	zfs_replay_setattr,	/* TX_SETATTR */
	zfs_replay_acl_v0,	/* TX_ACL_V0 */
	zfs_replay_acl,		/* TX_ACL */
	zfs_replay_create_acl,	/* TX_CREATE_ACL */
	zfs_replay_create,	/* TX_CREATE_ATTR */
	zfs_replay_create_acl,	/* TX_CREATE_ACL_ATTR */
	zfs_replay_create_acl,	/* TX_MKDIR_ACL */
	zfs_replay_create,	/* TX_MKDIR_ATTR */
	zfs_replay_create_acl,	/* TX_MKDIR_ACL_ATTR */
	zfs_replay_write2,	/* TX_WRITE2 */
	zfs_replay_setsaxattr,	/* TX_SETSAXATTR */
	zfs_replay_rename_exchange,	/* TX_RENAME_EXCHANGE */
	zfs_replay_rename_whiteout,	/* TX_RENAME_WHITEOUT */
	zfs_replay_clone_range,	/* TX_CLONE_RANGE */
	zfs_replay_tmpfile,	/* TX_TMPFILE */
};
