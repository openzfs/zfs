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
 * Copyright (c) 2015, 2018 by Delphix. All rights reserved.
 * Copyright (c) 2022 by Pawel Jakub Dawidek
 * Copyright 2026 Oxide Computer Company
 */


#include <sys/types.h>
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/cmn_err.h>
#include <sys/kmem.h>
#include <sys/thread.h>
#include <sys/file.h>
#include <sys/vfs.h>
#include <sys/zfs_znode.h>
#include <sys/zfs_dir.h>
#include <sys/zil.h>
#include <sys/zil_impl.h>
#include <sys/byteorder.h>
#include <sys/policy.h>
#include <sys/stat.h>
#include <sys/acl.h>
#include <sys/dmu.h>
#include <sys/dbuf.h>
#include <sys/spa.h>
#include <sys/zfeature.h>
#include <sys/zfs_fuid.h>
#include <sys/dsl_dataset.h>
#include <sys/zfs_vnops.h>

/*
 * These zfs_log_* functions must be called within a dmu tx, in one
 * of 2 contexts depending on zilog->z_replay:
 *
 * Non replay mode
 * ---------------
 * We need to record the transaction so that if it is committed to
 * the Intent Log then it can be replayed.  An intent log transaction
 * structure (itx_t) is allocated and all the information necessary to
 * possibly replay the transaction is saved in it. The itx is then assigned
 * a sequence number and inserted in the in-memory list anchored in the zilog.
 *
 * Replay mode
 * -----------
 * We need to mark the intent log record as replayed in the log header.
 * This is done in the same transaction as the replay so that they
 * commit atomically.
 */

int
zfs_log_create_txtype(zil_create_t type, vsecattr_t *vsecp, vattr_t *vap)
{
	int isxvattr = (vap->va_mask & ATTR_XVATTR);
	switch (type) {
	case Z_FILE:
		if (vsecp == NULL && !isxvattr)
			return (TX_CREATE);
		if (vsecp && isxvattr)
			return (TX_CREATE_ACL_ATTR);
		if (vsecp)
			return (TX_CREATE_ACL);
		else
			return (TX_CREATE_ATTR);
	case Z_DIR:
		if (vsecp == NULL && !isxvattr)
			return (TX_MKDIR);
		if (vsecp && isxvattr)
			return (TX_MKDIR_ACL_ATTR);
		if (vsecp)
			return (TX_MKDIR_ACL);
		else
			return (TX_MKDIR_ATTR);
	case Z_XATTRDIR:
		return (TX_MKXATTR);
	}
	ASSERT(0);
	return (TX_MAX_TYPE);
}

/*
 * build up the log data necessary for logging xvattr_t
 * First lr_attr_t is initialized.  following the lr_attr_t
 * is the mapsize and attribute bitmap copied from the xvattr_t.
 * Following the bitmap and bitmapsize two 64 bit words are reserved
 * for the create time which may be set.  Following the create time
 * records a single 64 bit integer which has the bits to set on
 * replay for the xvattr.
 */
static void
zfs_log_xvattr(lr_attr_t *lrattr, xvattr_t *xvap)
{
	xoptattr_t *xoap;

	xoap = xva_getxoptattr(xvap);
	ASSERT(xoap);

	lrattr->lr_attr_masksize = xvap->xva_mapsize;
	uint32_t *bitmap = &lrattr->lr_attr_bitmap;
	for (int i = 0; i != xvap->xva_mapsize; i++, bitmap++)
		*bitmap = xvap->xva_reqattrmap[i];

	lr_attr_end_t *end = (lr_attr_end_t *)bitmap;
	end->lr_attr_attrs = 0;
	end->lr_attr_crtime[0] = 0;
	end->lr_attr_crtime[1] = 0;
	memset(end->lr_attr_scanstamp, 0, AV_SCANSTAMP_SZ);

	if (XVA_ISSET_REQ(xvap, XAT_READONLY))
		end->lr_attr_attrs |= (xoap->xoa_readonly == 0) ? 0 :
		    XAT0_READONLY;
	if (XVA_ISSET_REQ(xvap, XAT_HIDDEN))
		end->lr_attr_attrs |= (xoap->xoa_hidden == 0) ? 0 :
		    XAT0_HIDDEN;
	if (XVA_ISSET_REQ(xvap, XAT_SYSTEM))
		end->lr_attr_attrs |= (xoap->xoa_system == 0) ? 0 :
		    XAT0_SYSTEM;
	if (XVA_ISSET_REQ(xvap, XAT_ARCHIVE))
		end->lr_attr_attrs |= (xoap->xoa_archive == 0) ? 0 :
		    XAT0_ARCHIVE;
	if (XVA_ISSET_REQ(xvap, XAT_IMMUTABLE))
		end->lr_attr_attrs |= (xoap->xoa_immutable == 0) ? 0 :
		    XAT0_IMMUTABLE;
	if (XVA_ISSET_REQ(xvap, XAT_NOUNLINK))
		end->lr_attr_attrs |= (xoap->xoa_nounlink == 0) ? 0 :
		    XAT0_NOUNLINK;
	if (XVA_ISSET_REQ(xvap, XAT_APPENDONLY))
		end->lr_attr_attrs |= (xoap->xoa_appendonly == 0) ? 0 :
		    XAT0_APPENDONLY;
	if (XVA_ISSET_REQ(xvap, XAT_OPAQUE))
		end->lr_attr_attrs |= (xoap->xoa_opaque == 0) ? 0 :
		    XAT0_APPENDONLY;
	if (XVA_ISSET_REQ(xvap, XAT_NODUMP))
		end->lr_attr_attrs |= (xoap->xoa_nodump == 0) ? 0 :
		    XAT0_NODUMP;
	if (XVA_ISSET_REQ(xvap, XAT_AV_QUARANTINED))
		end->lr_attr_attrs |= (xoap->xoa_av_quarantined == 0) ? 0 :
		    XAT0_AV_QUARANTINED;
	if (XVA_ISSET_REQ(xvap, XAT_AV_MODIFIED))
		end->lr_attr_attrs |= (xoap->xoa_av_modified == 0) ? 0 :
		    XAT0_AV_MODIFIED;
	if (XVA_ISSET_REQ(xvap, XAT_CREATETIME))
		ZFS_TIME_ENCODE(&xoap->xoa_createtime, end->lr_attr_crtime);
	if (XVA_ISSET_REQ(xvap, XAT_AV_SCANSTAMP)) {
		ASSERT(!XVA_ISSET_REQ(xvap, XAT_PROJID));

		memcpy(end->lr_attr_scanstamp, xoap->xoa_av_scanstamp,
		    AV_SCANSTAMP_SZ);
	} else if (XVA_ISSET_REQ(xvap, XAT_PROJID)) {
		/*
		 * XAT_PROJID and XAT_AV_SCANSTAMP will never be valid
		 * at the same time, so we can share the same space.
		 */
		memcpy(end->lr_attr_scanstamp, &xoap->xoa_projid,
		    sizeof (uint64_t));
	}
	if (XVA_ISSET_REQ(xvap, XAT_REPARSE))
		end->lr_attr_attrs |= (xoap->xoa_reparse == 0) ? 0 :
		    XAT0_REPARSE;
	if (XVA_ISSET_REQ(xvap, XAT_OFFLINE))
		end->lr_attr_attrs |= (xoap->xoa_offline == 0) ? 0 :
		    XAT0_OFFLINE;
	if (XVA_ISSET_REQ(xvap, XAT_SPARSE))
		end->lr_attr_attrs |= (xoap->xoa_sparse == 0) ? 0 :
		    XAT0_SPARSE;
	if (XVA_ISSET_REQ(xvap, XAT_PROJINHERIT))
		end->lr_attr_attrs |= (xoap->xoa_projinherit == 0) ? 0 :
		    XAT0_PROJINHERIT;
}

static void *
zfs_log_fuid_ids(zfs_fuid_info_t *fuidp, void *start)
{
	zfs_fuid_t *zfuid;
	uint64_t *fuidloc = start;

	/* First copy in the ACE FUIDs */
	for (zfuid = list_head(&fuidp->z_fuids); zfuid;
	    zfuid = list_next(&fuidp->z_fuids, zfuid)) {
		*fuidloc++ = zfuid->z_logfuid;
	}
	return (fuidloc);
}


static void *
zfs_log_fuid_domains(zfs_fuid_info_t *fuidp, void *start)
{
	zfs_fuid_domain_t *zdomain;

	/* now copy in the domain info, if any */
	if (fuidp->z_domain_str_sz != 0) {
		for (zdomain = list_head(&fuidp->z_domains); zdomain;
		    zdomain = list_next(&fuidp->z_domains, zdomain)) {
			memcpy(start, zdomain->z_domain,
			    strlen(zdomain->z_domain) + 1);
			start = (caddr_t)start +
			    strlen(zdomain->z_domain) + 1;
		}
	}
	return (start);
}

/*
 * If zp is an xattr node, check whether the xattr owner is unlinked.
 * We don't want to log anything if the owner is unlinked.
 */
static int
zfs_xattr_owner_unlinked(znode_t *zp)
{
	int unlinked = 0;
	znode_t *dzp;
	znode_t *tzp = zp;

	/*
	 * zp is borrowed and must not be released here.  Only release
	 * references acquired by zfs_zget(), and release them asynchronously
	 * because zfs_log_* functions are called with an assigned transaction.
	 *
	 * If zp is an XATTR node, keep walking up via z_xattr_parent until we
	 * get the owner.
	 */
	while (tzp->z_pflags & ZFS_XATTR) {
		ASSERT3U(tzp->z_xattr_parent, !=, 0);
		if (zfs_zget(ZTOZSB(tzp), tzp->z_xattr_parent, &dzp) != 0) {
			unlinked = 1;
			break;
		}

		if (tzp != zp)
			zfs_zrele_async(tzp);
		tzp = dzp;
		unlinked = tzp->z_unlinked;
	}
	if (tzp != zp)
		zfs_zrele_async(tzp);
	return (unlinked);
}

/*
 * Handles TX_CREATE, TX_CREATE_ATTR, TX_MKDIR, TX_MKDIR_ATTR and
 * TK_MKXATTR transactions.
 *
 * TX_CREATE and TX_MKDIR are standard creates, but they may have FUID
 * domain information appended prior to the name.  In this case the
 * uid/gid in the log record will be a log centric FUID.
 *
 * TX_CREATE_ACL_ATTR and TX_MKDIR_ACL_ATTR handle special creates that
 * may contain attributes, ACL and optional fuid information.
 *
 * TX_CREATE_ACL and TX_MKDIR_ACL handle special creates that specify
 * and ACL and normal users/groups in the ACEs.
 *
 * There may be an optional xvattr attribute information similar
 * to zfs_log_setattr.
 *
 * Also, after the file name "domain" strings may be appended.
 */
void
zfs_log_create(zilog_t *zilog, dmu_tx_t *tx, uint64_t txtype,
    znode_t *dzp, znode_t *zp, const char *name, vsecattr_t *vsecp,
    zfs_fuid_info_t *fuidp, vattr_t *vap)
{
	itx_t *itx;
	_lr_create_t *lr;
	lr_acl_create_t *lracl = NULL;
	uint8_t *lrdata;
	size_t aclsize = 0;
	size_t xvatsize = 0;
	size_t txsize;
	xvattr_t *xvap = (xvattr_t *)vap;
	size_t namesize = strlen(name) + 1;
	size_t fuidsz = 0;

	if (zil_replaying(zilog, tx) || zfs_xattr_owner_unlinked(dzp))
		return;

	/*
	 * If we have FUIDs present then add in space for
	 * domains and ACE fuid's if any.
	 */
	if (fuidp) {
		fuidsz += fuidp->z_domain_str_sz;
		fuidsz += fuidp->z_fuid_cnt * sizeof (uint64_t);
	}

	if (vap->va_mask & ATTR_XVATTR)
		xvatsize = ZIL_XVAT_SIZE(xvap->xva_mapsize);

	if ((int)txtype == TX_CREATE_ATTR || (int)txtype == TX_MKDIR_ATTR ||
	    (int)txtype == TX_CREATE || (int)txtype == TX_MKDIR ||
	    (int)txtype == TX_MKXATTR || (int)txtype == TX_TMPFILE) {
		txsize = sizeof (lr_create_t) + namesize + fuidsz + xvatsize;
		itx = zil_itx_create(txtype, txsize);
		lr_create_t *lrc = (lr_create_t *)&itx->itx_lr;
		lrdata = &lrc->lr_data[0];
	} else {
		txsize =
		    sizeof (lr_acl_create_t) + namesize + fuidsz +
		    ZIL_ACE_LENGTH(aclsize) + xvatsize;
		itx = zil_itx_create(txtype, txsize);
		lracl = (lr_acl_create_t *)&itx->itx_lr;
		lrdata = &lracl->lr_data[0];
	}


	lr = (_lr_create_t *)&itx->itx_lr;
	lr->lr_doid = dzp->z_id;
	lr->lr_foid = zp->z_id;
	/* Store dnode slot count in 8 bits above object id. */
	LR_FOID_SET_SLOTS(lr->lr_foid, zp->z_dnodesize >> DNODE_SHIFT);
	lr->lr_mode = zp->z_mode;
	if (!IS_EPHEMERAL(KUID_TO_SUID(ZTOUID(zp)))) {
		lr->lr_uid = (uint64_t)KUID_TO_SUID(ZTOUID(zp));
	} else {
		lr->lr_uid = fuidp->z_fuid_owner;
	}
	if (!IS_EPHEMERAL(KGID_TO_SGID(ZTOGID(zp)))) {
		lr->lr_gid = (uint64_t)KGID_TO_SGID(ZTOGID(zp));
	} else {
		lr->lr_gid = fuidp->z_fuid_group;
	}
	(void) sa_lookup(zp->z_sa_hdl, SA_ZPL_GEN(ZTOZSB(zp)), &lr->lr_gen,
	    sizeof (uint64_t));
	(void) sa_lookup(zp->z_sa_hdl, SA_ZPL_CRTIME(ZTOZSB(zp)),
	    lr->lr_crtime, sizeof (uint64_t) * 2);

	if (sa_lookup(zp->z_sa_hdl, SA_ZPL_RDEV(ZTOZSB(zp)), &lr->lr_rdev,
	    sizeof (lr->lr_rdev)) != 0)
		lr->lr_rdev = 0;

	/*
	 * Fill in xvattr info if any
	 */
	if (vap->va_mask & ATTR_XVATTR) {
		zfs_log_xvattr((lr_attr_t *)lrdata, xvap);
		lrdata = &lrdata[xvatsize];
	}

	/* Now fill in any ACL info */

	if (vsecp) {
		ASSERT3P(lracl, !=, NULL);
		lracl->lr_aclcnt = vsecp->vsa_aclcnt;
		lracl->lr_acl_bytes = aclsize;
		lracl->lr_domcnt = fuidp ? fuidp->z_domain_cnt : 0;
		lracl->lr_fuidcnt  = fuidp ? fuidp->z_fuid_cnt : 0;
		if (vsecp->vsa_aclflags & VSA_ACE_ACLFLAGS)
			lracl->lr_acl_flags = (uint64_t)vsecp->vsa_aclflags;
		else
			lracl->lr_acl_flags = 0;

		memcpy(lrdata, vsecp->vsa_aclentp, aclsize);
		lrdata = &lrdata[ZIL_ACE_LENGTH(aclsize)];
	}

	/* drop in FUID info */
	if (fuidp) {
		lrdata = zfs_log_fuid_ids(fuidp, lrdata);
		lrdata = zfs_log_fuid_domains(fuidp, lrdata);
	}
	/*
	 * Now place file name in log record
	 */
	memcpy(lrdata, name, namesize);

	zil_itx_assign(zilog, itx, tx);
}

/*
 * Handles both TX_REMOVE and TX_RMDIR transactions.
 */
void
zfs_log_remove(zilog_t *zilog, dmu_tx_t *tx, uint64_t txtype,
    znode_t *dzp, const char *name, uint64_t foid, boolean_t unlinked)
{
	itx_t *itx;
	lr_remove_t *lr;
	size_t namesize = strlen(name) + 1;

	if (zil_replaying(zilog, tx) || zfs_xattr_owner_unlinked(dzp))
		return;

	itx = zil_itx_create(txtype, sizeof (*lr) + namesize);
	lr = (lr_remove_t *)&itx->itx_lr;
	lr->lr_doid = dzp->z_id;
	memcpy(&lr->lr_data[0], name, namesize);

	itx->itx_oid = foid;

	/*
	 * Object ids can be re-instantiated in the next txg so
	 * remove any async transactions to avoid future leaks.
	 * This can happen if a fsync occurs on the re-instantiated
	 * object for a WR_INDIRECT or WR_NEED_COPY write, which gets
	 * the new file data and flushes a write record for the old object.
	 */
	if (unlinked) {
		ASSERT((txtype & ~TX_CI) == TX_REMOVE);
		zil_remove_async(zilog, foid);
	}
	zil_itx_assign(zilog, itx, tx);
}

/*
 * Handles TX_LINK transactions.
 */
void
zfs_log_link(zilog_t *zilog, dmu_tx_t *tx, uint64_t txtype,
    znode_t *dzp, znode_t *zp, const char *name)
{
	itx_t *itx;
	lr_link_t *lr;
	size_t namesize = strlen(name) + 1;

	if (zil_replaying(zilog, tx))
		return;

	itx = zil_itx_create(txtype, sizeof (*lr) + namesize);
	lr = (lr_link_t *)&itx->itx_lr;
	lr->lr_doid = dzp->z_id;
	lr->lr_link_obj = zp->z_id;
	memcpy(&lr->lr_data[0], name, namesize);

	zil_itx_assign(zilog, itx, tx);
}

/*
 * Handles TX_SYMLINK transactions.
 */
void
zfs_log_symlink(zilog_t *zilog, dmu_tx_t *tx, uint64_t txtype,
    znode_t *dzp, znode_t *zp, const char *name, const char *link)
{
	itx_t *itx;
	_lr_create_t *lr;
	lr_create_t *lrc;
	size_t namesize = strlen(name) + 1;
	size_t linksize = strlen(link) + 1;

	if (zil_replaying(zilog, tx))
		return;

	itx = zil_itx_create(txtype, sizeof (*lrc) + namesize + linksize);
	lrc = (lr_create_t *)&itx->itx_lr;
	lr = &lrc->lr_create;
	lr->lr_doid = dzp->z_id;
	lr->lr_foid = zp->z_id;
	lr->lr_uid = KUID_TO_SUID(ZTOUID(zp));
	lr->lr_gid = KGID_TO_SGID(ZTOGID(zp));
	lr->lr_mode = zp->z_mode;
	(void) sa_lookup(zp->z_sa_hdl, SA_ZPL_GEN(ZTOZSB(zp)), &lr->lr_gen,
	    sizeof (uint64_t));
	(void) sa_lookup(zp->z_sa_hdl, SA_ZPL_CRTIME(ZTOZSB(zp)),
	    lr->lr_crtime, sizeof (uint64_t) * 2);
	memcpy(&lrc->lr_data[0], name, namesize);
	memcpy(&lrc->lr_data[namesize], link, linksize);

	zil_itx_assign(zilog, itx, tx);
}

static void
do_zfs_log_rename(zilog_t *zilog, dmu_tx_t *tx, uint64_t txtype, znode_t *sdzp,
    const char *sname, znode_t *tdzp, const char *dname, znode_t *szp)
{
	itx_t *itx;
	_lr_rename_t *lr;
	lr_rename_t *lrr;
	size_t snamesize = strlen(sname) + 1;
	size_t dnamesize = strlen(dname) + 1;

	if (zil_replaying(zilog, tx))
		return;

	itx = zil_itx_create(txtype, sizeof (*lr) + snamesize + dnamesize);
	lrr = (lr_rename_t *)&itx->itx_lr;
	lr = &lrr->lr_rename;
	lr->lr_sdoid = sdzp->z_id;
	lr->lr_tdoid = tdzp->z_id;
	memcpy(&lrr->lr_data[0], sname, snamesize);
	memcpy(&lrr->lr_data[snamesize], dname, dnamesize);
	itx->itx_oid = szp->z_id;

	zil_itx_assign(zilog, itx, tx);
}

/*
 * Handles TX_RENAME transactions.
 */
void
zfs_log_rename(zilog_t *zilog, dmu_tx_t *tx, uint64_t txtype, znode_t *sdzp,
    const char *sname, znode_t *tdzp, const char *dname, znode_t *szp)
{
	txtype |= TX_RENAME;
	do_zfs_log_rename(zilog, tx, txtype, sdzp, sname, tdzp, dname, szp);
}

/*
 * Handles TX_RENAME_EXCHANGE transactions.
 */
void
zfs_log_rename_exchange(zilog_t *zilog, dmu_tx_t *tx, uint64_t txtype,
    znode_t *sdzp, const char *sname, znode_t *tdzp, const char *dname,
    znode_t *szp)
{
	txtype |= TX_RENAME_EXCHANGE;
	do_zfs_log_rename(zilog, tx, txtype, sdzp, sname, tdzp, dname, szp);
}

/*
 * Handles TX_RENAME_WHITEOUT transactions.
 *
 * Unfortunately we cannot reuse do_zfs_log_rename because we we need to call
 * zfs_mknode() on replay which requires stashing bits as with TX_CREATE.
 */
void
zfs_log_rename_whiteout(zilog_t *zilog, dmu_tx_t *tx, uint64_t txtype,
    znode_t *sdzp, const char *sname, znode_t *tdzp, const char *dname,
    znode_t *szp, znode_t *wzp)
{
	itx_t *itx;
	lr_rename_whiteout_t *lr;
	size_t snamesize = strlen(sname) + 1;
	size_t dnamesize = strlen(dname) + 1;

	if (zil_replaying(zilog, tx))
		return;

	txtype |= TX_RENAME_WHITEOUT;
	itx = zil_itx_create(txtype, sizeof (*lr) + snamesize + dnamesize);
	lr = (lr_rename_whiteout_t *)&itx->itx_lr;
	lr->lr_rename.lr_sdoid = sdzp->z_id;
	lr->lr_rename.lr_tdoid = tdzp->z_id;

	/*
	 * RENAME_WHITEOUT will create an entry at the source znode, so we need
	 * to store the same data that the equivalent call to zfs_log_create()
	 * would.
	 */
	lr->lr_wfoid = wzp->z_id;
	LR_FOID_SET_SLOTS(lr->lr_wfoid, wzp->z_dnodesize >> DNODE_SHIFT);
	(void) sa_lookup(wzp->z_sa_hdl, SA_ZPL_GEN(ZTOZSB(wzp)), &lr->lr_wgen,
	    sizeof (uint64_t));
	(void) sa_lookup(wzp->z_sa_hdl, SA_ZPL_CRTIME(ZTOZSB(wzp)),
	    lr->lr_wcrtime, sizeof (uint64_t) * 2);
	lr->lr_wmode = wzp->z_mode;
	lr->lr_wuid = (uint64_t)KUID_TO_SUID(ZTOUID(wzp));
	lr->lr_wgid = (uint64_t)KGID_TO_SGID(ZTOGID(wzp));

	/*
	 * This rdev will always be makdevice(0, 0) but because the ZIL log and
	 * replay code needs to be platform independent (and there is no
	 * platform independent makdev()) we need to copy the one created
	 * during the rename operation.
	 */
	(void) sa_lookup(wzp->z_sa_hdl, SA_ZPL_RDEV(ZTOZSB(wzp)), &lr->lr_wrdev,
	    sizeof (lr->lr_wrdev));

	memcpy(&lr->lr_data[0], sname, snamesize);
	memcpy(&lr->lr_data[snamesize], dname, dnamesize);
	itx->itx_oid = szp->z_id;

	zil_itx_assign(zilog, itx, tx);
}

/*
 * zfs_log_write() handles TX_WRITE transactions. The specified callback is
 * called as soon as the write is on stable storage (be it via a DMU sync or a
 * ZIL commit).  With copied, the records hold the data from here on
 * (WR_COPIED, see UIO_LOG_COPIED), in as many records as it takes.  If the
 * data cannot be read back for one of them, that record takes it when a
 * commit writes it, like any other, and B_TRUE is returned: the caller has
 * to commit before the file can be written again.
 */
/*
 * Log a write.  The records are synchronous if "sync" is set or the file is
 * open for synchronous writes; otherwise they are only committed by an
 * fsync of the file (or a commit of the whole log).
 */
static boolean_t
zfs_log_write_impl(zilog_t *zilog, dmu_tx_t *tx, int txtype,
    znode_t *zp, offset_t off, ssize_t resid, boolean_t commit,
    boolean_t o_direct, boolean_t copied, zil_callback_t callback,
    void *callback_data, boolean_t sync)
{
	dmu_buf_impl_t *db = (dmu_buf_impl_t *)sa_get_db(zp->z_sa_hdl);
	uint32_t blocksize = zp->z_blksz;
	itx_wr_state_t write_state;
	uint64_t gen = 0, log_size = 0;
	boolean_t late = B_FALSE;

	if (zil_replaying(zilog, tx) || zp->z_unlinked ||
	    zfs_xattr_owner_unlinked(zp)) {
		if (callback != NULL)
			callback(callback_data, 0);
		return (B_FALSE);
	}

	if (copied) {
		write_state = WR_COPIED;
	} else {
		write_state = zil_write_state(zilog, resid, blocksize,
		    o_direct, commit);
	}

	(void) sa_lookup(zp->z_sa_hdl, SA_ZPL_GEN(ZTOZSB(zp)), &gen,
	    sizeof (gen));

	while (resid) {
		itx_t *itx;
		lr_write_t *lr;
		itx_wr_state_t wr_state = write_state;
		ssize_t len = resid;

		/*
		 * A WR_COPIED record must fit entirely in one log block.
		 * Large writes can use WR_NEED_COPY, which the ZIL will
		 * split into multiple records across several log blocks
		 * if necessary.  A write that the caller needs copied is
		 * split here instead, as the ZIL would split it: on a
		 * multiple of the record alignment.
		 */
		if (wr_state == WR_COPIED &&
		    resid > zil_max_copied_data(zilog)) {
			if (copied) {
				len = MIN(resid, MAX(P2ALIGN_TYPED(
				    zil_max_copied_data(zilog),
				    sizeof (uint64_t), uint64_t),
				    sizeof (uint64_t)));
			} else {
				wr_state = WR_NEED_COPY;
			}
		} else if (wr_state == WR_INDIRECT) {
			len = MIN(blocksize - P2PHASE(off, blocksize), resid);
		}

		itx = zil_itx_create(txtype, sizeof (*lr) +
		    (wr_state == WR_COPIED ? len : 0));
		lr = (lr_write_t *)&itx->itx_lr;

		/*
		 * For WR_COPIED records, copy the data into the lr_write_t.
		 */
		if (wr_state == WR_COPIED) {
			int err;
			DB_DNODE_ENTER(db);
			err = dmu_read_by_dnode(DB_DNODE(db), off, len,
			    &lr->lr_data[0], DMU_READ_NO_PREFETCH |
			    DMU_KEEP_CACHING);
			DB_DNODE_EXIT(db);
			if (err != 0) {
				zil_itx_destroy(itx, 0);
				itx = zil_itx_create(txtype, sizeof (*lr));
				lr = (lr_write_t *)&itx->itx_lr;
				wr_state = WR_NEED_COPY;
				late = copied;
			}
		}

		log_size += itx->itx_size;
		if (wr_state == WR_NEED_COPY)
			log_size += len;

		itx->itx_wr_state = wr_state;
		lr->lr_foid = zp->z_id;
		lr->lr_offset = off;
		lr->lr_length = len;
		lr->lr_flags = 0;
		BP_ZERO(&lr->lr_blkptr);

		itx->itx_private = ZTOZSB(zp);
		itx->itx_sync = sync || (zp->z_sync_cnt != 0);
		itx->itx_gen = gen;

		if (resid == len) {
			itx->itx_callback = callback;
			itx->itx_callback_data = callback_data;
		}

		zil_itx_assign(zilog, itx, tx);

		off += len;
		resid -= len;
	}

	dsl_pool_wrlog_count(zilog->zl_dmu_pool, log_size, tx->tx_txg);

	return (late);
}

boolean_t
zfs_log_write(zilog_t *zilog, dmu_tx_t *tx, int txtype,
    znode_t *zp, offset_t off, ssize_t resid, boolean_t commit,
    boolean_t o_direct, boolean_t copied, zil_callback_t callback,
    void *callback_data)
{
	return (zfs_log_write_impl(zilog, tx, txtype, zp, off, resid, commit,
	    o_direct, copied, callback, callback_data, B_FALSE));
}

/*
 * Handles TX_TRUNCATE transactions.
 */
void
zfs_log_truncate(zilog_t *zilog, dmu_tx_t *tx, int txtype,
    znode_t *zp, uint64_t off, uint64_t len)
{
	itx_t *itx;
	lr_truncate_t *lr;

	if (zil_replaying(zilog, tx) || zp->z_unlinked ||
	    zfs_xattr_owner_unlinked(zp))
		return;

	itx = zil_itx_create(txtype, sizeof (*lr));
	lr = (lr_truncate_t *)&itx->itx_lr;
	lr->lr_foid = zp->z_id;
	lr->lr_offset = off;
	lr->lr_length = len;

	itx->itx_sync = (zp->z_sync_cnt != 0);
	zil_itx_assign(zilog, itx, tx);
}

/* The OS-independent TX_SETATTR mask bits (see ZIL_SETATTR_PORTABLE). */
static const struct {
	uint_t		native;
	uint64_t	portable;
} zil_setattr_bits[] = {
	{ ATTR_MODE,	ZIL_SETATTR_MODE },
	{ ATTR_UID,	ZIL_SETATTR_UID },
	{ ATTR_GID,	ZIL_SETATTR_GID },
	{ ATTR_SIZE,	ZIL_SETATTR_SIZE },
	{ ATTR_ATIME,	ZIL_SETATTR_ATIME },
	{ ATTR_MTIME,	ZIL_SETATTR_MTIME },
};

static uint64_t
zfs_setattr_mask_portable(uint_t native)
{
	uint64_t mask = ZIL_SETATTR_PORTABLE;

	for (int i = 0; i < ARRAY_SIZE(zil_setattr_bits); i++) {
		if (native & zil_setattr_bits[i].native) {
			mask |= zil_setattr_bits[i].portable;
			native &= ~zil_setattr_bits[i].native;
		}
	}
	VERIFY0(native);
	return (mask);
}

/*
 * Translate a portable TX_SETATTR mask to this OS's bits.  A bit this
 * reader does not know fails the record.
 */
int
zfs_setattr_mask_native(uint64_t mask, uint_t *native)
{
	ASSERT(mask & ZIL_SETATTR_PORTABLE);
	mask &= ~ZIL_SETATTR_PORTABLE;
	*native = 0;
	for (int i = 0; i < ARRAY_SIZE(zil_setattr_bits); i++) {
		if (mask & zil_setattr_bits[i].portable) {
			*native |= zil_setattr_bits[i].native;
			mask &= ~zil_setattr_bits[i].portable;
		}
	}
	return (mask == 0 ? 0 : SET_ERROR(EINVAL));
}

/*
 * Handles TX_SETATTR transactions.  With "portable", the mask is written
 * in the OS-independent encoding; no xvattr or FUID domains may be given.
 */
static void
zfs_log_setattr_impl(zilog_t *zilog, dmu_tx_t *tx, int txtype,
    znode_t *zp, vattr_t *vap, uint_t mask_applied, zfs_fuid_info_t *fuidp,
    boolean_t sync, boolean_t portable)
{
	itx_t		*itx;
	lr_setattr_t	*lr;
	xvattr_t	*xvap = (xvattr_t *)vap;
	size_t		recsize = sizeof (lr_setattr_t);
	uint8_t		*start;

	if (zil_replaying(zilog, tx) || zp->z_unlinked)
		return;

	/*
	 * If XVATTR set, then log record size needs to allow
	 * for lr_attr_t + xvattr mask, mapsize and create time
	 * plus actual attribute values
	 */
	if (vap->va_mask & ATTR_XVATTR)
		recsize = sizeof (*lr) + ZIL_XVAT_SIZE(xvap->xva_mapsize);

	if (fuidp)
		recsize += fuidp->z_domain_str_sz;

	itx = zil_itx_create(txtype, recsize);
	lr = (lr_setattr_t *)&itx->itx_lr;
	lr->lr_foid = zp->z_id;
	if (portable) {
		ASSERT0(vap->va_mask & ATTR_XVATTR);
		ASSERT0P(fuidp);
		lr->lr_mask = zfs_setattr_mask_portable(mask_applied);
	} else {
		lr->lr_mask = (uint64_t)mask_applied;
	}
	lr->lr_mode = (uint64_t)vap->va_mode;
	if ((mask_applied & ATTR_UID) && IS_EPHEMERAL(vap->va_uid))
		lr->lr_uid = fuidp->z_fuid_owner;
	else
		lr->lr_uid = (uint64_t)vap->va_uid;

	if ((mask_applied & ATTR_GID) && IS_EPHEMERAL(vap->va_gid))
		lr->lr_gid = fuidp->z_fuid_group;
	else
		lr->lr_gid = (uint64_t)vap->va_gid;

	lr->lr_size = (uint64_t)vap->va_size;
	ZFS_TIME_ENCODE(&vap->va_atime, lr->lr_atime);
	ZFS_TIME_ENCODE(&vap->va_mtime, lr->lr_mtime);
	start = &lr->lr_data[0];
	if (vap->va_mask & ATTR_XVATTR) {
		zfs_log_xvattr((lr_attr_t *)start, xvap);
		start = &lr->lr_data[ZIL_XVAT_SIZE(xvap->xva_mapsize)];
	}

	/*
	 * Now stick on domain information if any on end
	 */

	if (fuidp)
		(void) zfs_log_fuid_domains(fuidp, start);

	itx->itx_sync = sync || (zp->z_sync_cnt != 0);
	zil_itx_assign(zilog, itx, tx);
}

void
zfs_log_setattr(zilog_t *zilog, dmu_tx_t *tx, int txtype,
    znode_t *zp, vattr_t *vap, uint_t mask_applied, zfs_fuid_info_t *fuidp)
{
	zfs_log_setattr_impl(zilog, tx, txtype, zp, vap, mask_applied, fuidp,
	    B_FALSE, B_FALSE);
}

/*
 * Handles TX_SETSAXATTR transactions.
 */
static void
zfs_log_setsaxattr_impl(zilog_t *zilog, dmu_tx_t *tx, int txtype,
    znode_t *zp, const char *name, const void *value, size_t size,
    boolean_t sync)
{
	itx_t		*itx;
	lr_setsaxattr_t	*lr;
	size_t		recsize = sizeof (lr_setsaxattr_t);
	int		namelen;

	if (zil_replaying(zilog, tx) || zp->z_unlinked)
		return;

	namelen = strlen(name) + 1;
	recsize += (namelen + size);
	/*
	 * An lr_size of zero means "remove", so an empty value needs
	 * another way to be told apart from a removal: see
	 * LR_SETSAXATTR_EMPTY_RECLEN().
	 */
	if (value != NULL && size == 0)
		recsize = LR_SETSAXATTR_EMPTY_RECLEN(namelen);
	itx = zil_itx_create(txtype, recsize);
	lr = (lr_setsaxattr_t *)&itx->itx_lr;
	lr->lr_foid = zp->z_id;
	memcpy(&lr->lr_data[0], name, namelen);
	if (value != NULL && size == 0) {
		memset(&lr->lr_data[namelen], 0,
		    recsize - sizeof (*lr) - namelen);
		lr->lr_size = 0;
	} else if (value != NULL) {
		memcpy(&lr->lr_data[namelen], value, size);
		lr->lr_size = size;
	} else {
		lr->lr_size = 0;
	}

	itx->itx_sync = sync || (zp->z_sync_cnt != 0);
	zil_itx_assign(zilog, itx, tx);
}

void
zfs_log_setsaxattr(zilog_t *zilog, dmu_tx_t *tx, int txtype,
    znode_t *zp, const char *name, const void *value, size_t size)
{
	zfs_log_setsaxattr_impl(zilog, tx, txtype, zp, name, value, size,
	    B_FALSE);
}

/*
 * Handles TX_ACL transactions.
 */
void
zfs_log_acl(zilog_t *zilog, dmu_tx_t *tx, znode_t *zp,
    vsecattr_t *vsecp, zfs_fuid_info_t *fuidp)
{
	itx_t *itx;
	lr_acl_v0_t *lrv0;
	lr_acl_t *lr;
	int txtype;
	int lrsize;
	size_t txsize;
	size_t aclbytes = vsecp->vsa_aclentsz;

	if (zil_replaying(zilog, tx) || zp->z_unlinked)
		return;

	txtype = (ZTOZSB(zp)->z_version < ZPL_VERSION_FUID) ?
	    TX_ACL_V0 : TX_ACL;

	if (txtype == TX_ACL)
		lrsize = sizeof (*lr);
	else
		lrsize = sizeof (*lrv0);

	txsize = lrsize +
	    ((txtype == TX_ACL) ? ZIL_ACE_LENGTH(aclbytes) : aclbytes) +
	    (fuidp ? fuidp->z_domain_str_sz : 0) +
	    sizeof (uint64_t) * (fuidp ? fuidp->z_fuid_cnt : 0);

	itx = zil_itx_create(txtype, txsize);

	lr = (lr_acl_t *)&itx->itx_lr;
	lr->lr_foid = zp->z_id;
	if (txtype == TX_ACL) {
		lr->lr_acl_bytes = aclbytes;
		lr->lr_domcnt = fuidp ? fuidp->z_domain_cnt : 0;
		lr->lr_fuidcnt = fuidp ? fuidp->z_fuid_cnt : 0;
		if (vsecp->vsa_mask & VSA_ACE_ACLFLAGS)
			lr->lr_acl_flags = (uint64_t)vsecp->vsa_aclflags;
		else
			lr->lr_acl_flags = 0;
	}
	lr->lr_aclcnt = (uint64_t)vsecp->vsa_aclcnt;

	if (txtype == TX_ACL_V0) {
		lrv0 = (lr_acl_v0_t *)lr;
		memcpy(&lrv0->lr_data[0], vsecp->vsa_aclentp, aclbytes);
	} else {
		uint8_t *start = &lr->lr_data[0];

		memcpy(start, vsecp->vsa_aclentp, aclbytes);

		start = &lr->lr_data[ZIL_ACE_LENGTH(aclbytes)];

		if (fuidp) {
			start = zfs_log_fuid_ids(fuidp, start);
			(void) zfs_log_fuid_domains(fuidp, start);
		}
	}

	itx->itx_sync = (zp->z_sync_cnt != 0);
	zil_itx_assign(zilog, itx, tx);
}

/*
 * Handles TX_CLONE_RANGE transactions.
 */
static void
zfs_log_clone_range_impl(zilog_t *zilog, dmu_tx_t *tx, int txtype,
    znode_t *zp, uint64_t off, uint64_t len, uint64_t blksz,
    const blkptr_t *bps, size_t nbps, boolean_t sync)
{
	itx_t *itx;
	lr_clone_range_t *lr;
	uint64_t partlen, max_log_data;
	size_t partnbps;

	if (zil_replaying(zilog, tx) || zp->z_unlinked)
		return;

	max_log_data = zil_max_log_data(zilog, sizeof (lr_clone_range_t));

	while (nbps > 0) {
		partnbps = MIN(nbps, max_log_data / sizeof (bps[0]));
		partlen = partnbps * blksz;
		ASSERT3U(partlen, <, len + blksz);
		partlen = MIN(partlen, len);

		itx = zil_itx_create(txtype,
		    sizeof (*lr) + sizeof (bps[0]) * partnbps);
		lr = (lr_clone_range_t *)&itx->itx_lr;
		lr->lr_foid = zp->z_id;
		lr->lr_offset = off;
		lr->lr_length = partlen;
		lr->lr_blksz = blksz;
		lr->lr_nbps = partnbps;
		memcpy(lr->lr_bps, bps, sizeof (bps[0]) * partnbps);

		itx->itx_sync = sync || (zp->z_sync_cnt != 0);

		zil_itx_assign(zilog, itx, tx);

		bps += partnbps;
		ASSERT3U(nbps, >=, partnbps);
		nbps -= partnbps;
		off += partlen;
		ASSERT3U(len, >=, partlen);
		len -= partlen;
	}
}

void
zfs_log_clone_range(zilog_t *zilog, dmu_tx_t *tx, int txtype, znode_t *zp,
    uint64_t off, uint64_t len, uint64_t blksz, const blkptr_t *bps,
    size_t nbps)
{
	zfs_log_clone_range_impl(zilog, tx, txtype, zp, off, len, blksz, bps,
	    nbps, B_FALSE);
}

/*
 * Publication logs an unnamed inode's contents from a plan made before
 * anything is logged: each block is classified once.  A block dirty in
 * this TXG is data (TX_WRITE).  A block with a stable block pointer is a
 * clone made in this TXG, since the inode was created in it
 * (TX_CLONE_RANGE of that pointer).  A hole is not logged; the final size
 * record restores it.  If a block cannot be classified, or the file has
 * more blocks than zfs_tmpfile_log_max_blocks (the plan's work and memory
 * scale with the logical size, holes included), there is no plan and the
 * publication waits for its TXG instead.
 */
static uint_t zfs_tmpfile_log_max_blocks = 4096;

typedef enum {
	TMPFILE_BLK_HOLE,
	TMPFILE_BLK_DATA,
	TMPFILE_BLK_CLONE,
} tmpfile_blk_t;

typedef struct tmpfile_plan {
	uint64_t	tp_size;
	uint64_t	tp_blksz;
	uint64_t	tp_nblocks;
	uint8_t		*tp_class;	/* tmpfile_blk_t of each block */
	blkptr_t	*tp_bps;	/* the clones' pointers, in order */
	uint64_t	tp_nclones;
} tmpfile_plan_t;

static void
zfs_tmpfile_plan_free(tmpfile_plan_t *tp)
{
	if (tp->tp_class != NULL)
		vmem_free(tp->tp_class, tp->tp_nblocks);
	if (tp->tp_bps != NULL)
		vmem_free(tp->tp_bps, sizeof (blkptr_t) * tp->tp_nblocks);
}

/*
 * The caller holds a range lock over the whole file that excludes writers,
 * so the size, block size and blocks cannot change.
 */
static int
zfs_tmpfile_plan(znode_t *zp, tmpfile_plan_t *tp)
{
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	boolean_t cloning = spa_feature_is_enabled(
	    dmu_objset_spa(zfsvfs->z_os), SPA_FEATURE_BLOCK_CLONING);

	memset(tp, 0, sizeof (*tp));
	tp->tp_size = zp->z_size;
	tp->tp_blksz = zp->z_blksz;
	if (tp->tp_size == 0)
		return (0);
	tp->tp_nblocks = (tp->tp_size - 1) / tp->tp_blksz + 1;
	if (tp->tp_nblocks > zfs_tmpfile_log_max_blocks)
		return (SET_ERROR(EFBIG));
	tp->tp_class = vmem_alloc(tp->tp_nblocks, KM_SLEEP);

	for (uint64_t i = 0; i < tp->tp_nblocks; i++) {
		uint64_t off = i * tp->tp_blksz;
		uint64_t len = MIN(tp->tp_blksz, tp->tp_size - off);
		blkptr_t bp;
		size_t nbps = 1;
		int error = dmu_read_l0_bps(zfsvfs->z_os, zp->z_id, off, len,
		    &bp, &nbps);

		if (error == EAGAIN) {
			/* Dirty in this TXG, or with a pending free. */
			tp->tp_class[i] = TMPFILE_BLK_DATA;
		} else if (error != 0) {
			return (error);
		} else if (BP_IS_HOLE(&bp)) {
			tp->tp_class[i] = TMPFILE_BLK_HOLE;
		} else if (!cloning) {
			return (SET_ERROR(ENOTSUP));
		} else {
			if (tp->tp_bps == NULL) {
				tp->tp_bps = vmem_alloc(sizeof (blkptr_t) *
				    tp->tp_nblocks, KM_SLEEP);
			}
			tp->tp_bps[tp->tp_nclones++] = bp;
			tp->tp_class[i] = TMPFILE_BLK_CLONE;
		}
	}
	return (0);
}

/*
 * Log the planned contents: clones first, because replaying a clone needs
 * the object's block size, which can only grow while the object has at
 * most one block; then data.
 */
static void
zfs_log_tmpfile_contents(zilog_t *zilog, dmu_tx_t *tx, znode_t *zp,
    const tmpfile_plan_t *tp, boolean_t commit)
{
	static const tmpfile_blk_t order[] = {
		TMPFILE_BLK_CLONE, TMPFILE_BLK_DATA };

	for (int pass = 0; pass < ARRAY_SIZE(order); pass++) {
		tmpfile_blk_t want = order[pass];
		uint64_t clone = 0;	/* index in tp_bps of block i */

		for (uint64_t i = 0; i < tp->tp_nblocks; ) {
			if (tp->tp_class[i] != want) {
				clone += (tp->tp_class[i] == TMPFILE_BLK_CLONE);
				i++;
				continue;
			}
			/* A run of blocks of this kind. */
			uint64_t first = i, first_clone = clone;
			while (i < tp->tp_nblocks && tp->tp_class[i] == want) {
				clone += (want == TMPFILE_BLK_CLONE);
				i++;
			}
			uint64_t off = first * tp->tp_blksz;
			uint64_t end = MIN(i * tp->tp_blksz, tp->tp_size);
			if (want == TMPFILE_BLK_CLONE) {
				zfs_log_clone_range_impl(zilog, tx,
				    TX_CLONE_RANGE, zp, off, end - off,
				    tp->tp_blksz, &tp->tp_bps[first_clone],
				    i - first, B_TRUE);
			} else {
				(void) zfs_log_write_impl(zilog, tx,
				    TX_WRITE, zp, off, end - off, commit,
				    B_FALSE, B_FALSE, NULL, NULL, B_TRUE);
			}
		}
	}
}

/*
 * Log the publication of an O_TMPFILE inode.  None of the operations
 * performed on the unnamed inode were logged, so its current state is
 * reconstructed here, in an order that keeps publication atomic in the
 * log: TX_TMPFILE creates the object unnamed (in the unlinked set), the
 * TX_CLONE_RANGE, TX_WRITE, TX_SETSAXATTR and TX_SETATTR (size and times)
 * records rebuild its contents and final attributes, and TX_LINK
 * names it last.  Replay may stop after any record; every such prefix
 * leaves either no name or the complete file.  All records are
 * synchronous, so any commit that includes the name includes the rest.
 *
 * The caller holds zp->z_xattr_lock, has loaded the SA xattr cache, holds a
 * range lock over the whole file that excludes writers, and has verified
 * that the inode can be published this way (see zfs_link()).  Returns
 * B_FALSE, having logged nothing, if the contents cannot be planned (see
 * zfs_tmpfile_plan()); the caller then waits for the TXG instead.
 */
boolean_t
zfs_log_link_tmpfile(zilog_t *zilog, dmu_tx_t *tx, znode_t *dzp, znode_t *zp,
    const char *name)
{
	zfsvfs_t *zfsvfs = ZTOZSB(dzp);
	tmpfile_plan_t plan;

	if (zil_replaying(zilog, tx))
		return (B_TRUE);

	ASSERT(RW_LOCK_HELD(&zp->z_xattr_lock));
	ASSERT3P(zp->z_xattr_cached, !=, NULL);

	/* Nothing is logged unless the whole publication can be. */
	if (zfs_tmpfile_plan(zp, &plan) != 0) {
		zfs_tmpfile_plan_free(&plan);
		return (B_FALSE);
	}

	vattr_t va = { 0 };
	va.va_mask = ATTR_MODE | ATTR_UID | ATTR_GID;
	va.va_mode = zp->z_mode;
	va.va_uid  = (uid_t)KUID_TO_SUID(ZTOUID(zp));
	va.va_gid  = (gid_t)KGID_TO_SGID(ZTOGID(zp));

	/* The commit that writes these records activates ziltmpfile first. */
	zil_want_tmpfile(zilog);
	zfs_log_create(zilog, tx, TX_TMPFILE, dzp, zp, "", NULL, NULL, &va);

	boolean_t commit = (zfsvfs->z_os->os_sync == ZFS_SYNC_ALWAYS);
	zfs_log_tmpfile_contents(zilog, tx, zp, &plan, commit);

	nvpair_t *nvp = NULL;
	while ((nvp = nvlist_next_nvpair(zp->z_xattr_cached, nvp)) != NULL) {
		uchar_t *val;
		uint_t vlen;

		VERIFY3U(nvpair_type(nvp), ==, DATA_TYPE_BYTE_ARRAY);
		VERIFY0(nvpair_value_byte_array(nvp, &val, &vlen));
		/*
		 * An empty value comes back as a NULL pointer, which would log
		 * a removal; pass a pointer so that the record sets the empty
		 * value (see LR_SETSAXATTR_EMPTY_RECLEN()).
		 */
		zfs_log_setsaxattr_impl(zilog, tx, TX_SETSAXATTR, zp,
		    nvpair_name(nvp), vlen == 0 ? "" : (const void *)val, vlen,
		    B_TRUE);
	}

	/*
	 * The final size (holes, including a trailing one, are not logged),
	 * atime (replay creates the file with its creation time) and mtime
	 * (the records above set it to the replay time), with the portable
	 * mask, so that a pool can be recovered by another OS.
	 */
	uint64_t atime[2], mtime[2];
	VERIFY0(sa_lookup(zp->z_sa_hdl, SA_ZPL_ATIME(zfsvfs), atime,
	    sizeof (atime)));
	VERIFY0(sa_lookup(zp->z_sa_hdl, SA_ZPL_MTIME(zfsvfs), mtime,
	    sizeof (mtime)));
	vattr_t sva = { 0 };
	sva.va_mask = ATTR_SIZE | ATTR_ATIME | ATTR_MTIME;
	sva.va_size = plan.tp_size;
	ZFS_TIME_DECODE(&sva.va_atime, atime);
	ZFS_TIME_DECODE(&sva.va_mtime, mtime);
	zfs_log_setattr_impl(zilog, tx, TX_SETATTR, zp, &sva, sva.va_mask,
	    NULL, B_TRUE, B_TRUE);

	zfs_log_link(zilog, tx, TX_LINK, dzp, zp, name);
	zfs_tmpfile_plan_free(&plan);
	return (B_TRUE);
}

/*
 * A file published by logging (zfs_log_link_tmpfile()) keeps its
 * publication TXG in z_publish_txg until that TXG syncs.  The publication's
 * data records are resolved from the file when a commit writes them, so an
 * operation that would make them resolve to a state the file never had
 * (truncating it below its size, cloning or deduping into it, removing its
 * last name, writing or punching a hole in it) first commits them, while
 * the file is as published.  Called before taking the file's range lock or
 * assigning a transaction: the commit takes range locks of its own.
 *
 * The publication sets z_publish_txg under a writer range lock over the
 * whole file, so an operation that changes the file's data looks again
 * once it holds its own range lock (zfs_tmpfile_unsettled()), and if a
 * publication got in between, drops the lock, settles and starts over.
 * Settling itself holds no lock, so the field is read and written
 * atomically, and a settle clears it only if it still holds the TXG whose
 * records that settle committed.
 */
static uint64_t
zfs_tmpfile_pending_txg(znode_t *zp)
{
	uint64_t txg = atomic_load_64(&zp->z_publish_txg);

	if (txg <= spa_last_synced_txg(dmu_objset_spa(ZTOZSB(zp)->z_os)))
		return (0);
	return (txg);
}

boolean_t
zfs_tmpfile_unsettled(znode_t *zp)
{
	return (zfs_tmpfile_pending_txg(zp) != 0);
}

int
zfs_tmpfile_settle(znode_t *zp)
{
	zfsvfs_t *zfsvfs = ZTOZSB(zp);
	uint64_t txg = zfs_tmpfile_pending_txg(zp);
	int error;

	if (txg == 0)
		return (0);
	error = zil_commit(zfsvfs->z_log, zp->z_id);
	/* Clear only the publication this commit covered. */
	if (error == 0)
		(void) atomic_cas_64(&zp->z_publish_txg, txg, 0);
	return (error);
}

ZFS_MODULE_PARAM(zfs, zfs_, tmpfile_log_max_blocks, UINT, ZMOD_RW,
	"Most blocks an O_TMPFILE publication is logged with; a larger file "
	"waits for its TXG");
