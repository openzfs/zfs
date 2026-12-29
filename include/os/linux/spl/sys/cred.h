// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  Copyright (C) 2007-2010 Lawrence Livermore National Security, LLC.
 *  Copyright (C) 2007 The Regents of the University of California.
 *  Produced at Lawrence Livermore National Laboratory (cf, DISCLAIMER).
 *  Written by Brian Behlendorf <behlendorf1@llnl.gov>.
 *  UCRL-CODE-235197
 *
 *  This file is part of the SPL, Solaris Porting Layer.
 *
 *  The SPL is free software; you can redistribute it and/or modify it
 *  under the terms of the GNU General Public License as published by the
 *  Free Software Foundation; either version 2 of the License, or (at your
 *  option) any later version.
 *
 *  The SPL is distributed in the hope that it will be useful, but WITHOUT
 *  ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 *  FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 *  for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with the SPL.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef _SPL_CRED_H
#define	_SPL_CRED_H

#include <linux/module.h>
#include <linux/cred.h>
#include <linux/sched.h>
#include <linux/idmap_compat.h>
#include <sys/types.h>
#include <sys/vfs.h>

typedef struct cred cred_t;

extern struct task_struct init_task;

#define	kcred		((cred_t *)(init_task.cred))
#define	CRED()		((cred_t *)current_cred())

/* Linux 4.9 API change, GROUP_AT was removed */
#ifndef GROUP_AT
#define	GROUP_AT(gi, i)	((gi)->gid[i])
#endif

#define	KUID_TO_SUID(x)		(__kuid_val(x))
#define	KGID_TO_SGID(x)		(__kgid_val(x))
#define	SUID_TO_KUID(x)		(KUIDT_INIT(x))
#define	SGID_TO_KGID(x)		(KGIDT_INIT(x))
#define	KGIDP_TO_SGIDP(x)	(&(x)->val)

#ifdef HAVE_IDMAP_MNTIDMAP
#include <linux/refcount.h>
#ifdef HAVE_IDMAP_NO_USERNS
#include <linux/user_namespace.h>
struct mnt_idmap {
	struct uid_gid_map uid_map;
	struct uid_gid_map gid_map;
	refcount_t count;
};
#else
struct mnt_idmap {
	struct user_namespace *owner;
	refcount_t count;
};
#define	idmap_owner(p)	(((struct mnt_idmap *)p)->owner)
#endif
#else
#define	idmap_owner(p)	((struct user_namespace *)p)
#endif

extern zidmap_t *zfs_get_init_idmap(void);

/* Check if the user ns is the initial one */
static inline boolean_t
zfs_is_init_userns(struct user_namespace *user_ns)
{
#if defined(CONFIG_USER_NS)
	return (user_ns == kcred->user_ns);
#else
	return (B_FALSE);
#endif
}

static inline struct user_namespace *zfs_i_user_ns(struct inode *inode)
{
	return (inode->i_sb->s_user_ns);
}

static inline boolean_t zfs_no_idmapping(struct user_namespace *mnt_userns,
    struct user_namespace *fs_userns)
{
	return (zfs_is_init_userns(mnt_userns) ||
	    mnt_userns == fs_userns);
}

#ifdef HAVE_IDMAP_NO_USERNS
/*
 * Since Linux 6.8 an idmapped mount's struct mnt_idmap carries its own
 * uid and gid maps instead of a user namespace. The kernel's lookups over
 * a bare map (map_id_up(), map_id_down()) are not exported, and the
 * helpers that apply an mnt_idmap (make_vfsuid(), from_vfsuid() and
 * friends) are GPL-only, so the map is searched here, using the layout
 * from <linux/user_namespace.h>.
 *
 * Each extent maps the ids first .. first + count - 1 inside the mapping
 * to lower_first .. lower_first + count - 1 outside it. "Down" maps first
 * to lower_first (as make_kuid() does), "up" maps back (as from_kuid()
 * does). Up to UID_GID_MAP_MAX_BASE_EXTENTS extents are stored inline in
 * extent[] in no particular order; a larger map is held in two arrays,
 * forward sorted by first and reverse sorted by lower_first. An id that
 * no extent covers maps to (u32)-1.
 *
 * The maps are filled in when the idmap is created and never change. The
 * barrier after reading nr_extents pairs with the one the kernel issues
 * after writing a map, as the kernel's own readers do.
 */
static inline u32
zfs_idmap_extent_map(const struct uid_gid_extent *e, u32 id, boolean_t up)
{
	u32 from = up ? e->lower_first : e->first;
	u32 to = up ? e->first : e->lower_first;

	if (id < from || id - from >= e->count)
		return ((u32)-1);
	return (to + (id - from));
}

static inline u32
zfs_idmap_map_id(const struct uid_gid_map *map, u32 id, boolean_t up)
{
	const struct uid_gid_extent *e;
	unsigned int n = READ_ONCE(map->nr_extents);
	unsigned int lo, hi, i;
	u32 from;

	smp_rmb();

	if (n <= UID_GID_MAP_MAX_BASE_EXTENTS) {
		for (i = 0; i < n; i++) {
			u32 res = zfs_idmap_extent_map(&map->extent[i], id, up);
			if (res != (u32)-1)
				return (res);
		}
		return ((u32)-1);
	}

	e = up ? map->reverse : map->forward;
	lo = 0;
	hi = n;
	while (lo < hi) {
		i = lo + (hi - lo) / 2;
		from = up ? e[i].lower_first : e[i].first;
		if (id < from)
			hi = i;
		else if (id - from >= e[i].count)
			lo = i + 1;
		else
			return (zfs_idmap_extent_map(&e[i], id, up));
	}
	return ((u32)-1);
}

#define	zfs_idmap_uid_down(idmap, id)					\
	zfs_idmap_map_id(&(idmap)->uid_map, id, B_FALSE)
#define	zfs_idmap_uid_up(idmap, id)					\
	zfs_idmap_map_id(&(idmap)->uid_map, id, B_TRUE)
#define	zfs_idmap_gid_down(idmap, id)					\
	zfs_idmap_map_id(&(idmap)->gid_map, id, B_FALSE)
#define	zfs_idmap_gid_up(idmap, id)					\
	zfs_idmap_map_id(&(idmap)->gid_map, id, B_TRUE)
/* An idmap is never a user namespace, so never the fs or init one. */
#define	zfs_idmap_is_noop(idmap, fs_userns)	(B_FALSE)
#else
#define	zfs_idmap_uid_down(idmap, id)					\
	__kuid_val(make_kuid(idmap_owner(idmap), id))
#define	zfs_idmap_uid_up(idmap, id)					\
	from_kuid(idmap_owner(idmap), KUIDT_INIT(id))
#define	zfs_idmap_gid_down(idmap, id)					\
	__kgid_val(make_kgid(idmap_owner(idmap), id))
#define	zfs_idmap_gid_up(idmap, id)					\
	from_kgid(idmap_owner(idmap), KGIDT_INIT(id))
#define	zfs_idmap_is_noop(idmap, fs_userns)				\
	zfs_no_idmapping(idmap_owner(idmap), fs_userns)
#endif

static inline uid_t zfs_uid_to_vfsuid(const zidmap_t *idmap,
    struct user_namespace *fs_userns, uid_t uid)
{
#ifdef HAVE_IDMAP_MNTIDMAP
	if (idmap == zfs_init_idmap)
		return (uid);
#endif
	if (zfs_idmap_is_noop(idmap, fs_userns))
		return (uid);
	if (!zfs_is_init_userns(fs_userns))
		uid = from_kuid(fs_userns, KUIDT_INIT(uid));
	if (uid == (uid_t)-1)
		return (uid);
	return (zfs_idmap_uid_down(idmap, uid));
}

static inline gid_t zfs_gid_to_vfsgid(const zidmap_t *idmap,
    struct user_namespace *fs_userns, gid_t gid)
{
#ifdef HAVE_IDMAP_MNTIDMAP
	if (idmap == zfs_init_idmap)
		return (gid);
#endif
	if (zfs_idmap_is_noop(idmap, fs_userns))
		return (gid);
	if (!zfs_is_init_userns(fs_userns))
		gid = from_kgid(fs_userns, KGIDT_INIT(gid));
	if (gid == (gid_t)-1)
		return (gid);
	return (zfs_idmap_gid_down(idmap, gid));
}

static inline uid_t zfs_vfsuid_to_uid(const zidmap_t *idmap,
    struct user_namespace *fs_userns, uid_t uid)
{
#ifdef HAVE_IDMAP_MNTIDMAP
	if (idmap == zfs_init_idmap)
		return (uid);
#endif
	if (zfs_idmap_is_noop(idmap, fs_userns))
		return (uid);
	uid = zfs_idmap_uid_up(idmap, uid);
	if (uid == (uid_t)-1)
		return (uid);
	if (zfs_is_init_userns(fs_userns))
		return (uid);
	return (__kuid_val(make_kuid(fs_userns, uid)));
}

static inline gid_t zfs_vfsgid_to_gid(const zidmap_t *idmap,
    struct user_namespace *fs_userns, gid_t gid)
{
#ifdef HAVE_IDMAP_MNTIDMAP
	if (idmap == zfs_init_idmap)
		return (gid);
#endif
	if (zfs_idmap_is_noop(idmap, fs_userns))
		return (gid);
	gid = zfs_idmap_gid_up(idmap, gid);
	if (gid == (gid_t)-1)
		return (gid);
	if (zfs_is_init_userns(fs_userns))
		return (gid);
	return (__kgid_val(make_kgid(fs_userns, gid)));
}

extern void crhold(cred_t *cr);
extern void crfree(cred_t *cr);
extern uid_t crgetuid(const cred_t *cr);
extern uid_t crgetruid(const cred_t *cr);
extern gid_t crgetgid(const cred_t *cr);
extern int crgetngroups(const cred_t *cr);
extern gid_t *crgetgroups(const cred_t *cr);
extern int groupmember(gid_t gid, const cred_t *cr);
#endif  /* _SPL_CRED_H */
