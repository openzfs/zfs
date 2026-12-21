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
 * Copyright (c) 2013 by Delphix. All rights reserved.
 * Copyright 2017 Nexenta Systems, Inc.  All rights reserved.
 * Copyright (c) 2026, TrueNAS.
 */

#include <sys/types.h>
#include <sys/param.h>
#include <sys/time.h>
#include <sys/systm.h>
#include <sys/sysmacros.h>
#include <sys/resource.h>
#include <sys/vfs.h>
#include <sys/vnode.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/kmem.h>
#include <sys/cmn_err.h>
#include <sys/errno.h>
#include <sys/unistd.h>
#include <sys/sdt.h>
#include <sys/fs/zfs.h>
#include <sys/policy.h>
#include <sys/zfs_znode.h>
#include <sys/zfs_fuid.h>
#include <sys/zfs_acl_impl.h>
#include <sys/zfs_dir.h>
#include <sys/zfs_quota.h>
#include <sys/zfs_vfsops.h>
#include <sys/dmu.h>
#include <sys/dnode.h>
#include <sys/zap.h>
#include <sys/sa.h>
#include <acl/acl_common.h>


#define	ALLOW	ACE_ACCESS_ALLOWED_ACE_TYPE
#define	DENY	ACE_ACCESS_DENIED_ACE_TYPE
#define	MAX_ACE_TYPE	ACE_SYSTEM_ALARM_CALLBACK_OBJECT_ACE_TYPE
#define	MIN_ACE_TYPE	ALLOW

#define	OWNING_GROUP		(ACE_GROUP|ACE_IDENTIFIER_GROUP)
#define	EVERYONE_ALLOW_MASK (ACE_READ_ACL|ACE_READ_ATTRIBUTES | \
    ACE_READ_NAMED_ATTRS|ACE_SYNCHRONIZE)
#define	EVERYONE_DENY_MASK (ACE_WRITE_ACL|ACE_WRITE_OWNER | \
    ACE_WRITE_ATTRIBUTES|ACE_WRITE_NAMED_ATTRS)
#define	OWNER_ALLOW_MASK (ACE_WRITE_ACL | ACE_WRITE_OWNER | \
    ACE_WRITE_ATTRIBUTES|ACE_WRITE_NAMED_ATTRS)

#define	ZFS_CHECKED_MASKS (ACE_READ_ACL|ACE_READ_ATTRIBUTES|ACE_READ_DATA| \
    ACE_READ_NAMED_ATTRS|ACE_WRITE_DATA|ACE_WRITE_ATTRIBUTES| \
    ACE_WRITE_NAMED_ATTRS|ACE_APPEND_DATA|ACE_EXECUTE|ACE_WRITE_OWNER| \
    ACE_WRITE_ACL|ACE_DELETE|ACE_DELETE_CHILD|ACE_SYNCHRONIZE)

#define	WRITE_MASK_DATA (ACE_WRITE_DATA|ACE_APPEND_DATA|ACE_WRITE_NAMED_ATTRS)
#define	WRITE_MASK_ATTRS (ACE_WRITE_ACL|ACE_WRITE_OWNER|ACE_WRITE_ATTRIBUTES| \
    ACE_DELETE|ACE_DELETE_CHILD)
#define	WRITE_MASK (WRITE_MASK_DATA|WRITE_MASK_ATTRS)

#define	OGE_CLEAR	(ACE_READ_DATA|ACE_LIST_DIRECTORY|ACE_WRITE_DATA| \
    ACE_ADD_FILE|ACE_APPEND_DATA|ACE_ADD_SUBDIRECTORY|ACE_EXECUTE)

#define	OKAY_MASK_BITS (ACE_READ_DATA|ACE_LIST_DIRECTORY|ACE_WRITE_DATA| \
    ACE_ADD_FILE|ACE_APPEND_DATA|ACE_ADD_SUBDIRECTORY|ACE_EXECUTE)

#define	ALL_INHERIT	(ACE_FILE_INHERIT_ACE|ACE_DIRECTORY_INHERIT_ACE | \
    ACE_NO_PROPAGATE_INHERIT_ACE|ACE_INHERIT_ONLY_ACE|ACE_INHERITED_ACE)

#define	RESTRICTED_CLEAR	(ACE_WRITE_ACL|ACE_WRITE_OWNER)

#define	V4_ACL_WIDE_FLAGS (ZFS_ACL_AUTO_INHERIT|ZFS_ACL_DEFAULTED|\
    ZFS_ACL_PROTECTED)

#define	ZFS_ACL_WIDE_FLAGS (V4_ACL_WIDE_FLAGS|ZFS_ACL_TRIVIAL|ZFS_INHERIT_ACE|\
    ZFS_ACL_OBJ_ACE)

#define	ALL_MODE_EXECS (S_IXUSR | S_IXGRP | S_IXOTH)

static uint16_t
zfs_ace_v0_get_type(void *acep)
{
	return (((zfs_oldace_t *)acep)->z_type);
}

static uint16_t
zfs_ace_v0_get_flags(void *acep)
{
	return (((zfs_oldace_t *)acep)->z_flags);
}

static uint32_t
zfs_ace_v0_get_mask(void *acep)
{
	return (((zfs_oldace_t *)acep)->z_access_mask);
}

static uint64_t
zfs_ace_v0_get_who(void *acep)
{
	return (((zfs_oldace_t *)acep)->z_fuid);
}

static void
zfs_ace_v0_set_type(void *acep, uint16_t type)
{
	((zfs_oldace_t *)acep)->z_type = type;
}

static void
zfs_ace_v0_set_flags(void *acep, uint16_t flags)
{
	((zfs_oldace_t *)acep)->z_flags = flags;
}

static void
zfs_ace_v0_set_mask(void *acep, uint32_t mask)
{
	((zfs_oldace_t *)acep)->z_access_mask = mask;
}

static void
zfs_ace_v0_set_who(void *acep, uint64_t who)
{
	((zfs_oldace_t *)acep)->z_fuid = who;
}

static size_t
zfs_ace_v0_size(void *acep)
{
	(void) acep;
	return (sizeof (zfs_oldace_t));
}

static size_t
zfs_ace_v0_abstract_size(void)
{
	return (sizeof (zfs_oldace_t));
}

static int
zfs_ace_v0_mask_off(void)
{
	return (offsetof(zfs_oldace_t, z_access_mask));
}

static int
zfs_ace_v0_data(void *acep, void **datap)
{
	(void) acep;
	*datap = NULL;
	return (0);
}

static const acl_ops_t zfs_acl_v0_ops = {
	zfs_ace_v0_get_mask,
	zfs_ace_v0_set_mask,
	zfs_ace_v0_get_flags,
	zfs_ace_v0_set_flags,
	zfs_ace_v0_get_type,
	zfs_ace_v0_set_type,
	zfs_ace_v0_get_who,
	zfs_ace_v0_set_who,
	zfs_ace_v0_size,
	zfs_ace_v0_abstract_size,
	zfs_ace_v0_mask_off,
	zfs_ace_v0_data
};

static uint16_t
zfs_ace_fuid_get_type(void *acep)
{
	return (((zfs_ace_hdr_t *)acep)->z_type);
}

static uint16_t
zfs_ace_fuid_get_flags(void *acep)
{
	return (((zfs_ace_hdr_t *)acep)->z_flags);
}

static uint32_t
zfs_ace_fuid_get_mask(void *acep)
{
	return (((zfs_ace_hdr_t *)acep)->z_access_mask);
}

static uint64_t
zfs_ace_fuid_get_who(void *args)
{
	uint16_t entry_type;
	zfs_ace_t *acep = args;

	entry_type = acep->z_hdr.z_flags & ACE_TYPE_FLAGS;

	if (entry_type == ACE_OWNER || entry_type == OWNING_GROUP ||
	    entry_type == ACE_EVERYONE)
		return (-1);
	return (((zfs_ace_t *)acep)->z_fuid);
}

static void
zfs_ace_fuid_set_type(void *acep, uint16_t type)
{
	((zfs_ace_hdr_t *)acep)->z_type = type;
}

static void
zfs_ace_fuid_set_flags(void *acep, uint16_t flags)
{
	((zfs_ace_hdr_t *)acep)->z_flags = flags;
}

static void
zfs_ace_fuid_set_mask(void *acep, uint32_t mask)
{
	((zfs_ace_hdr_t *)acep)->z_access_mask = mask;
}

static void
zfs_ace_fuid_set_who(void *arg, uint64_t who)
{
	zfs_ace_t *acep = arg;

	uint16_t entry_type = acep->z_hdr.z_flags & ACE_TYPE_FLAGS;

	if (entry_type == ACE_OWNER || entry_type == OWNING_GROUP ||
	    entry_type == ACE_EVERYONE)
		return;
	acep->z_fuid = who;
}

static size_t
zfs_ace_fuid_size(void *acep)
{
	zfs_ace_hdr_t *zacep = acep;
	uint16_t entry_type;

	switch (zacep->z_type) {
	case ACE_ACCESS_ALLOWED_OBJECT_ACE_TYPE:
	case ACE_ACCESS_DENIED_OBJECT_ACE_TYPE:
	case ACE_SYSTEM_AUDIT_OBJECT_ACE_TYPE:
	case ACE_SYSTEM_ALARM_OBJECT_ACE_TYPE:
		return (sizeof (zfs_object_ace_t));
	case ALLOW:
	case DENY:
		entry_type =
		    (((zfs_ace_hdr_t *)acep)->z_flags & ACE_TYPE_FLAGS);
		if (entry_type == ACE_OWNER ||
		    entry_type == OWNING_GROUP ||
		    entry_type == ACE_EVERYONE)
			return (sizeof (zfs_ace_hdr_t));
		zfs_fallthrough;
	default:
		return (sizeof (zfs_ace_t));
	}
}

static size_t
zfs_ace_fuid_abstract_size(void)
{
	return (sizeof (zfs_ace_hdr_t));
}

static int
zfs_ace_fuid_mask_off(void)
{
	return (offsetof(zfs_ace_hdr_t, z_access_mask));
}

static int
zfs_ace_fuid_data(void *acep, void **datap)
{
	zfs_ace_t *zacep = acep;
	zfs_object_ace_t *zobjp;

	switch (zacep->z_hdr.z_type) {
	case ACE_ACCESS_ALLOWED_OBJECT_ACE_TYPE:
	case ACE_ACCESS_DENIED_OBJECT_ACE_TYPE:
	case ACE_SYSTEM_AUDIT_OBJECT_ACE_TYPE:
	case ACE_SYSTEM_ALARM_OBJECT_ACE_TYPE:
		zobjp = acep;
		*datap = (caddr_t)zobjp + sizeof (zfs_ace_t);
		return (sizeof (zfs_object_ace_t) - sizeof (zfs_ace_t));
	default:
		*datap = NULL;
		return (0);
	}
}

static const acl_ops_t zfs_acl_fuid_ops = {
	zfs_ace_fuid_get_mask,
	zfs_ace_fuid_set_mask,
	zfs_ace_fuid_get_flags,
	zfs_ace_fuid_set_flags,
	zfs_ace_fuid_get_type,
	zfs_ace_fuid_set_type,
	zfs_ace_fuid_get_who,
	zfs_ace_fuid_set_who,
	zfs_ace_fuid_size,
	zfs_ace_fuid_abstract_size,
	zfs_ace_fuid_mask_off,
	zfs_ace_fuid_data
};

/*
 * The following three functions are provided for compatibility with
 * older ZPL version in order to determine if the file use to have
 * an external ACL and what version of ACL previously existed on the
 * file.  Would really be nice to not need this, sigh.
 */
uint64_t
zfs_external_acl(znode_t *zp)
{
	zfs_acl_phys_t acl_phys;
	int error;

	if (zp->z_is_sa)
		return (0);

	/*
	 * Need to deal with a potential
	 * race where zfs_sa_upgrade could cause
	 * z_isa_sa to change.
	 *
	 * If the lookup fails then the state of z_is_sa should have
	 * changed.
	 */

	if ((error = sa_lookup(zp->z_sa_hdl, SA_ZPL_ZNODE_ACL(zp->z_zfsvfs),
	    &acl_phys, sizeof (acl_phys))) == 0)
		return (acl_phys.z_acl_extern_obj);
	else {
		/*
		 * after upgrade the SA_ZPL_ZNODE_ACL should have been
		 * removed
		 */
		VERIFY(zp->z_is_sa);
		VERIFY3S(error, ==, ENOENT);
		return (0);
	}
}

/*
 * Determine size of ACL in bytes
 *
 * This is more complicated than it should be since we have to deal
 * with old external ACLs.
 */
static int
zfs_acl_znode_info(znode_t *zp, int *aclsize, int *aclcount,
    zfs_acl_phys_t *aclphys)
{
	zfsvfs_t *zfsvfs = zp->z_zfsvfs;
	uint64_t acl_count;
	int size;
	int error;

	ASSERT(MUTEX_HELD(&zp->z_acl_lock));
	if (zp->z_is_sa) {
		if ((error = sa_size(zp->z_sa_hdl, SA_ZPL_DACL_ACES(zfsvfs),
		    &size)) != 0)
			return (error);
		*aclsize = size;
		if ((error = sa_lookup(zp->z_sa_hdl, SA_ZPL_DACL_COUNT(zfsvfs),
		    &acl_count, sizeof (acl_count))) != 0)
			return (error);
		*aclcount = acl_count;
	} else {
		if ((error = sa_lookup(zp->z_sa_hdl, SA_ZPL_ZNODE_ACL(zfsvfs),
		    aclphys, sizeof (*aclphys))) != 0)
			return (error);

		if (aclphys->z_acl_version == ZFS_ACL_VERSION_INITIAL) {
			*aclsize = ZFS_ACL_SIZE(aclphys->z_acl_size);
			*aclcount = aclphys->z_acl_size;
		} else {
			*aclsize = aclphys->z_acl_size;
			*aclcount = aclphys->z_acl_count;
		}
	}
	return (0);
}

int
zfs_znode_acl_version(znode_t *zp)
{
	zfs_acl_phys_t acl_phys;

	if (zp->z_is_sa)
		return (ZFS_ACL_VERSION_FUID);
	else {
		int error;

		/*
		 * Need to deal with a potential
		 * race where zfs_sa_upgrade could cause
		 * z_isa_sa to change.
		 *
		 * If the lookup fails then the state of z_is_sa should have
		 * changed.
		 */
		if ((error = sa_lookup(zp->z_sa_hdl,
		    SA_ZPL_ZNODE_ACL(zp->z_zfsvfs),
		    &acl_phys, sizeof (acl_phys))) == 0)
			return (acl_phys.z_acl_version);
		else {
			/*
			 * After upgrade SA_ZPL_ZNODE_ACL should have
			 * been removed.
			 */
			VERIFY(zp->z_is_sa);
			VERIFY3S(error, ==, ENOENT);
			return (ZFS_ACL_VERSION_FUID);
		}
	}
}

static int
zfs_acl_version(int version)
{
	if (version < ZPL_VERSION_FUID)
		return (ZFS_ACL_VERSION_INITIAL);
	else
		return (ZFS_ACL_VERSION_FUID);
}

static int
zfs_acl_version_zp(znode_t *zp)
{
	return (zfs_acl_version(zp->z_zfsvfs->z_version));
}

zfs_acl_t *
zfs_acl_alloc(int vers)
{
	zfs_acl_t *aclp;

	aclp = kmem_zalloc(sizeof (zfs_acl_t), KM_SLEEP);
	list_create(&aclp->z_acl, sizeof (zfs_acl_node_t),
	    offsetof(zfs_acl_node_t, z_next));
	aclp->z_version = vers;
	if (vers == ZFS_ACL_VERSION_FUID)
		aclp->z_ops = &zfs_acl_fuid_ops;
	else
		aclp->z_ops = &zfs_acl_v0_ops;
	return (aclp);
}

zfs_acl_node_t *
zfs_acl_node_alloc(size_t bytes)
{
	zfs_acl_node_t *aclnode;

	aclnode = kmem_zalloc(sizeof (zfs_acl_node_t), KM_SLEEP);
	if (bytes) {
		aclnode->z_acldata = kmem_zalloc(bytes, KM_SLEEP);
		aclnode->z_allocdata = aclnode->z_acldata;
		aclnode->z_allocsize = bytes;
		aclnode->z_size = bytes;
	}

	return (aclnode);
}

static void
zfs_acl_node_free(zfs_acl_node_t *aclnode)
{
	if (aclnode->z_allocsize)
		kmem_free(aclnode->z_allocdata, aclnode->z_allocsize);
	kmem_free(aclnode, sizeof (zfs_acl_node_t));
}

static void
zfs_acl_release_nodes(zfs_acl_t *aclp)
{
	zfs_acl_node_t *aclnode;

	while ((aclnode = list_remove_head(&aclp->z_acl)))
		zfs_acl_node_free(aclnode);
	aclp->z_acl_count = 0;
	aclp->z_acl_bytes = 0;
}

void
zfs_acl_free(zfs_acl_t *aclp)
{
	zfs_acl_release_nodes(aclp);
	list_destroy(&aclp->z_acl);
	kmem_free(aclp, sizeof (zfs_acl_t));
}

static boolean_t
zfs_acl_valid_ace_type(uint_t type, uint_t flags)
{
	uint16_t entry_type;

	switch (type) {
	case ALLOW:
	case DENY:
	case ACE_SYSTEM_AUDIT_ACE_TYPE:
	case ACE_SYSTEM_ALARM_ACE_TYPE:
		entry_type = flags & ACE_TYPE_FLAGS;
		return (entry_type == ACE_OWNER ||
		    entry_type == OWNING_GROUP ||
		    entry_type == ACE_EVERYONE || entry_type == 0 ||
		    entry_type == ACE_IDENTIFIER_GROUP);
	default:
		if (type <= MAX_ACE_TYPE)
			return (B_TRUE);
	}
	return (B_FALSE);
}

static boolean_t
zfs_ace_valid(vtype_t obj_type, zfs_acl_t *aclp, uint16_t type, uint16_t iflags)
{
	/*
	 * first check type of entry
	 */

	if (!zfs_acl_valid_ace_type(type, iflags))
		return (B_FALSE);

	switch (type) {
	case ACE_ACCESS_ALLOWED_OBJECT_ACE_TYPE:
	case ACE_ACCESS_DENIED_OBJECT_ACE_TYPE:
	case ACE_SYSTEM_AUDIT_OBJECT_ACE_TYPE:
	case ACE_SYSTEM_ALARM_OBJECT_ACE_TYPE:
		if (aclp->z_version < ZFS_ACL_VERSION_FUID)
			return (B_FALSE);
		aclp->z_hints |= ZFS_ACL_OBJ_ACE;
	}

	/*
	 * next check inheritance level flags
	 */

	if (obj_type == VDIR &&
	    (iflags & (ACE_FILE_INHERIT_ACE|ACE_DIRECTORY_INHERIT_ACE)))
		aclp->z_hints |= ZFS_INHERIT_ACE;

	if (iflags & (ACE_INHERIT_ONLY_ACE|ACE_NO_PROPAGATE_INHERIT_ACE)) {
		if ((iflags & (ACE_FILE_INHERIT_ACE|
		    ACE_DIRECTORY_INHERIT_ACE)) == 0) {
			return (B_FALSE);
		}
	}

	return (B_TRUE);
}

static void *
zfs_acl_next_ace(zfs_acl_t *aclp, void *start, uint64_t *who,
    uint32_t *access_mask, uint16_t *iflags, uint16_t *type)
{
	zfs_acl_node_t *aclnode;

	ASSERT3P(aclp, !=, NULL);

	if (start == NULL) {
		aclnode = list_head(&aclp->z_acl);
		if (aclnode == NULL)
			return (NULL);

		aclp->z_next_ace = aclnode->z_acldata;
		aclp->z_curr_node = aclnode;
		aclnode->z_ace_idx = 0;
	}

	aclnode = aclp->z_curr_node;

	if (aclnode == NULL)
		return (NULL);

	if (aclnode->z_ace_idx >= aclnode->z_ace_count) {
		aclnode = list_next(&aclp->z_acl, aclnode);
		if (aclnode == NULL)
			return (NULL);
		else {
			aclp->z_curr_node = aclnode;
			aclnode->z_ace_idx = 0;
			aclp->z_next_ace = aclnode->z_acldata;
		}
	}

	if (aclnode->z_ace_idx < aclnode->z_ace_count) {
		void *acep = aclp->z_next_ace;
		size_t ace_size;

		/*
		 * Make sure we don't overstep our bounds
		 */
		ace_size = aclp->z_ops->ace_size(acep);

		if (((caddr_t)acep + ace_size) >
		    ((caddr_t)aclnode->z_acldata + aclnode->z_size)) {
			return (NULL);
		}

		*iflags = aclp->z_ops->ace_flags_get(acep);
		*type = aclp->z_ops->ace_type_get(acep);
		*access_mask = aclp->z_ops->ace_mask_get(acep);
		*who = aclp->z_ops->ace_who_get(acep);
		aclp->z_next_ace = (caddr_t)aclp->z_next_ace + ace_size;
		aclnode->z_ace_idx++;

		return ((void *)acep);
	}
	return (NULL);
}

static uintptr_t
zfs_ace_walk(void *datap, uintptr_t cookie, int aclcnt,
    uint16_t *flags, uint16_t *type, uint32_t *mask)
{
	(void) aclcnt;
	zfs_acl_t *aclp = datap;
	zfs_ace_hdr_t *acep = (zfs_ace_hdr_t *)(uintptr_t)cookie;
	uint64_t who;

	acep = zfs_acl_next_ace(aclp, acep, &who, mask,
	    flags, type);
	return ((uintptr_t)acep);
}

/*
 * Copy ACE to internal ZFS format.
 * While processing the ACL each ACE will be validated for correctness.
 * ACE FUIDs will be created later.
 */
static int
zfs_copy_ace_2_fuid(zfsvfs_t *zfsvfs, vtype_t obj_type, zfs_acl_t *aclp,
    void *datap, zfs_ace_t *z_acl, uint64_t aclcnt, size_t *size,
    zfs_fuid_info_t **fuidp, cred_t *cr)
{
	int i;
	uint16_t entry_type;
	zfs_ace_t *aceptr = z_acl;
	ace_t *acep = datap;
	zfs_object_ace_t *zobjacep;
	ace_object_t *aceobjp;

	for (i = 0; i != aclcnt; i++) {
		aceptr->z_hdr.z_access_mask = acep->a_access_mask;
		aceptr->z_hdr.z_flags = acep->a_flags;
		aceptr->z_hdr.z_type = acep->a_type;
		entry_type = aceptr->z_hdr.z_flags & ACE_TYPE_FLAGS;
		if (entry_type != ACE_OWNER && entry_type != OWNING_GROUP &&
		    entry_type != ACE_EVERYONE) {
			aceptr->z_fuid = zfs_fuid_create(zfsvfs, acep->a_who,
			    cr, (entry_type == 0) ?
			    ZFS_ACE_USER : ZFS_ACE_GROUP, fuidp);
		}

		/*
		 * Make sure ACE is valid
		 */
		if (zfs_ace_valid(obj_type, aclp, aceptr->z_hdr.z_type,
		    aceptr->z_hdr.z_flags) != B_TRUE)
			return (SET_ERROR(EINVAL));

		switch (acep->a_type) {
		case ACE_ACCESS_ALLOWED_OBJECT_ACE_TYPE:
		case ACE_ACCESS_DENIED_OBJECT_ACE_TYPE:
		case ACE_SYSTEM_AUDIT_OBJECT_ACE_TYPE:
		case ACE_SYSTEM_ALARM_OBJECT_ACE_TYPE:
			zobjacep = (zfs_object_ace_t *)aceptr;
			aceobjp = (ace_object_t *)acep;

			memcpy(zobjacep->z_object_type, aceobjp->a_obj_type,
			    sizeof (aceobjp->a_obj_type));
			memcpy(zobjacep->z_inherit_type,
			    aceobjp->a_inherit_obj_type,
			    sizeof (aceobjp->a_inherit_obj_type));
			acep = (ace_t *)((caddr_t)acep + sizeof (ace_object_t));
			break;
		default:
			acep = (ace_t *)((caddr_t)acep + sizeof (ace_t));
		}

		aceptr = (zfs_ace_t *)((caddr_t)aceptr +
		    aclp->z_ops->ace_size(aceptr));
	}

	*size = (caddr_t)aceptr - (caddr_t)z_acl;

	return (0);
}

/*
 * Copy ZFS ACEs to fixed size ace_t layout
 */
static void
zfs_copy_fuid_2_ace(zfsvfs_t *zfsvfs, zfs_acl_t *aclp, cred_t *cr,
    void *datap, int filter)
{
	uint64_t who;
	uint32_t access_mask;
	uint16_t iflags, type;
	zfs_ace_hdr_t *zacep = NULL;
	ace_t *acep = datap;
	ace_object_t *objacep;
	zfs_object_ace_t *zobjacep;
	size_t ace_size;
	uint16_t entry_type;

	while ((zacep = zfs_acl_next_ace(aclp, zacep,
	    &who, &access_mask, &iflags, &type))) {

		switch (type) {
		case ACE_ACCESS_ALLOWED_OBJECT_ACE_TYPE:
		case ACE_ACCESS_DENIED_OBJECT_ACE_TYPE:
		case ACE_SYSTEM_AUDIT_OBJECT_ACE_TYPE:
		case ACE_SYSTEM_ALARM_OBJECT_ACE_TYPE:
			if (filter) {
				continue;
			}
			zobjacep = (zfs_object_ace_t *)zacep;
			objacep = (ace_object_t *)acep;
			memcpy(objacep->a_obj_type,
			    zobjacep->z_object_type,
			    sizeof (zobjacep->z_object_type));
			memcpy(objacep->a_inherit_obj_type,
			    zobjacep->z_inherit_type,
			    sizeof (zobjacep->z_inherit_type));
			ace_size = sizeof (ace_object_t);
			break;
		default:
			ace_size = sizeof (ace_t);
			break;
		}

		entry_type = (iflags & ACE_TYPE_FLAGS);
		if ((entry_type != ACE_OWNER &&
		    entry_type != OWNING_GROUP &&
		    entry_type != ACE_EVERYONE)) {
			acep->a_who = zfs_fuid_map_id(zfsvfs, who,
			    cr, (entry_type & ACE_IDENTIFIER_GROUP) ?
			    ZFS_ACE_GROUP : ZFS_ACE_USER);
		} else {
			acep->a_who = (uid_t)(int64_t)who;
		}
		acep->a_access_mask = access_mask;
		acep->a_flags = iflags;
		acep->a_type = type;
		acep = (ace_t *)((caddr_t)acep + ace_size);
	}
}

static int
zfs_copy_ace_2_oldace(vtype_t obj_type, zfs_acl_t *aclp, ace_t *acep,
    zfs_oldace_t *z_acl, int aclcnt, size_t *size)
{
	int i;
	zfs_oldace_t *aceptr = z_acl;

	for (i = 0; i != aclcnt; i++, aceptr++) {
		aceptr->z_access_mask = acep[i].a_access_mask;
		aceptr->z_type = acep[i].a_type;
		aceptr->z_flags = acep[i].a_flags;
		aceptr->z_fuid = acep[i].a_who;
		/*
		 * Make sure ACE is valid
		 */
		if (zfs_ace_valid(obj_type, aclp, aceptr->z_type,
		    aceptr->z_flags) != B_TRUE)
			return (SET_ERROR(EINVAL));
	}
	*size = (caddr_t)aceptr - (caddr_t)z_acl;
	return (0);
}

/*
 * convert old ACL format to new
 */
void
zfs_acl_xform(znode_t *zp, zfs_acl_t *aclp, cred_t *cr)
{
	zfs_oldace_t *oldaclp;
	int i;
	uint16_t type, iflags;
	uint32_t access_mask;
	uint64_t who;
	void *cookie = NULL;
	zfs_acl_node_t *newaclnode;

	ASSERT3U(aclp->z_version, ==, ZFS_ACL_VERSION_INITIAL);
	/*
	 * First create the ACE in a contiguous piece of memory
	 * for zfs_copy_ace_2_fuid().
	 *
	 * We only convert an ACL once, so this won't happen
	 * everytime.
	 */
	oldaclp = kmem_alloc(sizeof (zfs_oldace_t) * aclp->z_acl_count,
	    KM_SLEEP);
	i = 0;
	while ((cookie = zfs_acl_next_ace(aclp, cookie, &who,
	    &access_mask, &iflags, &type))) {
		oldaclp[i].z_flags = iflags;
		oldaclp[i].z_type = type;
		oldaclp[i].z_fuid = who;
		oldaclp[i++].z_access_mask = access_mask;
	}

	newaclnode = zfs_acl_node_alloc(aclp->z_acl_count *
	    sizeof (zfs_object_ace_t));
	aclp->z_ops = &zfs_acl_fuid_ops;
	VERIFY0(zfs_copy_ace_2_fuid(zp->z_zfsvfs, ZTOV(zp)->v_type, aclp,
	    oldaclp, newaclnode->z_acldata, aclp->z_acl_count,
	    &newaclnode->z_size, NULL, cr));
	newaclnode->z_ace_count = aclp->z_acl_count;
	aclp->z_version = ZFS_ACL_VERSION;
	kmem_free(oldaclp, aclp->z_acl_count * sizeof (zfs_oldace_t));

	/*
	 * Release all previous ACL nodes
	 */

	zfs_acl_release_nodes(aclp);

	list_insert_head(&aclp->z_acl, newaclnode);

	aclp->z_acl_bytes = newaclnode->z_size;
	aclp->z_acl_count = newaclnode->z_ace_count;

}

/*
 * Convert unix access mask to v4 access mask
 */
static uint32_t
zfs_unix_to_v4(uint32_t access_mask)
{
	uint32_t new_mask = 0;

	if (access_mask & S_IXOTH)
		new_mask |= ACE_EXECUTE;
	if (access_mask & S_IWOTH)
		new_mask |= ACE_WRITE_DATA;
	if (access_mask & S_IROTH)
		new_mask |= ACE_READ_DATA;
	return (new_mask);
}

static void
zfs_set_ace(zfs_acl_t *aclp, void *acep, uint32_t access_mask,
    uint16_t access_type, uint64_t fuid, uint16_t entry_type)
{
	uint16_t type = entry_type & ACE_TYPE_FLAGS;

	aclp->z_ops->ace_mask_set(acep, access_mask);
	aclp->z_ops->ace_type_set(acep, access_type);
	aclp->z_ops->ace_flags_set(acep, entry_type);
	if ((type != ACE_OWNER && type != OWNING_GROUP &&
	    type != ACE_EVERYONE))
		aclp->z_ops->ace_who_set(acep, fuid);
}

/*
 * Determine mode of file based on ACL.
 */
uint64_t
zfs_mode_compute(uint64_t fmode, zfs_acl_t *aclp,
    uint64_t *pflags, uint64_t fuid, uint64_t fgid)
{
	int		entry_type;
	mode_t		mode;
	mode_t		seen = 0;
	zfs_ace_hdr_t 	*acep = NULL;
	uint64_t	who;
	uint16_t	iflags, type;
	uint32_t	access_mask;
	boolean_t	an_exec_denied = B_FALSE;

	mode = (fmode & (S_IFMT | S_ISUID | S_ISGID | S_ISVTX));

	while ((acep = zfs_acl_next_ace(aclp, acep, &who,
	    &access_mask, &iflags, &type))) {

		if (!zfs_acl_valid_ace_type(type, iflags))
			continue;

		entry_type = (iflags & ACE_TYPE_FLAGS);

		/*
		 * Skip over any inherit_only ACEs
		 */
		if (iflags & ACE_INHERIT_ONLY_ACE)
			continue;

		if (entry_type == ACE_OWNER || (entry_type == 0 &&
		    who == fuid)) {
			if ((access_mask & ACE_READ_DATA) &&
			    (!(seen & S_IRUSR))) {
				seen |= S_IRUSR;
				if (type == ALLOW) {
					mode |= S_IRUSR;
				}
			}
			if ((access_mask & ACE_WRITE_DATA) &&
			    (!(seen & S_IWUSR))) {
				seen |= S_IWUSR;
				if (type == ALLOW) {
					mode |= S_IWUSR;
				}
			}
			if ((access_mask & ACE_EXECUTE) &&
			    (!(seen & S_IXUSR))) {
				seen |= S_IXUSR;
				if (type == ALLOW) {
					mode |= S_IXUSR;
				}
			}
		} else if (entry_type == OWNING_GROUP ||
		    (entry_type == ACE_IDENTIFIER_GROUP && who == fgid)) {
			if ((access_mask & ACE_READ_DATA) &&
			    (!(seen & S_IRGRP))) {
				seen |= S_IRGRP;
				if (type == ALLOW) {
					mode |= S_IRGRP;
				}
			}
			if ((access_mask & ACE_WRITE_DATA) &&
			    (!(seen & S_IWGRP))) {
				seen |= S_IWGRP;
				if (type == ALLOW) {
					mode |= S_IWGRP;
				}
			}
			if ((access_mask & ACE_EXECUTE) &&
			    (!(seen & S_IXGRP))) {
				seen |= S_IXGRP;
				if (type == ALLOW) {
					mode |= S_IXGRP;
				}
			}
		} else if (entry_type == ACE_EVERYONE) {
			if ((access_mask & ACE_READ_DATA)) {
				if (!(seen & S_IRUSR)) {
					seen |= S_IRUSR;
					if (type == ALLOW) {
						mode |= S_IRUSR;
					}
				}
				if (!(seen & S_IRGRP)) {
					seen |= S_IRGRP;
					if (type == ALLOW) {
						mode |= S_IRGRP;
					}
				}
				if (!(seen & S_IROTH)) {
					seen |= S_IROTH;
					if (type == ALLOW) {
						mode |= S_IROTH;
					}
				}
			}
			if ((access_mask & ACE_WRITE_DATA)) {
				if (!(seen & S_IWUSR)) {
					seen |= S_IWUSR;
					if (type == ALLOW) {
						mode |= S_IWUSR;
					}
				}
				if (!(seen & S_IWGRP)) {
					seen |= S_IWGRP;
					if (type == ALLOW) {
						mode |= S_IWGRP;
					}
				}
				if (!(seen & S_IWOTH)) {
					seen |= S_IWOTH;
					if (type == ALLOW) {
						mode |= S_IWOTH;
					}
				}
			}
			if ((access_mask & ACE_EXECUTE)) {
				if (!(seen & S_IXUSR)) {
					seen |= S_IXUSR;
					if (type == ALLOW) {
						mode |= S_IXUSR;
					}
				}
				if (!(seen & S_IXGRP)) {
					seen |= S_IXGRP;
					if (type == ALLOW) {
						mode |= S_IXGRP;
					}
				}
				if (!(seen & S_IXOTH)) {
					seen |= S_IXOTH;
					if (type == ALLOW) {
						mode |= S_IXOTH;
					}
				}
			}
		} else {
			/*
			 * Only care if this IDENTIFIER_GROUP or
			 * USER ACE denies execute access to someone,
			 * mode is not affected
			 */
			if ((access_mask & ACE_EXECUTE) && type == DENY)
				an_exec_denied = B_TRUE;
		}
	}

	/*
	 * Failure to allow is effectively a deny, so execute permission
	 * is denied if it was never mentioned or if we explicitly
	 * weren't allowed it.
	 */
	if (!an_exec_denied &&
	    ((seen & ALL_MODE_EXECS) != ALL_MODE_EXECS ||
	    (mode & ALL_MODE_EXECS) != ALL_MODE_EXECS))
		an_exec_denied = B_TRUE;

	if (an_exec_denied)
		*pflags &= ~ZFS_NO_EXECS_DENIED;
	else
		*pflags |= ZFS_NO_EXECS_DENIED;

	return (mode);
}

/*
 * Read an external acl object.  If the intent is to modify, always
 * create a new acl and leave any cached acl in place.
 */
static zfs_acl_t *zfs_acl_inherit(zfsvfs_t *, vtype_t, zfs_acl_t *, uint64_t,
    boolean_t *);

static int
zfs_acl_node_read_impl(znode_t *zp, zfs_acl_t **aclpp, boolean_t will_modify)
{
	zfs_acl_t	*aclp;
	int		aclsize;
	int		acl_count;
	zfs_acl_node_t	*aclnode;
	zfs_acl_phys_t	znode_acl;
	int		version;
	int		error;

	ASSERT(MUTEX_HELD(&zp->z_acl_lock));

	if (zp->z_acl_cached && !will_modify) {
		*aclpp = zp->z_acl_cached;
		return (0);
	}

	version = zfs_znode_acl_version(zp);

	if ((error = zfs_acl_znode_info(zp, &aclsize,
	    &acl_count, &znode_acl)) != 0) {
		goto done;
	}

	aclp = zfs_acl_alloc(version);

	aclp->z_acl_count = acl_count;
	aclp->z_acl_bytes = aclsize;

	aclnode = zfs_acl_node_alloc(aclsize);
	aclnode->z_ace_count = aclp->z_acl_count;
	aclnode->z_size = aclsize;

	if (!zp->z_is_sa) {
		if (znode_acl.z_acl_extern_obj) {
			error = dmu_read(zp->z_zfsvfs->z_os,
			    znode_acl.z_acl_extern_obj, 0, aclnode->z_size,
			    aclnode->z_acldata, DMU_READ_PREFETCH);
		} else {
			memcpy(aclnode->z_acldata, znode_acl.z_ace_data,
			    aclnode->z_size);
		}
	} else {
		error = sa_lookup(zp->z_sa_hdl, SA_ZPL_DACL_ACES(zp->z_zfsvfs),
		    aclnode->z_acldata, aclnode->z_size);
	}

	if (error != 0) {
		zfs_acl_free(aclp);
		zfs_acl_node_free(aclnode);
		/* convert checksum errors into IO errors */
		if (error == ECKSUM)
			error = SET_ERROR(EIO);
		goto done;
	}

	list_insert_head(&aclp->z_acl, aclnode);

	*aclpp = aclp;
	if (!will_modify)
		zp->z_acl_cached = aclp;
done:
	return (error);
}

int
zfs_acl_node_read(znode_t *zp, boolean_t have_lock, zfs_acl_t **aclpp,
    boolean_t will_modify)
{
	(void) have_lock;

	if (zp->z_zfsvfs->z_replay == B_FALSE)
		ASSERT_VOP_LOCKED(ZTOV(zp), __func__);
	return (zfs_acl_node_read_impl(zp, aclpp, will_modify));
}

/*
 * zfs_acl_gen_new() hands out the values of z_acl_gen.  A znode takes a
 * new one when it is set up and whenever its ACL changes, so a value
 * never comes back for the same object even after it is evicted.  The
 * first value is taken from the clock, so that the NFSv4 change
 * attribute built from it in zfs_getattr() does not repeat across a
 * reboot either.
 */
static uint64_t zfs_acl_gen_last;

uint64_t
zfs_acl_gen_new(void)
{
	if (atomic_load_64(&zfs_acl_gen_last) == 0) {
		(void) atomic_cas_64(&zfs_acl_gen_last, 0,
		    (uint64_t)gethrestime_sec() << 20);
	}
	return (atomic_inc_64_nv(&zfs_acl_gen_last));
}

/*
 * Keep the ACL made for a file under aclscope=directory, until the
 * directory's ACL, the directory or aclinherit changes.
 */
static int zfs_aclscope_cache = 1;

/*
 * Copy the ACEs of aclp other than owner@ and group@, which under
 * aclscope=directory grant and deny nothing, so that what getfacl shows
 * is what decides.  A deny entry for everyone@ with the mask deny, if it
 * is not 0, goes ahead of them; where that would take the ACL past what
 * struct acl carries (ACL_MAX_ENTRIES), the allow entries lose the
 * bits in deny instead, which grants the same.
 */
static zfs_acl_t *
zfs_acl_strip_owner(zfs_acl_t *aclp, uint32_t deny)
{
	zfs_acl_t	*naclp = zfs_acl_alloc(aclp->z_version);
	zfs_acl_node_t	*aclnode;
	void		*acep = NULL;
	void		*nacep;
	void		*data1, *data2;
	size_t		data1sz, data2sz;
	uint64_t	who;
	uint32_t	access_mask;
	uint16_t	iflags, type;
	uint32_t	strip = 0;

	if (deny != 0 && aclp->z_acl_count >= ACL_MAX_ENTRIES) {
		strip = deny;
		deny = 0;
	}
	if (deny != 0) {
		aclnode = zfs_acl_node_alloc(
		    naclp->z_ops->ace_abstract_size());
		list_insert_tail(&naclp->z_acl, aclnode);
		zfs_set_ace(naclp, aclnode->z_acldata, deny, DENY, -1,
		    ACE_EVERYONE);
		naclp->z_acl_count++;
		aclnode->z_ace_count++;
		naclp->z_acl_bytes += aclnode->z_size;
	}

	while ((acep = zfs_acl_next_ace(aclp, acep, &who, &access_mask,
	    &iflags, &type))) {
		if ((iflags & ACE_TYPE_FLAGS) == ACE_OWNER ||
		    (iflags & ACE_TYPE_FLAGS) == OWNING_GROUP)
			continue;
		aclnode = zfs_acl_node_alloc(aclp->z_ops->ace_size(acep));
		list_insert_tail(&naclp->z_acl, aclnode);
		nacep = aclnode->z_acldata;
		if (type == ALLOW || type == ACE_ACCESS_ALLOWED_OBJECT_ACE_TYPE)
			access_mask &= ~strip;
		zfs_set_ace(naclp, nacep, access_mask, type, who, iflags);
		if ((data1sz = aclp->z_ops->ace_data(acep, &data1)) != 0) {
			data2sz = naclp->z_ops->ace_data(nacep, &data2);
			VERIFY3U(data2sz, ==, data1sz);
			memcpy(data2, data1, data2sz);
		}
		naclp->z_acl_count++;
		aclnode->z_ace_count++;
		naclp->z_acl_bytes += aclnode->z_size;
	}
	return (naclp);
}

/*
 * Find the directory that decides for zp under aclscope=directory, as
 * SA_ZPL_PARENT names it.  zfs_link_create() rewrites SA_ZPL_PARENT on
 * every rename, and zfs_link() keeps all names of a file in one
 * directory.  A parent that is gone or is not a directory gives EACCES,
 * which leaves the decision to the privilege checks in zfs_zaccess().
 */
static int
zfs_acl_dirscope_parent(znode_t *zp, znode_t **dzpp)
{
	zfsvfs_t	*zfsvfs = zp->z_zfsvfs;
	znode_t		*dzp;
	uint64_t	parent;
	int		error;

	if ((error = sa_lookup(zp->z_sa_hdl, SA_ZPL_PARENT(zfsvfs),
	    &parent, sizeof (parent))) != 0)
		return (error);
	if (zfs_zget(zfsvfs, parent, &dzp) != 0)
		return (SET_ERROR(EACCES));
	if (ZTOV(dzp)->v_type != VDIR || dzp->z_unlinked) {
		vrele(ZTOV(dzp));
		return (SET_ERROR(EACCES));
	}
	*dzpp = dzp;
	return (0);
}

/*
 * The z_acl_gen of the directory that decides for zp, for the change
 * attribute: a client that caches access answers by the change
 * attribute must see it move when the directory's ACL does.
 */
int
zfs_acl_dirscope_gen(znode_t *zp, uint64_t *genp)
{
	znode_t	*dzp;
	int	error;

	if ((error = zfs_acl_dirscope_parent(zp, &dzp)) != 0)
		return (error);
	*genp = atomic_load_64(&dzp->z_acl_gen);
	vrele(ZTOV(dzp));
	return (0);
}

/*
 * Under aclscope=directory the ACL that decides access to anything but a
 * directory is the one it would inherit from its directory now, built
 * the way zfs_acl_ids_create() builds it at create time, less owner@ and
 * group@.
 *
 * The directory's vnode is not locked: z_acl_lock alone covers its
 * cached ACL, and taking a parent's vnode lock under the child's would
 * reverse the VFS lock order.  The two z_acl_locks are never held
 * together.  The mode passed to zfs_acl_inherit() is 0777 so that
 * aclinherit=passthrough-x does not let the mode in.
 *
 * Returns with zp->z_acl_lock held.  The ACL stays zp's to keep unless
 * *freeit is set, in which case the caller frees it after dropping the
 * lock.
 */
static int
zfs_acl_dirscope(znode_t *zp, zfs_acl_t **aclpp, boolean_t *freeit)
{
	zfsvfs_t	*zfsvfs = zp->z_zfsvfs;
	znode_t		*dzp;
	zfs_acl_t	*paclp, *iaclp, *aclp = NULL;
	uint64_t	pgen, dobj;
	uint_t		inherit = zfsvfs->z_acl_inherit;
	boolean_t	cache = (zfs_aclscope_cache != 0);
	boolean_t	need_chmod, hit;
	int		error;

	if ((error = zfs_acl_dirscope_parent(zp, &dzp)) != 0)
		return (error);
	dobj = dzp->z_id;

	/*
	 * vrele() may sleep, so the directory goes before zp->z_acl_lock
	 * is taken: the kept ACL is checked against what was read of the
	 * directory while it was held.
	 */
	if (cache) {
		pgen = atomic_load_64(&dzp->z_acl_gen);
		mutex_enter(&zp->z_acl_lock);
		hit = (zp->z_dirscope_acl != NULL &&
		    zp->z_dirscope_pobj == dobj &&
		    zp->z_dirscope_pgen == pgen &&
		    zp->z_dirscope_inherit == inherit);
		mutex_exit(&zp->z_acl_lock);
		if (hit) {
			vrele(ZTOV(dzp));
			mutex_enter(&zp->z_acl_lock);
			if (zp->z_dirscope_acl != NULL &&
			    zp->z_dirscope_pobj == dobj &&
			    zp->z_dirscope_pgen == pgen &&
			    zp->z_dirscope_inherit == inherit) {
				*aclpp = zp->z_dirscope_acl;
				*freeit = B_FALSE;
				return (0);
			}
			mutex_exit(&zp->z_acl_lock);
			if ((error = zfs_acl_dirscope_parent(zp, &dzp)) != 0)
				return (error);
			dobj = dzp->z_id;
		}
	}

	mutex_enter(&dzp->z_acl_lock);
	pgen = dzp->z_acl_gen;
	error = zfs_acl_node_read_impl(dzp, &paclp, B_FALSE);
	if (error == 0) {
		iaclp = zfs_acl_inherit(zfsvfs, VREG, paclp,
		    S_IFREG | 0777, &need_chmod);
		aclp = zfs_acl_strip_owner(iaclp, 0);
		zfs_acl_free(iaclp);
	}
	mutex_exit(&dzp->z_acl_lock);
	vrele(ZTOV(dzp));
	if (error != 0)
		return (error);

	mutex_enter(&zp->z_acl_lock);
	/*
	 * The generation is kept even without the cache, for
	 * zfs_getattr() to build the change attribute from without
	 * looking the directory up again.
	 */
	zp->z_dirscope_pobj = dobj;
	zp->z_dirscope_pgen = pgen;
	if (cache) {
		if (zp->z_dirscope_acl != NULL)
			zfs_acl_free(zp->z_dirscope_acl);
		zp->z_dirscope_acl = aclp;
		zp->z_dirscope_inherit = inherit;
	} else if (zp->z_dirscope_acl != NULL) {
		/*
		 * pobj and pgen moved on without it, so a kept ACL would
		 * match them again once the cache is turned back on.
		 */
		zfs_acl_free(zp->z_dirscope_acl);
		zp->z_dirscope_acl = NULL;
	}
	*aclpp = aclp;
	*freeit = !cache;
	return (0);
}

/*
 * The ACL to show for zp under aclscope=directory, or NULL to show aclp
 * as it is.  Nothing on disk changes.  A directory's own ACL decides,
 * but not its owner@ and group@ entries, CREATOR OWNER among them, so
 * they are left out.  A file's ACL comes from zfs_acl_dirscope()
 * without them already; what zfs_zaccess_dirscope_mode() takes away
 * for the owner bits of its mode, it takes away from everyone, and a
 * deny entry for everyone@ ahead of the rest says so.
 */
static zfs_acl_t *
zfs_acl_dirscope_view(zfs_acl_t *aclp, boolean_t isdir, uint64_t mode)
{
	uint32_t	deny = 0;

	if (isdir)
		return (zfs_acl_strip_owner(aclp, 0));
	if (!(mode & S_IRUSR))
		deny |= ACE_READ_DATA;
	if (!(mode & S_IWUSR))
		deny |= ACE_WRITE_DATA | ACE_APPEND_DATA;
	if (!(mode & S_IXUSR))
		deny |= ACE_EXECUTE;
	if (deny == 0)
		return (NULL);
	return (zfs_acl_strip_owner(aclp, deny));
}

void
zfs_acl_data_locator(void **dataptr, uint32_t *length, uint32_t buflen,
    boolean_t start, void *userdata)
{
	(void) buflen;
	zfs_acl_locator_cb_t *cb = (zfs_acl_locator_cb_t *)userdata;

	if (start) {
		cb->cb_acl_node = list_head(&cb->cb_aclp->z_acl);
	} else {
		cb->cb_acl_node = list_next(&cb->cb_aclp->z_acl,
		    cb->cb_acl_node);
	}
	ASSERT3P(cb->cb_acl_node, !=, NULL);
	*dataptr = cb->cb_acl_node->z_acldata;
	*length = cb->cb_acl_node->z_size;
}

int
zfs_acl_chown_setattr(znode_t *zp)
{
	int error;
	zfs_acl_t *aclp;

	if (zp->z_zfsvfs->z_replay == B_FALSE) {
		ASSERT_VOP_ELOCKED(ZTOV(zp), __func__);
		ASSERT_VOP_IN_SEQC(ZTOV(zp));
	}
	ASSERT(MUTEX_HELD(&zp->z_acl_lock));

	/*
	 * Under aclscope=directory chmod leaves the ACL alone, so the mode
	 * is not the ACL's to give back; computing it here undid the last
	 * chmod.
	 */
	if (zp->z_zfsvfs->z_acl_scope == ZFS_ACLSCOPE_DIRECTORY)
		return (0);
	if ((error = zfs_acl_node_read(zp, B_TRUE, &aclp, B_FALSE)) == 0)
		zp->z_mode = zfs_mode_compute(zp->z_mode, aclp,
		    &zp->z_pflags, zp->z_uid, zp->z_gid);
	return (error);
}

/*
 * common code for setting ACLs.
 *
 * This function is called from zfs_mode_update, zfs_perm_init, and zfs_setacl.
 * zfs_setacl passes a non-NULL inherit pointer (ihp) to indicate that it's
 * already checked the acl and knows whether to inherit.
 */
int
zfs_aclset_common(znode_t *zp, zfs_acl_t *aclp, cred_t *cr, dmu_tx_t *tx)
{
	int			error;
	zfsvfs_t		*zfsvfs = zp->z_zfsvfs;
	dmu_object_type_t	otype;
	zfs_acl_locator_cb_t	locate = { 0 };
	uint64_t		mode;
	sa_bulk_attr_t		bulk[6];
	uint64_t		ctime[2];
	int			count = 0;
	zfs_acl_phys_t		acl_phys;

	if (ZTOV(zp) != NULL && zp->z_zfsvfs->z_replay == B_FALSE) {
		ASSERT_VOP_IN_SEQC(ZTOV(zp));
	}

	mode = zp->z_mode;

	mode = zfs_mode_compute(mode, aclp, &zp->z_pflags,
	    zp->z_uid, zp->z_gid);

	zp->z_mode = mode;
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_MODE(zfsvfs), NULL,
	    &mode, sizeof (mode));
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_FLAGS(zfsvfs), NULL,
	    &zp->z_pflags, sizeof (zp->z_pflags));
	SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_CTIME(zfsvfs), NULL,
	    &ctime, sizeof (ctime));

	if (zp->z_acl_cached) {
		zfs_acl_free(zp->z_acl_cached);
		zp->z_acl_cached = NULL;
	}
	atomic_store_64(&zp->z_acl_gen, zfs_acl_gen_new());

	/*
	 * Upgrade needed?
	 */
	if (!zfsvfs->z_use_fuids) {
		otype = DMU_OT_OLDACL;
	} else {
		if ((aclp->z_version == ZFS_ACL_VERSION_INITIAL) &&
		    (zfsvfs->z_version >= ZPL_VERSION_FUID))
			zfs_acl_xform(zp, aclp, cr);
		ASSERT3U(aclp->z_version, >=, ZFS_ACL_VERSION_FUID);
		otype = DMU_OT_ACL;
	}

	/*
	 * Arrgh, we have to handle old on disk format
	 * as well as newer (preferred) SA format.
	 */

	if (zp->z_is_sa) { /* the easy case, just update the ACL attribute */
		locate.cb_aclp = aclp;
		SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_DACL_ACES(zfsvfs),
		    zfs_acl_data_locator, &locate, aclp->z_acl_bytes);
		SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_DACL_COUNT(zfsvfs),
		    NULL, &aclp->z_acl_count, sizeof (uint64_t));
	} else { /* Painful legacy way */
		zfs_acl_node_t *aclnode;
		uint64_t off = 0;
		uint64_t aoid;

		if ((error = sa_lookup(zp->z_sa_hdl, SA_ZPL_ZNODE_ACL(zfsvfs),
		    &acl_phys, sizeof (acl_phys))) != 0)
			return (error);

		aoid = acl_phys.z_acl_extern_obj;

		if (aclp->z_acl_bytes > ZFS_ACE_SPACE) {
			/*
			 * If ACL was previously external and we are now
			 * converting to new ACL format then release old
			 * ACL object and create a new one.
			 */
			if (aoid &&
			    aclp->z_version != acl_phys.z_acl_version) {
				error = dmu_object_free(zfsvfs->z_os, aoid, tx);
				if (error)
					return (error);
				aoid = 0;
			}
			if (aoid == 0) {
				aoid = dmu_object_alloc(zfsvfs->z_os,
				    otype, aclp->z_acl_bytes,
				    otype == DMU_OT_ACL ?
				    DMU_OT_SYSACL : DMU_OT_NONE,
				    otype == DMU_OT_ACL ?
				    DN_OLD_MAX_BONUSLEN : 0, tx);
			} else {
				(void) dmu_object_set_blocksize(zfsvfs->z_os,
				    aoid, aclp->z_acl_bytes, 0, tx);
			}
			acl_phys.z_acl_extern_obj = aoid;
			for (aclnode = list_head(&aclp->z_acl); aclnode;
			    aclnode = list_next(&aclp->z_acl, aclnode)) {
				if (aclnode->z_ace_count == 0)
					continue;
				dmu_write(zfsvfs->z_os, aoid, off,
				    aclnode->z_size, aclnode->z_acldata, tx,
				    DMU_READ_NO_PREFETCH);
				off += aclnode->z_size;
			}
		} else {
			void *start = acl_phys.z_ace_data;
			/*
			 * Migrating back embedded?
			 */
			if (acl_phys.z_acl_extern_obj) {
				error = dmu_object_free(zfsvfs->z_os,
				    acl_phys.z_acl_extern_obj, tx);
				if (error)
					return (error);
				acl_phys.z_acl_extern_obj = 0;
			}

			for (aclnode = list_head(&aclp->z_acl); aclnode;
			    aclnode = list_next(&aclp->z_acl, aclnode)) {
				if (aclnode->z_ace_count == 0)
					continue;
				memcpy(start, aclnode->z_acldata,
				    aclnode->z_size);
				start = (caddr_t)start + aclnode->z_size;
			}
		}
		/*
		 * If Old version then swap count/bytes to match old
		 * layout of znode_acl_phys_t.
		 */
		if (aclp->z_version == ZFS_ACL_VERSION_INITIAL) {
			acl_phys.z_acl_size = aclp->z_acl_count;
			acl_phys.z_acl_count = aclp->z_acl_bytes;
		} else {
			acl_phys.z_acl_size = aclp->z_acl_bytes;
			acl_phys.z_acl_count = aclp->z_acl_count;
		}
		acl_phys.z_acl_version = aclp->z_version;

		SA_ADD_BULK_ATTR(bulk, count, SA_ZPL_ZNODE_ACL(zfsvfs), NULL,
		    &acl_phys, sizeof (acl_phys));
	}

	/*
	 * Replace ACL wide bits, but first clear them.
	 */
	zp->z_pflags &= ~ZFS_ACL_WIDE_FLAGS;

	zp->z_pflags |= aclp->z_hints;

	if (ace_trivial_common(aclp, 0, zfs_ace_walk) == 0)
		zp->z_pflags |= ZFS_ACL_TRIVIAL;

	zfs_tstamp_update_setup(zp, STATE_CHANGED, NULL, ctime);
	ZFS_PERSIST_SEQ(zp, bulk, count);
	ASSERT3S(count, <=, ARRAY_SIZE(bulk));
	return (sa_bulk_update(zp->z_sa_hdl, bulk, count, tx));
}

static void
zfs_acl_chmod(vtype_t vtype, uint64_t mode, boolean_t split, boolean_t trim,
    zfs_acl_t *aclp)
{
	void		*acep = NULL;
	uint64_t	who;
	int		new_count, new_bytes;
	int		ace_size;
	int 		entry_type;
	uint16_t	iflags, type;
	uint32_t	access_mask;
	zfs_acl_node_t	*newnode;
	size_t 		abstract_size = aclp->z_ops->ace_abstract_size();
	void 		*zacep;
	boolean_t	isdir;
	trivial_acl_t	masks;

	new_count = new_bytes = 0;

	isdir = (vtype == VDIR);

	acl_trivial_access_masks((mode_t)mode, isdir, &masks);

	newnode = zfs_acl_node_alloc((abstract_size * 6) + aclp->z_acl_bytes);

	zacep = newnode->z_acldata;
	if (masks.allow0) {
		zfs_set_ace(aclp, zacep, masks.allow0, ALLOW, -1, ACE_OWNER);
		zacep = (void *)((uintptr_t)zacep + abstract_size);
		new_count++;
		new_bytes += abstract_size;
	}
	if (masks.deny1) {
		zfs_set_ace(aclp, zacep, masks.deny1, DENY, -1, ACE_OWNER);
		zacep = (void *)((uintptr_t)zacep + abstract_size);
		new_count++;
		new_bytes += abstract_size;
	}
	if (masks.deny2) {
		zfs_set_ace(aclp, zacep, masks.deny2, DENY, -1, OWNING_GROUP);
		zacep = (void *)((uintptr_t)zacep + abstract_size);
		new_count++;
		new_bytes += abstract_size;
	}

	while ((acep = zfs_acl_next_ace(aclp, acep, &who, &access_mask,
	    &iflags, &type))) {
		entry_type = (iflags & ACE_TYPE_FLAGS);
		/*
		 * ACEs used to represent the file mode may be divided
		 * into an equivalent pair of inherit-only and regular
		 * ACEs, if they are inheritable.
		 * Skip regular ACEs, which are replaced by the new mode.
		 */
		if (split && (entry_type == ACE_OWNER ||
		    entry_type == OWNING_GROUP ||
		    entry_type == ACE_EVERYONE)) {
			if (!isdir || !(iflags &
			    (ACE_FILE_INHERIT_ACE|ACE_DIRECTORY_INHERIT_ACE)))
				continue;
			/*
			 * We preserve owner@, group@, or @everyone
			 * permissions, if they are inheritable, by
			 * copying them to inherit_only ACEs. This
			 * prevents inheritable permissions from being
			 * altered along with the file mode.
			 */
			iflags |= ACE_INHERIT_ONLY_ACE;
		}

		/*
		 * If this ACL has any inheritable ACEs, mark that in
		 * the hints (which are later masked into the pflags)
		 * so create knows to do inheritance.
		 */
		if (isdir && (iflags &
		    (ACE_FILE_INHERIT_ACE|ACE_DIRECTORY_INHERIT_ACE)))
			aclp->z_hints |= ZFS_INHERIT_ACE;

		if ((type != ALLOW && type != DENY) ||
		    (iflags & ACE_INHERIT_ONLY_ACE)) {
			switch (type) {
			case ACE_ACCESS_ALLOWED_OBJECT_ACE_TYPE:
			case ACE_ACCESS_DENIED_OBJECT_ACE_TYPE:
			case ACE_SYSTEM_AUDIT_OBJECT_ACE_TYPE:
			case ACE_SYSTEM_ALARM_OBJECT_ACE_TYPE:
				aclp->z_hints |= ZFS_ACL_OBJ_ACE;
				break;
			}
		} else {
			/*
			 * Limit permissions granted by ACEs to be no greater
			 * than permissions of the requested group mode.
			 * Applies when the "aclmode" property is set to
			 * "groupmask".
			 */
			if ((type == ALLOW) && trim)
				access_mask &= masks.group;
		}
		zfs_set_ace(aclp, zacep, access_mask, type, who, iflags);
		ace_size = aclp->z_ops->ace_size(acep);
		zacep = (void *)((uintptr_t)zacep + ace_size);
		new_count++;
		new_bytes += ace_size;
	}
	zfs_set_ace(aclp, zacep, masks.owner, ALLOW, -1, ACE_OWNER);
	zacep = (void *)((uintptr_t)zacep + abstract_size);
	zfs_set_ace(aclp, zacep, masks.group, ALLOW, -1, OWNING_GROUP);
	zacep = (void *)((uintptr_t)zacep + abstract_size);
	zfs_set_ace(aclp, zacep, masks.everyone, ALLOW, -1, ACE_EVERYONE);

	new_count += 3;
	new_bytes += abstract_size * 3;
	zfs_acl_release_nodes(aclp);
	aclp->z_acl_count = new_count;
	aclp->z_acl_bytes = new_bytes;
	newnode->z_ace_count = new_count;
	newnode->z_size = new_bytes;
	list_insert_tail(&aclp->z_acl, newnode);
}

int
zfs_acl_chmod_setattr(znode_t *zp, zfs_acl_t **aclp, uint64_t mode)
{
	int error = 0;

	mutex_enter(&zp->z_acl_lock);
	if (zp->z_zfsvfs->z_replay == B_FALSE)
		ASSERT_VOP_ELOCKED(ZTOV(zp), __func__);
	if (zp->z_zfsvfs->z_acl_mode == ZFS_ACL_DISCARD)
		*aclp = zfs_acl_alloc(zfs_acl_version_zp(zp));
	else
		error = zfs_acl_node_read(zp, B_TRUE, aclp, B_TRUE);

	if (error == 0) {
		(*aclp)->z_hints = zp->z_pflags & V4_ACL_WIDE_FLAGS;
		zfs_acl_chmod(ZTOV(zp)->v_type, mode, B_TRUE,
		    (zp->z_zfsvfs->z_acl_mode == ZFS_ACL_GROUPMASK), *aclp);
	}
	mutex_exit(&zp->z_acl_lock);

	return (error);
}

/*
 * Should ACE be inherited?
 */
static int
zfs_ace_can_use(vtype_t vtype, uint16_t acep_flags)
{
	int	iflags = (acep_flags & 0xf);

	if ((vtype == VDIR) && (iflags & ACE_DIRECTORY_INHERIT_ACE))
		return (1);
	else if (iflags & ACE_FILE_INHERIT_ACE)
		return (!((vtype == VDIR) &&
		    (iflags & ACE_NO_PROPAGATE_INHERIT_ACE)));
	return (0);
}

/*
 * inherit inheritable ACEs from parent
 */
static zfs_acl_t *
zfs_acl_inherit(zfsvfs_t *zfsvfs, vtype_t vtype, zfs_acl_t *paclp,
    uint64_t mode, boolean_t *need_chmod)
{
	void		*pacep = NULL;
	void		*acep;
	zfs_acl_node_t  *aclnode;
	zfs_acl_t	*aclp = NULL;
	uint64_t	who;
	uint32_t	access_mask;
	uint16_t	iflags, newflags, type;
	size_t		ace_size;
	void		*data1, *data2;
	size_t		data1sz, data2sz;
	uint_t		aclinherit;
	boolean_t	isdir = (vtype == VDIR);
	boolean_t	isreg = (vtype == VREG);

	*need_chmod = B_TRUE;

	aclp = zfs_acl_alloc(paclp->z_version);
	aclinherit = zfsvfs->z_acl_inherit;
	if (aclinherit == ZFS_ACL_DISCARD || vtype == VLNK)
		return (aclp);

	while ((pacep = zfs_acl_next_ace(paclp, pacep, &who,
	    &access_mask, &iflags, &type))) {

		/*
		 * don't inherit bogus ACEs
		 */
		if (!zfs_acl_valid_ace_type(type, iflags))
			continue;

		/*
		 * Check if ACE is inheritable by this vnode
		 */
		if ((aclinherit == ZFS_ACL_NOALLOW && type == ALLOW) ||
		    !zfs_ace_can_use(vtype, iflags))
			continue;

		/*
		 * If owner@, group@, or everyone@ inheritable
		 * then zfs_acl_chmod() isn't needed.
		 */
		if ((aclinherit == ZFS_ACL_PASSTHROUGH ||
		    aclinherit == ZFS_ACL_PASSTHROUGH_X) &&
		    ((iflags & (ACE_OWNER|ACE_EVERYONE)) ||
		    ((iflags & OWNING_GROUP) == OWNING_GROUP)) &&
		    (isreg || (isdir && (iflags & ACE_DIRECTORY_INHERIT_ACE))))
			*need_chmod = B_FALSE;

		/*
		 * Strip inherited execute permission from file if
		 * not in mode
		 */
		if (aclinherit == ZFS_ACL_PASSTHROUGH_X && type == ALLOW &&
		    !isdir && ((mode & (S_IXUSR|S_IXGRP|S_IXOTH)) == 0)) {
			access_mask &= ~ACE_EXECUTE;
		}

		/*
		 * Strip write_acl and write_owner from permissions
		 * when inheriting an ACE
		 */
		if (aclinherit == ZFS_ACL_RESTRICTED && type == ALLOW) {
			access_mask &= ~RESTRICTED_CLEAR;
		}

		ace_size = aclp->z_ops->ace_size(pacep);
		aclnode = zfs_acl_node_alloc(ace_size);
		list_insert_tail(&aclp->z_acl, aclnode);
		acep = aclnode->z_acldata;

		zfs_set_ace(aclp, acep, access_mask, type,
		    who, iflags|ACE_INHERITED_ACE);

		/*
		 * Copy special opaque data if any
		 */
		if ((data1sz = paclp->z_ops->ace_data(pacep, &data1)) != 0) {
			data2sz = aclp->z_ops->ace_data(acep, &data2);
			VERIFY3U(data2sz, ==, data1sz);
			memcpy(data2, data1, data2sz);
		}

		aclp->z_acl_count++;
		aclnode->z_ace_count++;
		aclp->z_acl_bytes += aclnode->z_size;
		newflags = aclp->z_ops->ace_flags_get(acep);

		/*
		 * If ACE is not to be inherited further, or if the vnode is
		 * not a directory, remove all inheritance flags
		 */
		if (!isdir || (iflags & ACE_NO_PROPAGATE_INHERIT_ACE)) {
			newflags &= ~ALL_INHERIT;
			aclp->z_ops->ace_flags_set(acep,
			    newflags|ACE_INHERITED_ACE);
			continue;
		}

		/*
		 * This directory has an inheritable ACE
		 */
		aclp->z_hints |= ZFS_INHERIT_ACE;

		/*
		 * If only FILE_INHERIT is set then turn on
		 * inherit_only
		 */
		if ((iflags & (ACE_FILE_INHERIT_ACE |
		    ACE_DIRECTORY_INHERIT_ACE)) == ACE_FILE_INHERIT_ACE) {
			newflags |= ACE_INHERIT_ONLY_ACE;
			aclp->z_ops->ace_flags_set(acep,
			    newflags|ACE_INHERITED_ACE);
		} else {
			newflags &= ~ACE_INHERIT_ONLY_ACE;
			aclp->z_ops->ace_flags_set(acep,
			    newflags|ACE_INHERITED_ACE);
		}
	}
	if (zfsvfs->z_acl_mode == ZFS_ACL_RESTRICTED &&
	    aclp->z_acl_count != 0) {
		*need_chmod = B_FALSE;
	}

	return (aclp);
}

/*
 * Under aclscope=directory a new directory takes its parent's ACL as it
 * is, as SAFSS_MakeDir() copies the parent's access list
 * (src/viced/afsfileprocs.c); neither the mode nor aclinherit shapes it.
 */
static zfs_acl_t *
zfs_acl_dirscope_copy(zfs_acl_t *paclp)
{
	zfs_acl_t	*aclp = zfs_acl_alloc(paclp->z_version);
	zfs_acl_node_t	*pnode, *node;
	void		*acep = NULL;
	uint64_t	who;
	uint32_t	mask;
	uint16_t	iflags, type;

	for (pnode = list_head(&paclp->z_acl); pnode != NULL;
	    pnode = list_next(&paclp->z_acl, pnode)) {
		node = zfs_acl_node_alloc(pnode->z_size);
		memcpy(node->z_acldata, pnode->z_acldata, pnode->z_size);
		node->z_ace_count = pnode->z_ace_count;
		list_insert_tail(&aclp->z_acl, node);
		aclp->z_acl_count += pnode->z_ace_count;
		aclp->z_acl_bytes += pnode->z_size;
	}
	/*
	 * paclp was read from disk and carries no hints, so work them out
	 * from the entries, as zfs_ace_valid() does for an ACL that is set.
	 */
	while ((acep = zfs_acl_next_ace(aclp, acep, &who, &mask, &iflags,
	    &type)) != NULL) {
		if (iflags & (ACE_FILE_INHERIT_ACE | ACE_DIRECTORY_INHERIT_ACE))
			aclp->z_hints |= ZFS_INHERIT_ACE;
		switch (type) {
		case ACE_ACCESS_ALLOWED_OBJECT_ACE_TYPE:
		case ACE_ACCESS_DENIED_OBJECT_ACE_TYPE:
		case ACE_SYSTEM_AUDIT_OBJECT_ACE_TYPE:
		case ACE_SYSTEM_ALARM_OBJECT_ACE_TYPE:
			aclp->z_hints |= ZFS_ACL_OBJ_ACE;
			break;
		}
	}
	if (ace_trivial_common(aclp, 0, zfs_ace_walk) == 0)
		aclp->z_hints |= ZFS_ACL_TRIVIAL;
	return (aclp);
}

static void zfs_afslock_inherit(znode_t *, zfs_acl_ids_t *);

/*
 * Create file system object initial permissions
 * including inheritable ACEs.
 * Also, create FUIDs for owner and group.
 */
int
zfs_acl_ids_create(znode_t *dzp, int flag, vattr_t *vap, cred_t *cr,
    vsecattr_t *vsecp, zfs_acl_ids_t *acl_ids)
{
	int		error;
	zfsvfs_t	*zfsvfs = dzp->z_zfsvfs;
	zfs_acl_t	*paclp;
	gid_t		gid;
	boolean_t	need_chmod = B_TRUE;
	boolean_t	trim = B_FALSE;
	boolean_t	inherited = B_FALSE;

	if ((flag & IS_ROOT_NODE) == 0) {
		if (zfsvfs->z_replay == B_FALSE)
			ASSERT_VOP_ELOCKED(ZTOV(dzp), __func__);
	} else
		ASSERT0P(dzp->z_vnode);
	memset(acl_ids, 0, sizeof (zfs_acl_ids_t));
	acl_ids->z_mode = MAKEIMODE(vap->va_type, vap->va_mode);

	if (vsecp)
		if ((error = zfs_vsec_2_aclp(zfsvfs, vap->va_type, vsecp, cr,
		    &acl_ids->z_fuidp, &acl_ids->z_aclp)) != 0)
			return (error);
	/*
	 * Determine uid and gid.
	 */
	if ((flag & IS_ROOT_NODE) || zfsvfs->z_replay ||
	    ((flag & IS_XATTR) && (vap->va_type == VDIR))) {
		acl_ids->z_fuid = zfs_fuid_create(zfsvfs,
		    (uint64_t)vap->va_uid, cr,
		    ZFS_OWNER, &acl_ids->z_fuidp);
		acl_ids->z_fgid = zfs_fuid_create(zfsvfs,
		    (uint64_t)vap->va_gid, cr,
		    ZFS_GROUP, &acl_ids->z_fuidp);
		gid = vap->va_gid;
	} else {
		uid_t id = crgetuid(cr);
		if (IS_EPHEMERAL(id))
			id = UID_NOBODY;
		acl_ids->z_fuid = (uint64_t)id;
		acl_ids->z_fgid = 0;
		if (vap->va_mask & AT_GID)  {
			acl_ids->z_fgid = zfs_fuid_create(zfsvfs,
			    (uint64_t)vap->va_gid,
			    cr, ZFS_GROUP, &acl_ids->z_fuidp);
			gid = vap->va_gid;
			if (acl_ids->z_fgid != dzp->z_gid &&
			    !groupmember(vap->va_gid, cr) &&
			    secpolicy_vnode_create_gid(cr) != 0)
				acl_ids->z_fgid = 0;
		}
		if (acl_ids->z_fgid == 0) {
			const char	*domain;
			uint32_t	rid;

			acl_ids->z_fgid = dzp->z_gid;
			gid = zfs_fuid_map_id(zfsvfs, acl_ids->z_fgid,
			    cr, ZFS_GROUP);

			if (zfsvfs->z_use_fuids &&
			    IS_EPHEMERAL(acl_ids->z_fgid)) {
				domain =
				    zfs_fuid_idx_domain(&zfsvfs->z_fuid_idx,
				    FUID_INDEX(acl_ids->z_fgid));
				rid = FUID_RID(acl_ids->z_fgid);
				zfs_fuid_node_add(&acl_ids->z_fuidp,
				    domain, rid, FUID_INDEX(acl_ids->z_fgid),
				    acl_ids->z_fgid, ZFS_GROUP);
			}
		}
	}

	/*
	 * If we're creating a directory, and the parent directory has the
	 * set-GID bit set, set in on the new directory.
	 * Otherwise, if the user is neither privileged nor a member of the
	 * file's new group, clear the file's set-GID bit.
	 */

	if (!(flag & IS_ROOT_NODE) && (dzp->z_mode & S_ISGID) &&
	    (vap->va_type == VDIR)) {
		acl_ids->z_mode |= S_ISGID;
	} else {
		if ((acl_ids->z_mode & S_ISGID) &&
		    secpolicy_vnode_setids_setgids(ZTOV(dzp), cr, gid) != 0)
			acl_ids->z_mode &= ~S_ISGID;
	}

	if (acl_ids->z_aclp == NULL && vap->va_type == VDIR &&
	    !(flag & (IS_ROOT_NODE | IS_XATTR)) &&
	    !(dzp->z_pflags & ZFS_XATTR) &&
	    dzp->z_zfsvfs->z_acl_scope == ZFS_ACLSCOPE_DIRECTORY) {
		zfs_acl_t *daclp;

		mutex_enter(&dzp->z_acl_lock);
		VERIFY0(zfs_acl_node_read(dzp, B_TRUE, &daclp, B_FALSE));
		acl_ids->z_aclp = zfs_acl_dirscope_copy(daclp);
		mutex_exit(&dzp->z_acl_lock);
		zfs_afslock_inherit(dzp, acl_ids);
	}

	if (acl_ids->z_aclp == NULL) {
		mutex_enter(&dzp->z_acl_lock);
		if (!(flag & IS_ROOT_NODE) &&
		    (dzp->z_pflags & ZFS_INHERIT_ACE) &&
		    !(dzp->z_pflags & ZFS_XATTR)) {
			VERIFY0(zfs_acl_node_read(dzp, B_TRUE,
			    &paclp, B_FALSE));
			acl_ids->z_aclp = zfs_acl_inherit(zfsvfs,
			    vap->va_type, paclp, acl_ids->z_mode, &need_chmod);
			inherited = B_TRUE;
		} else {
			acl_ids->z_aclp =
			    zfs_acl_alloc(zfs_acl_version_zp(dzp));
			acl_ids->z_aclp->z_hints |= ZFS_ACL_TRIVIAL;
		}
		mutex_exit(&dzp->z_acl_lock);

		if (need_chmod) {
			if (vap->va_type == VDIR)
				acl_ids->z_aclp->z_hints |=
				    ZFS_ACL_AUTO_INHERIT;

			if (zfsvfs->z_acl_mode == ZFS_ACL_GROUPMASK &&
			    zfsvfs->z_acl_inherit != ZFS_ACL_PASSTHROUGH &&
			    zfsvfs->z_acl_inherit != ZFS_ACL_PASSTHROUGH_X)
				trim = B_TRUE;
			zfs_acl_chmod(vap->va_type, acl_ids->z_mode, B_FALSE,
			    trim, acl_ids->z_aclp);
		}
	}

	if (inherited || vsecp) {
		acl_ids->z_mode = zfs_mode_compute(acl_ids->z_mode,
		    acl_ids->z_aclp, &acl_ids->z_aclp->z_hints,
		    acl_ids->z_fuid, acl_ids->z_fgid);
		if (ace_trivial_common(acl_ids->z_aclp, 0, zfs_ace_walk) == 0)
			acl_ids->z_aclp->z_hints |= ZFS_ACL_TRIVIAL;
	}

	return (0);
}

/*
 * Free ACL and fuid_infop, but not the acl_ids structure
 */
void
zfs_acl_ids_free(zfs_acl_ids_t *acl_ids)
{
	if (acl_ids->z_aclp)
		zfs_acl_free(acl_ids->z_aclp);
	if (acl_ids->z_fuidp)
		zfs_fuid_info_free(acl_ids->z_fuidp);
	if (acl_ids->z_afslock)
		kmem_free(acl_ids->z_afslock,
		    acl_ids->z_afslock_cnt * sizeof (uint64_t));
	acl_ids->z_aclp = NULL;
	acl_ids->z_fuidp = NULL;
	acl_ids->z_afslock = NULL;
	acl_ids->z_afslock_cnt = 0;
}

boolean_t
zfs_acl_ids_overquota(zfsvfs_t *zv, zfs_acl_ids_t *acl_ids, uint64_t projid)
{
	return (zfs_id_overquota(zv, DMU_USERUSED_OBJECT, acl_ids->z_fuid) ||
	    zfs_id_overquota(zv, DMU_GROUPUSED_OBJECT, acl_ids->z_fgid) ||
	    (projid != ZFS_DEFAULT_PROJID && projid != ZFS_INVALID_PROJID &&
	    zfs_id_overquota(zv, DMU_PROJECTUSED_OBJECT, projid)));
}

/*
 * Retrieve a file's ACL
 */
int
zfs_getacl(znode_t *zp, vsecattr_t *vsecp, boolean_t skipaclchk, cred_t *cr)
{
	zfs_acl_t	*aclp;
	zfs_acl_t	*daclp = NULL;
	zfs_acl_t	*viewp = NULL;
	boolean_t	freeit = B_FALSE;
	ulong_t		mask;
	int		error;
	int 		count = 0;
	int		largeace = 0;

	mask = vsecp->vsa_mask & (VSA_ACE | VSA_ACECNT |
	    VSA_ACE_ACLFLAGS | VSA_ACE_ALLTYPES);

	if (mask == 0)
		return (SET_ERROR(ENOSYS));

	if ((error = zfs_zaccess(zp, ACE_READ_ACL, 0, skipaclchk, cr)))
		return (error);

	if (zp->z_zfsvfs->z_acl_scope == ZFS_ACLSCOPE_DIRECTORY &&
	    ZTOV(zp)->v_type != VDIR) {
		if ((error = zfs_acl_dirscope(zp, &daclp, &freeit)) != 0)
			return (error);
	} else {
		mutex_enter(&zp->z_acl_lock);
	}

	if (zp->z_zfsvfs->z_replay == B_FALSE)
		ASSERT_VOP_LOCKED(ZTOV(zp), __func__);
	if (daclp != NULL)
		aclp = daclp;
	else if ((error = zfs_acl_node_read(zp, B_TRUE, &aclp,
	    B_FALSE)) != 0) {
		mutex_exit(&zp->z_acl_lock);
		return (error);
	}
	if (zp->z_zfsvfs->z_acl_scope == ZFS_ACLSCOPE_DIRECTORY &&
	    (viewp = zfs_acl_dirscope_view(aclp, ZTOV(zp)->v_type == VDIR,
	    zp->z_mode)) != NULL)
		aclp = viewp;

	/*
	 * Scan ACL to determine number of ACEs
	 */
	/*
	 * An ACL taken from the directory or made for the view may hold
	 * object ACEs the file's own flags know nothing of.
	 */
	if (((zp->z_pflags & ZFS_ACL_OBJ_ACE) || daclp != NULL ||
	    viewp != NULL) && !(mask & VSA_ACE_ALLTYPES)) {
		void *zacep = NULL;
		uint64_t who;
		uint32_t access_mask;
		uint16_t type, iflags;

		while ((zacep = zfs_acl_next_ace(aclp, zacep,
		    &who, &access_mask, &iflags, &type))) {
			switch (type) {
			case ACE_ACCESS_ALLOWED_OBJECT_ACE_TYPE:
			case ACE_ACCESS_DENIED_OBJECT_ACE_TYPE:
			case ACE_SYSTEM_AUDIT_OBJECT_ACE_TYPE:
			case ACE_SYSTEM_ALARM_OBJECT_ACE_TYPE:
				largeace++;
				continue;
			default:
				count++;
			}
		}
		vsecp->vsa_aclcnt = count;
	} else
		count = (int)aclp->z_acl_count;

	if (mask & VSA_ACECNT) {
		vsecp->vsa_aclcnt = count;
	}

	if (mask & VSA_ACE) {
		size_t aclsz;

		aclsz = count * sizeof (ace_t) +
		    sizeof (ace_object_t) * largeace;

		vsecp->vsa_aclentp = kmem_alloc(aclsz, KM_SLEEP);
		vsecp->vsa_aclentsz = aclsz;

		if (aclp->z_version == ZFS_ACL_VERSION_FUID)
			zfs_copy_fuid_2_ace(zp->z_zfsvfs, aclp, cr,
			    vsecp->vsa_aclentp, !(mask & VSA_ACE_ALLTYPES));
		else {
			zfs_acl_node_t *aclnode;
			void *start = vsecp->vsa_aclentp;

			for (aclnode = list_head(&aclp->z_acl); aclnode;
			    aclnode = list_next(&aclp->z_acl, aclnode)) {
				memcpy(start, aclnode->z_acldata,
				    aclnode->z_size);
				start = (caddr_t)start + aclnode->z_size;
			}
			ASSERT3U((caddr_t)start - (caddr_t)vsecp->vsa_aclentp,
			    ==, aclp->z_acl_bytes);
		}
	}
	if (mask & VSA_ACE_ACLFLAGS) {
		vsecp->vsa_aclflags = 0;
		if (zp->z_pflags & ZFS_ACL_DEFAULTED)
			vsecp->vsa_aclflags |= ACL_DEFAULTED;
		if (zp->z_pflags & ZFS_ACL_PROTECTED)
			vsecp->vsa_aclflags |= ACL_PROTECTED;
		if (zp->z_pflags & ZFS_ACL_AUTO_INHERIT)
			vsecp->vsa_aclflags |= ACL_AUTO_INHERIT;
	}

	mutex_exit(&zp->z_acl_lock);
	if (viewp != NULL)
		zfs_acl_free(viewp);
	if (freeit)
		zfs_acl_free(daclp);

	return (0);
}

int
zfs_vsec_2_aclp(zfsvfs_t *zfsvfs, umode_t obj_type,
    vsecattr_t *vsecp, cred_t *cr, zfs_fuid_info_t **fuidp, zfs_acl_t **zaclp)
{
	zfs_acl_t *aclp;
	zfs_acl_node_t *aclnode;
	int aclcnt = vsecp->vsa_aclcnt;
	int error;

	if (vsecp->vsa_aclcnt > MAX_ACL_ENTRIES || vsecp->vsa_aclcnt <= 0)
		return (SET_ERROR(EINVAL));

	aclp = zfs_acl_alloc(zfs_acl_version(zfsvfs->z_version));

	aclp->z_hints = 0;
	aclnode = zfs_acl_node_alloc(aclcnt * sizeof (zfs_object_ace_t));
	if (aclp->z_version == ZFS_ACL_VERSION_INITIAL) {
		if ((error = zfs_copy_ace_2_oldace(obj_type, aclp,
		    (ace_t *)vsecp->vsa_aclentp, aclnode->z_acldata,
		    aclcnt, &aclnode->z_size)) != 0) {
			zfs_acl_free(aclp);
			zfs_acl_node_free(aclnode);
			return (error);
		}
	} else {
		if ((error = zfs_copy_ace_2_fuid(zfsvfs, obj_type, aclp,
		    vsecp->vsa_aclentp, aclnode->z_acldata, aclcnt,
		    &aclnode->z_size, fuidp, cr)) != 0) {
			zfs_acl_free(aclp);
			zfs_acl_node_free(aclnode);
			return (error);
		}
	}
	aclp->z_acl_bytes = aclnode->z_size;
	aclnode->z_ace_count = aclcnt;
	aclp->z_acl_count = aclcnt;
	list_insert_head(&aclp->z_acl, aclnode);

	/*
	 * If flags are being set then add them to z_hints
	 */
	if (vsecp->vsa_mask & VSA_ACE_ACLFLAGS) {
		if (vsecp->vsa_aclflags & ACL_PROTECTED)
			aclp->z_hints |= ZFS_ACL_PROTECTED;
		if (vsecp->vsa_aclflags & ACL_DEFAULTED)
			aclp->z_hints |= ZFS_ACL_DEFAULTED;
		if (vsecp->vsa_aclflags & ACL_AUTO_INHERIT)
			aclp->z_hints |= ZFS_ACL_AUTO_INHERIT;
	}

	*zaclp = aclp;

	return (0);
}

/*
 * Set a file's ACL
 */
int
zfs_setacl(znode_t *zp, vsecattr_t *vsecp, boolean_t skipaclchk, cred_t *cr)
{
	zfsvfs_t	*zfsvfs = zp->z_zfsvfs;
	zilog_t		*zilog = zfsvfs->z_log;
	ulong_t		mask = vsecp->vsa_mask & (VSA_ACE | VSA_ACECNT);
	dmu_tx_t	*tx;
	int		error;
	zfs_acl_t	*aclp;
	zfs_fuid_info_t	*fuidp = NULL;
	boolean_t	fuid_dirtied;
	uint64_t	acl_obj;

	if (zp->z_zfsvfs->z_replay == B_FALSE)
		ASSERT_VOP_ELOCKED(ZTOV(zp), __func__);
	if (mask == 0)
		return (SET_ERROR(ENOSYS));

	if (zp->z_pflags & ZFS_IMMUTABLE)
		return (SET_ERROR(EPERM));

	/*
	 * Under aclscope=directory only a directory's ACL counts.  Say
	 * that the file system does not take one here, as cp -p and tar
	 * expect, rather than store an ACL that would decide nothing.
	 */
	if (zfsvfs->z_acl_scope == ZFS_ACLSCOPE_DIRECTORY &&
	    ZTOV(zp)->v_type != VDIR)
		return (SET_ERROR(EOPNOTSUPP));

	if ((error = zfs_zaccess(zp, ACE_WRITE_ACL, 0, skipaclchk, cr)))
		return (error);

	error = zfs_vsec_2_aclp(zfsvfs, ZTOV(zp)->v_type, vsecp, cr, &fuidp,
	    &aclp);
	if (error)
		return (error);

	/*
	 * If ACL wide flags aren't being set then preserve any
	 * existing flags.
	 */
	if (!(vsecp->vsa_mask & VSA_ACE_ACLFLAGS)) {
		aclp->z_hints |=
		    (zp->z_pflags & V4_ACL_WIDE_FLAGS);
	}
top:
	mutex_enter(&zp->z_acl_lock);

	tx = dmu_tx_create(zfsvfs->z_os);

	dmu_tx_hold_sa(tx, zp->z_sa_hdl, B_TRUE);

	fuid_dirtied = zfsvfs->z_fuid_dirty;
	if (fuid_dirtied)
		zfs_fuid_txhold(zfsvfs, tx);

	/*
	 * If old version and ACL won't fit in bonus and we aren't
	 * upgrading then take out necessary DMU holds
	 */

	if ((acl_obj = zfs_external_acl(zp)) != 0) {
		if (zfsvfs->z_version >= ZPL_VERSION_FUID &&
		    zfs_znode_acl_version(zp) <= ZFS_ACL_VERSION_INITIAL) {
			dmu_tx_hold_free(tx, acl_obj, 0,
			    DMU_OBJECT_END);
			dmu_tx_hold_write(tx, DMU_NEW_OBJECT, 0,
			    aclp->z_acl_bytes);
		} else {
			dmu_tx_hold_write(tx, acl_obj, 0, aclp->z_acl_bytes);
		}
	} else if (!zp->z_is_sa && aclp->z_acl_bytes > ZFS_ACE_SPACE) {
		dmu_tx_hold_write(tx, DMU_NEW_OBJECT, 0, aclp->z_acl_bytes);
	}

	zfs_sa_upgrade_txholds(tx, zp);
	error = dmu_tx_assign(tx, DMU_TX_NOWAIT);
	if (error) {
		mutex_exit(&zp->z_acl_lock);

		if (error == ERESTART) {
			dmu_tx_wait(tx);
			dmu_tx_abort(tx);
			goto top;
		}
		dmu_tx_abort(tx);
		zfs_acl_free(aclp);
		return (error);
	}

	error = zfs_aclset_common(zp, aclp, cr, tx);
	ASSERT0(error);
	ASSERT0P(zp->z_acl_cached);
	zp->z_acl_cached = aclp;
	atomic_store_64(&zp->z_acl_gen, zfs_acl_gen_new());

	if (fuid_dirtied)
		zfs_fuid_sync(zfsvfs, tx);

	zfs_log_acl(zilog, tx, zp, vsecp, fuidp);

	if (fuidp)
		zfs_fuid_info_free(fuidp);
	dmu_tx_commit(tx);
	mutex_exit(&zp->z_acl_lock);

	return (error);
}

/*
 * Check accesses of interest (AoI) against attributes of the dataset
 * such as read-only.  Returns zero if no AoI conflict with dataset
 * attributes, otherwise an appropriate errno is returned.
 */
static int
zfs_zaccess_dataset_check(znode_t *zp, uint32_t v4_mode)
{
	if ((v4_mode & WRITE_MASK) &&
	    (zp->z_zfsvfs->z_vfs->vfs_flag & VFS_RDONLY) &&
	    (!IS_DEVVP(ZTOV(zp)) || (v4_mode & WRITE_MASK_ATTRS))) {
		return (SET_ERROR(EROFS));
	}

	/*
	 * Intentionally allow ZFS_READONLY through here.
	 * See zfs_zaccess_common().
	 */
	if ((v4_mode & WRITE_MASK_DATA) &&
	    (zp->z_pflags & ZFS_IMMUTABLE)) {
		return (SET_ERROR(EPERM));
	}

	/*
	 * In FreeBSD we allow to modify directory's content is ZFS_NOUNLINK
	 * (sunlnk) is set. We just don't allow directory removal, which is
	 * handled in zfs_zaccess_delete().
	 */
	if ((v4_mode & ACE_DELETE) &&
	    (zp->z_pflags & ZFS_NOUNLINK)) {
		return (EPERM);
	}

	if (((v4_mode & (ACE_READ_DATA|ACE_EXECUTE)) &&
	    (zp->z_pflags & ZFS_AV_QUARANTINED))) {
		return (SET_ERROR(EACCES));
	}

	return (0);
}

/*
 * The walk of zfs_zaccess_aces_check() over an ACL the caller has read
 * and whose z_acl_lock it holds.  isdir says the ACL is a directory's
 * own, whose inherit-only entries do not apply to it.
 */
static int
zfs_zaccess_aces_walk(znode_t *zp, zfs_acl_t *aclp, boolean_t isdir,
    boolean_t dirscope, uid_t fowner, uid_t gowner, uint32_t *working_mode,
    boolean_t anyaccess, cred_t *cr)
{
	zfsvfs_t	*zfsvfs = zp->z_zfsvfs;
	uid_t		uid = crgetuid(cr);
	uint64_t 	who;
	uint16_t	type, iflags;
	uint16_t	entry_type;
	uint32_t	access_mask;
	uint32_t	deny_mask = 0;
	zfs_ace_hdr_t	*acep = NULL;
	boolean_t	checkit;

	while ((acep = zfs_acl_next_ace(aclp, acep, &who, &access_mask,
	    &iflags, &type))) {
		uint32_t mask_matched;

		if (!zfs_acl_valid_ace_type(type, iflags))
			continue;

		if (isdir && (iflags & ACE_INHERIT_ONLY_ACE))
			continue;

		/* Skip ACE if it does not affect any AoI */
		mask_matched = (access_mask & *working_mode);
		if (!mask_matched)
			continue;

		entry_type = (iflags & ACE_TYPE_FLAGS);

		checkit = B_FALSE;

		switch (entry_type) {
		case ACE_OWNER:
			if (!dirscope && uid == fowner)
				checkit = B_TRUE;
			break;
		case OWNING_GROUP:
			if (dirscope)
				break;
			who = gowner;
			zfs_fallthrough;
		case ACE_IDENTIFIER_GROUP:
			checkit = zfs_groupmember(zfsvfs, who, cr);
			break;
		case ACE_EVERYONE:
			checkit = B_TRUE;
			break;

		/* USER Entry */
		default:
			if (entry_type == 0) {
				uid_t newid;

				newid = zfs_fuid_map_id(zfsvfs, who, cr,
				    ZFS_ACE_USER);
				if (newid !=  UID_NOBODY &&
				    uid == newid)
					checkit = B_TRUE;
				break;
			} else {
				return (SET_ERROR(EIO));
			}
		}

		if (checkit) {
			if (type == DENY) {
				DTRACE_PROBE3(zfs__ace__denies,
				    znode_t *, zp,
				    zfs_ace_hdr_t *, acep,
				    uint32_t, mask_matched);
				deny_mask |= mask_matched;
			} else {
				DTRACE_PROBE3(zfs__ace__allows,
				    znode_t *, zp,
				    zfs_ace_hdr_t *, acep,
				    uint32_t, mask_matched);
				if (anyaccess)
					return (0);
			}
			*working_mode &= ~mask_matched;
		}

		/* Are we done? */
		if (*working_mode == 0)
			break;
	}


	/* Put the found 'denies' back on the working mode */
	if (deny_mask) {
		*working_mode |= deny_mask;
		return (SET_ERROR(EACCES));
	} else if (*working_mode) {
		return (-1);
	}

	return (0);
}

/*
 * The primary usage of this function is to loop through all of the
 * ACEs in the znode, determining what accesses of interest (AoI) to
 * the caller are allowed or denied.  The AoI are expressed as bits in
 * the working_mode parameter.  As each ACE is processed, bits covered
 * by that ACE are removed from the working_mode.  This removal
 * facilitates two things.  The first is that when the working mode is
 * empty (= 0), we know we've looked at all the AoI. The second is
 * that the ACE interpretation rules don't allow a later ACE to undo
 * something granted or denied by an earlier ACE.  Removing the
 * discovered access or denial enforces this rule.  At the end of
 * processing the ACEs, all AoI that were found to be denied are
 * placed into the working_mode, giving the caller a mask of denied
 * accesses.  Returns:
 *	0		if all AoI granted
 *	EACCESS 	if the denied mask is non-zero
 *	other error	if abnormal failure (e.g., IO error)
 *
 * A secondary usage of the function is to determine if any of the
 * AoI are granted.  If an ACE grants any access in
 * the working_mode, we immediately short circuit out of the function.
 * This mode is chosen by setting anyaccess to B_TRUE.  The
 * working_mode is not a denied access mask upon exit if the function
 * is used in this manner.
 */
static int
zfs_zaccess_aces_check(znode_t *zp, uint32_t *working_mode,
    boolean_t anyaccess, cred_t *cr)
{
	zfsvfs_t	*zfsvfs = zp->z_zfsvfs;
	zfs_acl_t	*aclp;
	zfs_acl_t	*daclp = NULL;
	boolean_t	freeit = B_FALSE;
	int		error;
	boolean_t	dirscope;
	uid_t		gowner;
	uid_t		fowner;

	zfs_fuid_map_ids(zp, cr, &fowner, &gowner);

	/*
	 * Under aclscope=directory owner@ and group@ grant and deny
	 * nothing: who created an object does not change who may use it.
	 */
	dirscope = (zfsvfs->z_acl_scope == ZFS_ACLSCOPE_DIRECTORY);
	if (dirscope && ZTOV(zp)->v_type != VDIR) {
		if ((error = zfs_acl_dirscope(zp, &daclp, &freeit)) != 0)
			return (error);
	} else {
		mutex_enter(&zp->z_acl_lock);
	}

	if (zp->z_zfsvfs->z_replay == B_FALSE)
		ASSERT_VOP_LOCKED(ZTOV(zp), __func__);
	if (daclp != NULL) {
		aclp = daclp;
	} else {
		error = zfs_acl_node_read(zp, B_TRUE, &aclp, B_FALSE);
		if (error != 0) {
			mutex_exit(&zp->z_acl_lock);
			return (error);
		}
		ASSERT3P(zp->z_acl_cached, !=, NULL);
	}

	error = zfs_zaccess_aces_walk(zp, aclp, ZTOV(zp)->v_type == VDIR,
	    dirscope, fowner, gowner, working_mode, anyaccess, cr);
	mutex_exit(&zp->z_acl_lock);
	if (freeit)
		zfs_acl_free(daclp);
	return (error);
}

static int
zfs_zaccess_common(znode_t *zp, uint32_t v4_mode, uint32_t *working_mode,
    boolean_t *check_privs, boolean_t skipaclchk, cred_t *cr)
{
	zfsvfs_t *zfsvfs = zp->z_zfsvfs;
	int err;

	*working_mode = v4_mode;
	*check_privs = B_TRUE;

	/*
	 * Short circuit empty requests
	 */
	if (v4_mode == 0 || zfsvfs->z_replay) {
		*working_mode = 0;
		return (0);
	}

	if ((err = zfs_zaccess_dataset_check(zp, v4_mode)) != 0) {
		*check_privs = B_FALSE;
		return (err);
	}

	/*
	 * The caller requested that the ACL check be skipped.  This
	 * would only happen if the caller checked VOP_ACCESS() with a
	 * 32 bit ACE mask and already had the appropriate permissions.
	 */
	if (skipaclchk) {
		*working_mode = 0;
		return (0);
	}

	/*
	 * Note: ZFS_READONLY represents the "DOS R/O" attribute.
	 * When that flag is set, we should behave as if write access
	 * were not granted by anything in the ACL.  In particular:
	 * We _must_ allow writes after opening the file r/w, then
	 * setting the DOS R/O attribute, and writing some more.
	 * (Similar to how you can write after fchmod(fd, 0444).)
	 *
	 * Therefore ZFS_READONLY is ignored in the dataset check
	 * above, and checked here as if part of the ACL check.
	 * Also note: DOS R/O is ignored for directories.
	 */
	if ((v4_mode & WRITE_MASK_DATA) &&
	    (ZTOV(zp)->v_type != VDIR) &&
	    (zp->z_pflags & ZFS_READONLY)) {
		return (SET_ERROR(EPERM));
	}

	return (zfs_zaccess_aces_check(zp, working_mode, B_FALSE, cr));
}

static int
zfs_zaccess_append(znode_t *zp, uint32_t *working_mode, boolean_t *check_privs,
    cred_t *cr)
{
	if (*working_mode != ACE_WRITE_DATA)
		return (SET_ERROR(EACCES));

	return (zfs_zaccess_common(zp, ACE_APPEND_DATA, working_mode,
	    check_privs, B_FALSE, cr));
}

/*
 * Check if VEXEC is allowed.
 *
 * This routine is based on zfs_fastaccesschk_execute which has slowpath
 * calling zfs_zaccess. This would be incorrect on FreeBSD (see
 * zfs_freebsd_access for the difference). Thus this variant let's the
 * caller handle the slowpath (if necessary).
 *
 * On top of that we perform a lockless check for ZFS_NO_EXECS_DENIED.
 *
 * Safe access to znode_t is provided by the vnode lock.
 */
int
zfs_fastaccesschk_execute(znode_t *zdp, cred_t *cr)
{
	boolean_t is_attr;

	if (zdp->z_pflags & ZFS_AV_QUARANTINED)
		return (1);

	is_attr = ((zdp->z_pflags & ZFS_XATTR) &&
	    (ZTOV(zdp)->v_type == VDIR));
	if (is_attr)
		return (1);

	/*
	 * Under aclscope=directory a file's flags come from its own ACL,
	 * which does not decide; see zfs_zaccess_dirscope_mode().
	 */
	if (zdp->z_zfsvfs->z_acl_scope == ZFS_ACLSCOPE_DIRECTORY &&
	    ZTOV(zdp)->v_type != VDIR)
		return (1);

	if (zdp->z_pflags & ZFS_NO_EXECS_DENIED)
		return (0);

	return (1);
}


/*
 * Under aclscope=directory, may cr change the status of zp (the mode, the
 * file flags)?  As AFS's Check_PermissionRights() has it for a status
 * store (src/viced/afsfileprocs.c): a file takes the write right of its
 * directory, which aclscope=directory gives as write_attributes, and a
 * directory takes delete or insert on its own ACL, here delete_child, or
 * add_file or add_subdirectory.  The Admin Guide (HDRWQ580) asks for
 * delete, insert and lookup on a directory; this follows the source.
 */
int
zfs_zaccess_dirscope_status(znode_t *zp, boolean_t skipaclchk, cred_t *cr)
{
	int error;

	if (ZTOV(zp)->v_type != VDIR)
		return (zfs_zaccess(zp, ACE_WRITE_ATTRIBUTES, 0, skipaclchk,
		    cr));
	if ((error = zfs_zaccess(zp, ACE_DELETE_CHILD, 0, skipaclchk,
	    cr)) == 0 ||
	    (error = zfs_zaccess(zp, ACE_ADD_FILE, 0, skipaclchk, cr)) == 0)
		return (0);
	return (zfs_zaccess(zp, ACE_ADD_SUBDIRECTORY, 0, skipaclchk, cr));
}

/*
 * Under aclscope=directory, is cr the owner of the file zp, with
 * add_file (AFS's insert right) from the ACL of its directory?  AFS lets
 * such an owner past the checks on storing a status, and lets it take
 * either lock, so that the creator of a file can finish making it:
 * Check_PermissionRights() bypasses its protection checks for an owner
 * with PRSFS_INSERT, and HandleLocking() grants a lock the same way
 * (src/viced/afsfileprocs.c).  It does not reach the data: the cache
 * manager asks for the read or the write right for those.  The
 * privileges take no part here.  The directory's vnode is not locked,
 * as in zfs_acl_dirscope().
 */
static boolean_t
zfs_dirscope_owner_inserts(znode_t *zp, cred_t *cr)
{
	zfsvfs_t	*zfsvfs = zp->z_zfsvfs;
	znode_t		*dzp;
	zfs_acl_t	*aclp;
	uid_t		downer, dgowner;
	uint32_t	working_mode = ACE_ADD_FILE;
	int		error;

	if (zfsvfs->z_acl_scope != ZFS_ACLSCOPE_DIRECTORY ||
	    ZTOV(zp)->v_type == VDIR ||
	    zfs_fuid_map_id(zfsvfs, zp->z_uid, cr, ZFS_OWNER) != crgetuid(cr))
		return (B_FALSE);
	if (zfs_acl_dirscope_parent(zp, &dzp) != 0)
		return (B_FALSE);
	zfs_fuid_map_ids(dzp, cr, &downer, &dgowner);
	mutex_enter(&dzp->z_acl_lock);
	error = zfs_acl_node_read_impl(dzp, &aclp, B_FALSE);
	if (error == 0)
		error = zfs_zaccess_aces_walk(dzp, aclp, B_TRUE, B_TRUE,
		    downer, dgowner, &working_mode, B_FALSE, cr);
	mutex_exit(&dzp->z_acl_lock);
	vrele(ZTOV(dzp));
	return (error == 0);
}

/*
 * What the owner with insert holds on a file under aclscope=directory:
 * its status, to fetch and to store, and execution.  Executing takes
 * the read right otherwise (see zfs_zaccess()), which execread says was
 * asked for only on execution's behalf.
 */
#define	ZFS_DIRSCOPE_OWNERINS	(ACE_READ_ATTRIBUTES | \
	ACE_WRITE_ATTRIBUTES | ACE_EXECUTE | ACE_READ_ACL | ACE_SYNCHRONIZE)

static int
zfs_zaccess_dirscope_ownerins(znode_t *zp, uint32_t *working_mode,
    boolean_t execread, int error, cred_t *cr)
{
	uint32_t	allowed = ZFS_DIRSCOPE_OWNERINS;

	if (execread)
		allowed |= ACE_READ_DATA;
	if ((*working_mode & ~allowed) != 0 ||
	    !zfs_dirscope_owner_inserts(zp, cr))
		return (error);
	*working_mode = 0;
	return (0);
}

/*
 * Under aclscope=directory, may cr set the set-user-ID or set-group-ID
 * bit of zp?  AFS lets only system:administrators, and the owner with
 * insert, whose store skips the check, and refuses others with EACCES
 * (Check_PermissionRights(), src/viced/afsfileprocs.c).
 */
int
zfs_zaccess_dirscope_setid(znode_t *zp, cred_t *cr)
{
	if (zfs_dirscope_owner_inserts(zp, cr) ||
	    secpolicy_vnode_setdac_priv(ZTOV(zp), cr) == 0)
		return (0);
	return (SET_ERROR(EACCES));
}

#define	ZFS_AFSLOCK_SCOPE(zp)	\
	((zp)->z_zfsvfs->z_acl_scope == ZFS_ACLSCOPE_DIRECTORY && \
	ZTOV(zp)->v_type == VDIR)
#define	ZFS_AFSLOCK_ZACCESS(zp, mode, cr)	\
	zfs_zaccess((zp), (mode), 0, B_FALSE, (cr))
#define	ZFS_AFSLOCK_RELE(zp)	vrele(ZTOV(zp))

/*
 * AFS's lock right k (PRSFS_LOCK, src/libacl/prs_fs.h) under
 * aclscope=directory.  A directory keeps the users and groups it gives
 * k to in its ZPL_AFS_LOCK system attribute, one uint64 each, the type
 * in the high 32 bits and the id in the low.  It is kept apart from the
 * ACL so that NFSv4 clients neither see it nor drop it when they set the
 * ACL, and an implementation that does not know the attribute passes it
 * by, as it does any system attribute it has no name for.  It is set as
 * text through the zfs.afs_lock extended attribute of the system
 * namespace, with the rights that set the directory's ACL, and a new
 * directory takes it from its parent as it takes the ACL
 * (SAFSS_MakeDir(), src/viced/afsfileprocs.c).  Only a
 * read lock looks at it (HandleLocking(), src/viced/afsfileprocs.c).
 */
static int
zfs_afslock_read(znode_t *dzp, uint64_t **listp, int *cntp)
{
	zfsvfs_t	*zfsvfs = ZTOZSB(dzp);
	uint64_t	*list;
	int		size, error;

	ASSERT(MUTEX_HELD(&dzp->z_acl_lock));
	*listp = NULL;
	*cntp = 0;
	if (!zfsvfs->z_use_sa || !dzp->z_is_sa)
		return (0);
	error = sa_size(dzp->z_sa_hdl, SA_ZPL_AFS_LOCK(zfsvfs), &size);
	if (error == ENOENT)
		return (0);
	if (error != 0)
		return (error);
	if (size <= 0 || size % sizeof (uint64_t) != 0 ||
	    size > ZFS_AFSLOCK_MAX * sizeof (uint64_t))
		return (SET_ERROR(EIO));
	list = kmem_alloc(size, KM_SLEEP);
	if ((error = sa_lookup(dzp->z_sa_hdl, SA_ZPL_AFS_LOCK(zfsvfs), list,
	    size)) != 0) {
		kmem_free(list, size);
		return (error);
	}
	*listp = list;
	*cntp = size / sizeof (uint64_t);
	return (0);
}

/*
 * The k list of dzp, to give a new directory, or NULL.
 */
static void
zfs_afslock_inherit(znode_t *dzp, zfs_acl_ids_t *acl_ids)
{
	uint64_t	*list;
	int		cnt;

	mutex_enter(&dzp->z_acl_lock);
	if (zfs_afslock_read(dzp, &list, &cnt) == 0) {
		acl_ids->z_afslock = list;
		acl_ids->z_afslock_cnt = cnt;
	}
	mutex_exit(&dzp->z_acl_lock);
}

/*
 * Does the k list of the directory that decides for zp name cr?
 */
static boolean_t
zfs_afslock_held(znode_t *zp, cred_t *cr)
{
	zfsvfs_t	*zfsvfs = ZTOZSB(zp);
	znode_t		*dzp;
	uint64_t	*list;
	boolean_t	held = B_FALSE;
	int		cnt;

	if (zfs_acl_dirscope_parent(zp, &dzp) != 0)
		return (B_FALSE);
	mutex_enter(&dzp->z_acl_lock);
	if (zfs_afslock_read(dzp, &list, &cnt) != 0)
		cnt = 0;
	mutex_exit(&dzp->z_acl_lock);
	ZFS_AFSLOCK_RELE(dzp);
	for (int i = 0; i < cnt && !held; i++) {
		uint32_t id = ZFS_AFSLOCK_ID(list[i]);

		switch (ZFS_AFSLOCK_TYPE(list[i])) {
		case ZFS_AFSLOCK_USER:
			held = (crgetuid(cr) == id);
			break;
		case ZFS_AFSLOCK_GROUP:
			held = zfs_groupmember(zfsvfs, id, cr);
			break;
		case ZFS_AFSLOCK_EVERYONE:
			held = B_TRUE;
			break;
		}
	}
	if (list != NULL)
		kmem_free(list, cnt * sizeof (uint64_t));
	return (held);
}

/*
 * The k list of the directory zp as text, one "user:<uid>",
 * "group:<gid>" or "everyone@" a line.  *bufp is *lenp bytes, for the
 * caller to free, or NULL if the list is empty.
 */
int
zfs_afslock_get(znode_t *zp, char **bufp, size_t *lenp, cred_t *cr)
{
	zfsvfs_t	*zfsvfs = ZTOZSB(zp);
	uint64_t	*list;
	char		*buf, *p;
	size_t		len = 0;
	int		cnt, error;

	*bufp = NULL;
	*lenp = 0;
	if ((error = zfs_enter_verify_zp(zfsvfs, zp, FTAG)) != 0)
		return (error);
	if (!ZFS_AFSLOCK_SCOPE(zp)) {
		zfs_exit(zfsvfs, FTAG);
		return (SET_ERROR(ENOTSUP));
	}
	if ((error = ZFS_AFSLOCK_ZACCESS(zp, ACE_READ_ACL, cr)) != 0) {
		zfs_exit(zfsvfs, FTAG);
		return (error);
	}
	mutex_enter(&zp->z_acl_lock);
	error = zfs_afslock_read(zp, &list, &cnt);
	mutex_exit(&zp->z_acl_lock);
	zfs_exit(zfsvfs, FTAG);
	if (error != 0 || cnt == 0)
		return (error);

	/* "group:4294967295\n" is the longest line */
	buf = p = kmem_alloc(cnt * 18, KM_SLEEP);
	for (int i = 0; i < cnt; i++) {
		uint32_t id = ZFS_AFSLOCK_ID(list[i]);

		switch (ZFS_AFSLOCK_TYPE(list[i])) {
		case ZFS_AFSLOCK_USER:
			p += snprintf(p, 18, "user:%u\n", id);
			break;
		case ZFS_AFSLOCK_GROUP:
			p += snprintf(p, 18, "group:%u\n", id);
			break;
		case ZFS_AFSLOCK_EVERYONE:
			p += snprintf(p, 18, "everyone@\n");
			break;
		}
	}
	kmem_free(list, cnt * sizeof (uint64_t));
	len = p - buf;
	if (len != 0) {
		*bufp = kmem_alloc(len, KM_SLEEP);
		memcpy(*bufp, buf, len);
	}
	kmem_free(buf, cnt * 18);
	*lenp = len;
	return (0);
}

/*
 * Parse the text zfs_afslock_get() gives: entries apart by white space
 * or commas.  An id is decimal and below 2^31, as ids above it are
 * ephemeral FUIDs that name a different user or group on each import.
 */
static int
zfs_afslock_parse(const char *buf, size_t len, uint64_t *list, int *cntp)
{
	const char	*p = buf, *end = buf + len;
	int		cnt = 0;

	for (;;) {
		uint64_t type, id = 0;
		const char *q;

		while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' ||
		    *p == ','))
			p++;
		if (p == end || *p == '\0')
			break;
		for (q = p; q < end && *q != ' ' && *q != '\t' &&
		    *q != '\n' && *q != ',' && *q != '\0'; q++)
			;
		if (cnt == ZFS_AFSLOCK_MAX)
			return (SET_ERROR(E2BIG));
		if (q - p == 9 && strncmp(p, "everyone@", 9) == 0) {
			list[cnt++] = ZFS_AFSLOCK_ENTRY(ZFS_AFSLOCK_EVERYONE,
			    0);
			p = q;
			continue;
		}
		if (q - p > 5 && strncmp(p, "user:", 5) == 0) {
			type = ZFS_AFSLOCK_USER;
			p += 5;
		} else if (q - p > 6 && strncmp(p, "group:", 6) == 0) {
			type = ZFS_AFSLOCK_GROUP;
			p += 6;
		} else {
			return (SET_ERROR(EINVAL));
		}
		for (; p < q; p++) {
			if (*p < '0' || *p > '9')
				return (SET_ERROR(EINVAL));
			id = id * 10 + (*p - '0');
			if (id > INT32_MAX)
				return (SET_ERROR(EINVAL));
		}
		list[cnt++] = ZFS_AFSLOCK_ENTRY(type, id);
	}
	*cntp = cnt;
	return (0);
}

/*
 * Replace the k list of the directory zp with cnt entries of list, or
 * take it away when remove is set.  The change is not logged in the
 * ZIL, so a crash before the transaction group syncs loses it, as it
 * does a chmod on a dataset with sync=disabled.  Waiting for the sync
 * here would let anyone with the right to set an ACL force pool-wide
 * syncs at will.
 */
static int
zfs_afslock_update(znode_t *zp, uint64_t *list, int cnt, boolean_t remove,
    cred_t *cr)
{
	zfsvfs_t	*zfsvfs = ZTOZSB(zp);
	dmu_tx_t	*tx;
	int		size, error;

	if ((error = zfs_enter_verify_zp(zfsvfs, zp, FTAG)) != 0)
		return (error);
	/*
	 * Removing what is not there is ENOATTR, never EOPNOTSUPP:
	 * extattr_delete_vp() takes EOPNOTSUPP from VOP_DELETEEXTATTR()
	 * to mean "try VOP_SETEXTATTR() with no uio".
	 */
	if (!ZFS_AFSLOCK_SCOPE(zp) || !zfsvfs->z_use_sa || !zp->z_is_sa) {
		error = remove ? SET_ERROR(ENOATTR) : SET_ERROR(ENOTSUP);
		goto exit;
	}
	if (zp->z_pflags & ZFS_IMMUTABLE) {
		error = SET_ERROR(EPERM);
		goto exit;
	}
	if ((error = ZFS_AFSLOCK_ZACCESS(zp, ACE_WRITE_ACL, cr)) != 0)
		goto exit;
	if (cnt == 0 &&
	    sa_size(zp->z_sa_hdl, SA_ZPL_AFS_LOCK(zfsvfs), &size) != 0) {
		error = remove ? SET_ERROR(ENOATTR) : 0;
		goto exit;
	}

	tx = dmu_tx_create(zfsvfs->z_os);
	dmu_tx_hold_sa(tx, zp->z_sa_hdl, B_TRUE);
	if ((error = dmu_tx_assign(tx, DMU_TX_WAIT)) != 0) {
		dmu_tx_abort(tx);
		goto exit;
	}
	mutex_enter(&zp->z_acl_lock);
	if (cnt != 0) {
		error = sa_update(zp->z_sa_hdl, SA_ZPL_AFS_LOCK(zfsvfs), list,
		    cnt * sizeof (uint64_t), tx);
	} else if (sa_size(zp->z_sa_hdl, SA_ZPL_AFS_LOCK(zfsvfs),
	    &size) == 0) {
		error = sa_remove(zp->z_sa_hdl, SA_ZPL_AFS_LOCK(zfsvfs), tx);
	}
	mutex_exit(&zp->z_acl_lock);
	dmu_tx_commit(tx);
exit:
	zfs_exit(zfsvfs, FTAG);
	return (error);
}

/*
 * Replace the k list of the directory zp with what buf names; nothing
 * takes the list away.
 */
int
zfs_afslock_set(znode_t *zp, const char *buf, size_t len, cred_t *cr)
{
	uint64_t	*list;
	int		cnt = 0, error;

	if (len > ZFS_AFSLOCK_MAX * 18)
		return (SET_ERROR(E2BIG));
	list = kmem_alloc(ZFS_AFSLOCK_MAX * sizeof (uint64_t), KM_SLEEP);
	if ((error = zfs_afslock_parse(buf, len, list, &cnt)) == 0)
		error = zfs_afslock_update(zp, list, cnt, B_FALSE, cr);
	kmem_free(list, ZFS_AFSLOCK_MAX * sizeof (uint64_t));
	return (error);
}

/*
 * Take the k list of the directory zp away; ENOATTR if it has none.
 */
int
zfs_afslock_remove(znode_t *zp, cred_t *cr)
{
	return (zfs_afslock_update(zp, NULL, 0, B_TRUE, cr));
}

/*
 * Under aclscope=directory, may cr take a read lock (wrlock false) or a
 * write lock on zp?  As AFS's HandleLocking() has it
 * (src/viced/afsfileprocs.c, OpenAFS 1.4.5 and later): a read lock
 * takes the lock right or the write right, a write lock the write
 * right, and the owner with insert takes either.  The mode takes no
 * part, as HandleLocking() does not look at it.  The lock right k is
 * kept apart from the ACL; see zfs_afslock_read().  What is refused here
 * is left to the privilege checks.
 *
 * Called with zp's vnode locked.
 */
int
zfs_zaccess_dirscope_lock(znode_t *zp, boolean_t wrlock, cred_t *cr)
{
	zfsvfs_t	*zfsvfs = zp->z_zfsvfs;
	vnode_t		*vp = ZTOV(zp);
	uint32_t	working_mode;
	int		error;

	if (zfsvfs->z_acl_scope != ZFS_ACLSCOPE_DIRECTORY ||
	    vp->v_type == VDIR)
		return (0);

	working_mode = ACE_WRITE_DATA;
	error = zfs_zaccess_aces_check(zp, &working_mode, B_FALSE, cr);
	if (error != 0 && !wrlock && zfs_afslock_held(zp, cr))
		error = 0;
	if (error != 0 && zfs_dirscope_owner_inserts(zp, cr))
		error = 0;
	if (error == 0)
		return (0);
	return (secpolicy_vnode_access2(cr, vp, (uid_t)-1, 0,
	    wrlock ? VWRITE : VREAD));
}

/*
 * The rights AFS gives the owner of a volume on every directory in it,
 * whatever the ACL says, under aclscope=directory: lookup, as
 * Check_PermissionRights() grants a fetch to VolumeOwner(), and
 * administer, as it grants CHK_STOREACL (src/viced/afsfileprocs.c).
 * The lookup right is the set aclscope=directory maps l to on a
 * directory.  The owner of the dataset's root directory stands for the
 * owner of the volume.
 */
#define	ZFS_DIRSCOPE_VOLOWNER	(ACE_LIST_DIRECTORY | ACE_EXECUTE | \
	ACE_READ_ATTRIBUTES | ACE_READ_ACL | ACE_SYNCHRONIZE | ACE_WRITE_ACL)

static int
zfs_zaccess_dirscope_volowner(znode_t *zp, uint32_t *working_mode,
    int error, cred_t *cr)
{
	zfsvfs_t	*zfsvfs = zp->z_zfsvfs;
	znode_t		*rzp;
	uint64_t	uid;

	if (zfsvfs->z_acl_scope != ZFS_ACLSCOPE_DIRECTORY ||
	    ZTOV(zp)->v_type != VDIR ||
	    (*working_mode & ~ZFS_DIRSCOPE_VOLOWNER) != 0)
		return (error);
	if (zp->z_id == zfsvfs->z_root) {
		uid = zp->z_uid;
	} else {
		if (zfs_zget(zfsvfs, zfsvfs->z_root, &rzp) != 0)
			return (error);
		uid = rzp->z_uid;
		vrele(ZTOV(rzp));
	}
	if (zfs_fuid_map_id(zfsvfs, uid, cr, ZFS_OWNER) != crgetuid(cr))
		return (error);
	*working_mode = 0;
	return (0);
}

/*
 * Under aclscope=directory the owner bits of a file's mode restrict
 * what the ACL of its directory gives, for everyone, the owner too:
 * "If the first r mode bit is not set, no one (including the owner) can
 * read the file", and the same for w (Admin Guide, HDRWQ580), as the
 * cache manager's afs_AccessOK() masks the rights by the mode.  Execute
 * takes the x bit on top of read (afs_AccessOK(), and afs_permission()
 * in Linux's fs/afs/security.c).  The group and other bits and the mode
 * of a directory take no part.  What is refused here is left to the
 * privilege checks, as the rights of system:administrators are not cut.
 */
static int
zfs_zaccess_dirscope_mode(znode_t *zp, uint32_t mode, uint32_t *working_mode,
    boolean_t *check_privs)
{
	uint32_t	missing = 0;

	if (zp->z_zfsvfs->z_acl_scope != ZFS_ACLSCOPE_DIRECTORY ||
	    ZTOV(zp)->v_type == VDIR)
		return (0);
	if ((mode & ACE_READ_DATA) && !(zp->z_mode & S_IRUSR))
		missing |= ACE_READ_DATA;
	if ((mode & (ACE_WRITE_DATA | ACE_APPEND_DATA)) &&
	    !(zp->z_mode & S_IWUSR))
		missing |= mode & (ACE_WRITE_DATA | ACE_APPEND_DATA);
	if ((mode & ACE_EXECUTE) && !(zp->z_mode & S_IXUSR))
		missing |= ACE_EXECUTE;
	if (missing == 0)
		return (0);
	*working_mode = missing;
	*check_privs = B_TRUE;
	return (SET_ERROR(EACCES));
}

/*
 * Determine whether Access should be granted/denied.
 *
 * The least priv subsystem is always consulted as a basic privilege
 * can define any form of access.
 */
int
zfs_zaccess(znode_t *zp, int mode, int flags, boolean_t skipaclchk, cred_t *cr)
{
	uint32_t	working_mode;
	int		error;
	int		is_attr;
	boolean_t 	check_privs;
	boolean_t	execread = B_FALSE;
	boolean_t	dirscope;
	znode_t		*xzp = NULL;
	znode_t 	*check_zp = zp;
	mode_t		needed_bits;
	uid_t		owner;

	is_attr = ((zp->z_pflags & ZFS_XATTR) && (ZTOV(zp)->v_type == VDIR));

	/*
	 * In FreeBSD, we don't care about permissions of individual ADS.
	 * Note that not checking them is not just an optimization - without
	 * this shortcut, EA operations may bogusly fail with EACCES.
	 *
	 * If this is a named attribute lookup, do the checks.
	 */
#if __FreeBSD_version >= 1500040
	if ((zp->z_pflags & ZFS_XATTR) && (flags & V_NAMEDATTR) == 0)
#else
	if (zp->z_pflags & ZFS_XATTR)
#endif
		return (0);

	/*
	 * If a named attribute directory then validate against base file
	 */
	if (is_attr) {
		if ((error = zfs_zget(ZTOZSB(zp),
		    zp->z_xattr_parent, &xzp)) != 0) {
			return (error);
		}

		check_zp = xzp;

		/*
		 * fixup mode to map to xattr perms
		 */

		if (mode & (ACE_WRITE_DATA|ACE_APPEND_DATA)) {
			mode &= ~(ACE_WRITE_DATA|ACE_APPEND_DATA);
			mode |= ACE_WRITE_NAMED_ATTRS;
		}

		if (mode & (ACE_READ_DATA|ACE_EXECUTE)) {
			mode &= ~(ACE_READ_DATA|ACE_EXECUTE);
			mode |= ACE_READ_NAMED_ATTRS;
		}
	}

	/*
	 * Under aclscope=directory anything done to a file first takes its
	 * status, which AFS gives to the read right, or to the owner with
	 * insert (see zfs_dirscope_owner_inserts()): the cache manager
	 * fetches the status before it reads, stores, removes or links, and
	 * Check_PermissionRights() refuses CHK_FETCHSTATUS of a file to a
	 * VanillaUser without either (src/viced/afsfileprocs.c).  The
	 * directory gives read_attributes on a file only with the read
	 * right.  Executing a file takes the read right too; see
	 * zfs_zaccess_dirscope_mode().
	 */
	if (zp->z_zfsvfs->z_acl_scope == ZFS_ACLSCOPE_DIRECTORY &&
	    ZTOV(zp)->v_type != VDIR && mode != 0) {
		mode |= ACE_READ_ATTRIBUTES;
		if ((mode & (ACE_EXECUTE | ACE_READ_DATA)) == ACE_EXECUTE) {
			mode |= ACE_READ_DATA;
			execread = B_TRUE;
		}
	}

	owner = zfs_fuid_map_id(zp->z_zfsvfs, zp->z_uid, cr, ZFS_OWNER);

	/*
	 * Under aclscope=directory the owner has no rights the ACL does not
	 * give, so the checks below do not compare it with the caller.
	 */
	dirscope = (zp->z_zfsvfs->z_acl_scope == ZFS_ACLSCOPE_DIRECTORY);

	/*
	 * Map the bits required to the standard vnode flags VREAD|VWRITE|VEXEC
	 * in needed_bits.  Map the bits mapped by working_mode (currently
	 * missing) in missing_bits.
	 * Call secpolicy_vnode_access2() with (needed_bits & ~checkmode),
	 * needed_bits.
	 */
	needed_bits = 0;

	working_mode = mode;
	if ((working_mode & (ACE_READ_ACL|ACE_READ_ATTRIBUTES)) &&
	    !dirscope && owner == crgetuid(cr))
		working_mode &= ~(ACE_READ_ACL|ACE_READ_ATTRIBUTES);

	if (working_mode & (ACE_READ_DATA|ACE_READ_NAMED_ATTRS|
	    ACE_READ_ACL|ACE_READ_ATTRIBUTES|ACE_SYNCHRONIZE))
		needed_bits |= VREAD;
	if (working_mode & (ACE_WRITE_DATA|ACE_WRITE_NAMED_ATTRS|
	    ACE_APPEND_DATA|ACE_WRITE_ATTRIBUTES|ACE_SYNCHRONIZE))
		needed_bits |= VWRITE;
	if (working_mode & ACE_EXECUTE)
		needed_bits |= VEXEC;

	error = zfs_zaccess_common(check_zp, mode, &working_mode,
	    &check_privs, skipaclchk, cr);
	if (error != 0 && check_privs)
		error = zfs_zaccess_dirscope_volowner(check_zp, &working_mode,
		    error, cr);
	if (error != 0 && check_privs)
		error = zfs_zaccess_dirscope_ownerins(check_zp, &working_mode,
		    execread, error, cr);
	if (error == 0 && !skipaclchk)
		error = zfs_zaccess_dirscope_mode(check_zp, mode,
		    &working_mode, &check_privs);
	if (error == 0) {
		if (is_attr)
			vrele(ZTOV(xzp));
		return (secpolicy_vnode_access2(cr, ZTOV(zp), owner,
		    needed_bits, needed_bits));
	}

	if (error && !check_privs) {
		if (is_attr)
			vrele(ZTOV(xzp));
		return (error);
	}

	if (error && (flags & V_APPEND)) {
		error = zfs_zaccess_append(zp, &working_mode, &check_privs, cr);
		if (error == 0 && !skipaclchk)
			error = zfs_zaccess_dirscope_mode(check_zp, mode,
			    &working_mode, &check_privs);
	}

	if (error && check_privs) {
		mode_t		checkmode = 0;
		vnode_t *check_vp = ZTOV(check_zp);

		/*
		 * First check for implicit owner permission on
		 * read_acl/read_attributes
		 */

		ASSERT3U(working_mode, !=, 0);

		if ((working_mode & (ACE_READ_ACL|ACE_READ_ATTRIBUTES) &&
		    !dirscope && owner == crgetuid(cr)))
			working_mode &= ~(ACE_READ_ACL|ACE_READ_ATTRIBUTES);

		if (working_mode & (ACE_READ_DATA|ACE_READ_NAMED_ATTRS|
		    ACE_READ_ACL|ACE_READ_ATTRIBUTES|ACE_SYNCHRONIZE))
			checkmode |= VREAD;
		if (working_mode & (ACE_WRITE_DATA|ACE_WRITE_NAMED_ATTRS|
		    ACE_APPEND_DATA|ACE_WRITE_ATTRIBUTES|ACE_SYNCHRONIZE))
			checkmode |= VWRITE;
		if (working_mode & ACE_EXECUTE)
			checkmode |= VEXEC;

		error = secpolicy_vnode_access2(cr, check_vp, owner,
		    needed_bits & ~checkmode, needed_bits);

		if (error == 0 && (working_mode & ACE_WRITE_OWNER))
			error = secpolicy_vnode_chown(check_vp, cr, owner);
		/*
		 * AFS refuses to store an ACL with EACCES
		 * (Check_PermissionRights(), CHK_STOREACL).
		 */
		if (error == 0 && (working_mode & ACE_WRITE_ACL)) {
			error = dirscope ?
			    secpolicy_vnode_setdac_priv(check_vp, cr) :
			    secpolicy_vnode_setdac(check_vp, cr, owner);
			if (error != 0 && zp->z_zfsvfs->z_acl_scope ==
			    ZFS_ACLSCOPE_DIRECTORY)
				error = SET_ERROR(EACCES);
		}

		if (error == 0 && (working_mode &
		    (ACE_DELETE|ACE_DELETE_CHILD))) {
			error = secpolicy_vnode_remove(check_vp, cr);
			/* CheckWriteMode() refuses PRSFS_DELETE with EACCES. */
			if (error != 0 && zp->z_zfsvfs->z_acl_scope ==
			    ZFS_ACLSCOPE_DIRECTORY)
				error = SET_ERROR(EACCES);
		}

		if (error == 0 && (working_mode & ACE_SYNCHRONIZE)) {
			error = secpolicy_vnode_chown(check_vp, cr, owner);
		}
		if (error == 0) {
			/*
			 * See if any bits other than those already checked
			 * for are still present.  If so then return EACCES
			 */
			if (working_mode & ~(ZFS_CHECKED_MASKS)) {
				error = SET_ERROR(EACCES);
			}
		}
	} else if (error == 0) {
		error = secpolicy_vnode_access2(cr, ZTOV(zp), owner,
		    needed_bits, needed_bits);
	}


	if (is_attr)
		vrele(ZTOV(xzp));

	return (error);
}

/*
 * Translate traditional unix VREAD/VWRITE/VEXEC mode into
 * NFSv4-style ZFS ACL format and call zfs_zaccess()
 */
int
zfs_zaccess_rwx(znode_t *zp, mode_t mode, int flags, cred_t *cr)
{
	return (zfs_zaccess(zp, zfs_unix_to_v4(mode >> 6), flags, B_FALSE, cr));
}

/*
 * Access function for secpolicy_vnode_setattr
 */
int
zfs_zaccess_unix(void *zp, int mode, cred_t *cr)
{
	int v4_mode = zfs_unix_to_v4(mode >> 6);

	return (zfs_zaccess(zp, v4_mode, 0, B_FALSE, cr));
}

static int
zfs_delete_final_check(znode_t *zp, znode_t *dzp,
    mode_t available_perms, cred_t *cr)
{
	int error;
	uid_t downer;

	downer = zfs_fuid_map_id(dzp->z_zfsvfs, dzp->z_uid, cr, ZFS_OWNER);

	error = secpolicy_vnode_access2(cr, ZTOV(dzp),
	    downer, available_perms, VWRITE|VEXEC);

	if (error == 0)
		error = zfs_sticky_remove_access(dzp, zp, cr);

	return (error);
}

/*
 * Determine whether Access should be granted/deny, without
 * consulting least priv subsystem.
 *
 * The following chart is the recommended NFSv4 enforcement for
 * ability to delete an object.
 *
 *      -------------------------------------------------------
 *      |   Parent Dir  |           Target Object Permissions |
 *      |  permissions  |                                     |
 *      -------------------------------------------------------
 *      |               | ACL Allows | ACL Denies| Delete     |
 *      |               |  Delete    |  Delete   | unspecified|
 *      -------------------------------------------------------
 *      |  ACL Allows   | Permit     | Permit    | Permit     |
 *      |  DELETE_CHILD |                                     |
 *      -------------------------------------------------------
 *      |  ACL Denies   | Permit     | Deny      | Deny       |
 *      |  DELETE_CHILD |            |           |            |
 *      -------------------------------------------------------
 *      | ACL specifies |            |           |            |
 *      | only allow    | Permit     | Permit    | Permit     |
 *      | write and     |            |           |            |
 *      | execute       |            |           |            |
 *      -------------------------------------------------------
 *      | ACL denies    |            |           |            |
 *      | write and     | Permit     | Deny      | Deny       |
 *      | execute       |            |           |            |
 *      -------------------------------------------------------
 *         ^
 *         |
 *         No search privilege, can't even look up file?
 *
 */
int
zfs_zaccess_delete(znode_t *dzp, znode_t *zp, cred_t *cr)
{
	uint32_t dzp_working_mode = 0;
	uint32_t zp_working_mode = 0;
	int dzp_error, zp_error;
	mode_t available_perms;
	boolean_t dzpcheck_privs = B_TRUE;
	boolean_t zpcheck_privs = B_TRUE;

	/*
	 * We want specific DELETE permissions to
	 * take precedence over WRITE/EXECUTE.  We don't
	 * want an ACL such as this to mess us up.
	 * user:joe:write_data:deny,user:joe:delete:allow
	 *
	 * However, deny permissions may ultimately be overridden
	 * by secpolicy_vnode_access().
	 *
	 * We will ask for all of the necessary permissions and then
	 * look at the working modes from the directory and target object
	 * to determine what was found.
	 */

	/*
	 * An append-only file may not be removed or renamed, and neither
	 * may any entry of an append-only directory.
	 */
	if ((zp->z_pflags & (ZFS_IMMUTABLE | ZFS_NOUNLINK | ZFS_APPENDONLY)) ||
	    (dzp->z_pflags & ZFS_APPENDONLY))
		return (SET_ERROR(EPERM));

	/*
	 * Under aclscope=directory removing takes AFS's delete right on the
	 * directory and nothing else (SAFSS_RemoveFile(), SAFSS_RemoveDir()
	 * and SAFSS_Rename() ask CheckWriteMode() for PRSFS_DELETE,
	 * src/viced/afsfileprocs.c), after the file's status; write and
	 * execute on the directory, which the rows below accept, give AFS's
	 * insert and lookup.
	 */
	if (dzp->z_zfsvfs->z_acl_scope == ZFS_ACLSCOPE_DIRECTORY) {
		int error;

		if (ZTOV(zp)->v_type != VDIR &&
		    (error = zfs_zaccess(zp, ACE_READ_ATTRIBUTES, 0, B_FALSE,
		    cr)) != 0)
			return (error);
		return (zfs_zaccess(dzp, ACE_DELETE_CHILD, 0, B_FALSE, cr));
	}

	/*
	 * First row
	 * If the directory permissions allow the delete, we are done.
	 */
	if ((dzp_error = zfs_zaccess_common(dzp, ACE_DELETE_CHILD,
	    &dzp_working_mode, &dzpcheck_privs, B_FALSE, cr)) == 0)
		return (0);

	/*
	 * If target object has delete permission then we are done
	 */
	if ((zp_error = zfs_zaccess_common(zp, ACE_DELETE, &zp_working_mode,
	    &zpcheck_privs, B_FALSE, cr)) == 0)
		return (0);

	ASSERT(dzp_error);
	ASSERT(zp_error);

	if (!dzpcheck_privs)
		return (dzp_error);
	if (!zpcheck_privs)
		return (zp_error);

	/*
	 * Second row
	 *
	 * If directory returns EACCES then delete_child was denied
	 * due to deny delete_child.  In this case send the request through
	 * secpolicy_vnode_remove().  We don't use zfs_delete_final_check()
	 * since that *could* allow the delete based on write/execute permission
	 * and we want delete permissions to override write/execute.
	 */

	if (dzp_error == EACCES) {
		/* XXXPJD: s/dzp/zp/ ? */
		return (secpolicy_vnode_remove(ZTOV(dzp), cr));
	}
	/*
	 * Third Row
	 * only need to see if we have write/execute on directory.
	 */

	dzp_error = zfs_zaccess_common(dzp, ACE_EXECUTE|ACE_WRITE_DATA,
	    &dzp_working_mode, &dzpcheck_privs, B_FALSE, cr);

	if (dzp_error != 0 && !dzpcheck_privs)
		return (dzp_error);

	/*
	 * Fourth row
	 */

	available_perms = (dzp_working_mode & ACE_WRITE_DATA) ? 0 : VWRITE;
	available_perms |= (dzp_working_mode & ACE_EXECUTE) ? 0 : VEXEC;

	return (zfs_delete_final_check(zp, dzp, available_perms, cr));

}

int
zfs_zaccess_rename(znode_t *sdzp, znode_t *szp, znode_t *tdzp,
    znode_t *tzp, cred_t *cr)
{
	int add_perm;
	int error;

	if (szp->z_pflags & ZFS_AV_QUARANTINED)
		return (SET_ERROR(EACCES));

	add_perm = (ZTOV(szp)->v_type == VDIR) ?
	    ACE_ADD_SUBDIRECTORY : ACE_ADD_FILE;

	/*
	 * Rename permissions are combination of delete permission +
	 * add file/subdir permission.
	 *
	 * BSD operating systems also require write permission
	 * on the directory being moved from one parent directory
	 * to another.
	 */
	if (ZTOV(szp)->v_type == VDIR && ZTOV(sdzp) != ZTOV(tdzp)) {
		if ((error = zfs_zaccess(szp, ACE_WRITE_DATA, 0, B_FALSE, cr)))
			return (error);
	}

	/*
	 * first make sure we do the delete portion.
	 *
	 * If that succeeds then check for add_file/add_subdir permissions
	 */

	if ((error = zfs_zaccess_delete(sdzp, szp, cr)))
		return (error);

	/*
	 * If we have a tzp, see if we can delete it?
	 */
	if (tzp && (error = zfs_zaccess_delete(tdzp, tzp, cr)))
		return (error);

	/*
	 * Now check for add permissions
	 */
	error = zfs_zaccess(tdzp, add_perm, 0, B_FALSE, cr);

	return (error);
}

ZFS_MODULE_PARAM(zfs, zfs_, aclscope_cache, INT, ZMOD_RW,
	"Keep the ACL made for a file under aclscope=directory");
