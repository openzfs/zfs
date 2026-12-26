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
 * Copyright (c) 2011, Lawrence Livermore National Security, LLC.
 * Copyright (c) 2026, TrueNAS.
 */

#ifndef	_SYS_ZPL_H
#define	_SYS_ZPL_H

#include <sys/zfs_context.h>
#include <sys/spa.h>
#include <sys/mntent.h>
#include <sys/vfs.h>
#include <linux/aio.h>
#include <linux/dcache_compat.h>
#include <linux/exportfs.h>
#include <linux/falloc.h>
#include <linux/parser.h>
#include <linux/vfs_compat.h>
#include <linux/writeback.h>
#include <linux/idmap_compat.h>
#include <linux/xattr_compat.h>

/* zpl_inode.c */
extern void zpl_vap_init(vattr_t *vap, struct inode *dir,
    umode_t mode, cred_t *cr, const zidmap_t *idmap);

extern const struct inode_operations zpl_inode_operations;
extern const struct inode_operations zpl_dir_inode_operations;
extern const struct inode_operations zpl_symlink_inode_operations;
extern const struct inode_operations zpl_special_inode_operations;

/* zpl_file.c */
extern const struct address_space_operations zpl_address_space_operations;
extern const struct file_operations zpl_file_operations;
extern const struct file_operations zpl_dir_file_operations;

/* zpl_super.c */
extern void zpl_prune_sb(uint64_t nr_to_scan, void *arg);

extern const struct super_operations zpl_super_operations;
extern const struct dentry_operations zpl_dentry_operations;
extern const struct export_operations zpl_export_operations;
#if defined(HAVE_QUOTACTL_OPS) && defined(CONFIG_QUOTA)
struct quotactl_ops;
extern const struct quotactl_ops zpl_quotactl_operations;
#endif
extern struct file_system_type zpl_fs_type;

/* zpl_xattr.c */
extern ssize_t zpl_xattr_list(struct dentry *dentry, char *buf, size_t size);
extern int zpl_xattr_security_init(struct inode *ip, struct inode *dip,
    const struct qstr *qstr);

typedef struct zpl_acl_init {
	struct posix_acl *default_acl;
	struct posix_acl *access_acl;
	boolean_t after_create;
} zpl_acl_init_t;

#if defined(CONFIG_FS_POSIX_ACL)
extern int zpl_set_posix_acl(struct inode *ip, struct posix_acl *acl, int type,
    const zidmap_t *idmap);
extern struct posix_acl *zpl_get_posix_acl(struct inode *ip, int type);
extern int zpl_prepare_acl(struct inode *dir, umode_t *mode,
    zpl_acl_init_t *acl);
extern int zpl_apply_acl(struct inode *ip, struct inode *dir,
    const zpl_acl_init_t *acl, const zidmap_t *idmap);
extern void zpl_release_acl(zpl_acl_init_t *acl);
extern int zpl_chmod_acl(struct inode *ip, const zidmap_t *idmap);
#else
static inline int
zpl_prepare_acl(struct inode *dir, umode_t *mode, zpl_acl_init_t *acl)
{
	return (0);
}

static inline int
zpl_apply_acl(struct inode *ip, struct inode *dir, const zpl_acl_init_t *acl,
    const zidmap_t *idmap)
{
	return (0);
}

static inline void
zpl_release_acl(zpl_acl_init_t *acl)
{
}

static inline int
zpl_chmod_acl(struct inode *ip, const zidmap_t *idmap)
{
	return (0);
}
#endif /* CONFIG_FS_POSIX_ACL */

extern xattr_handler_t *zpl_xattr_handlers[];

/* zpl_ctldir.c */
extern const struct file_operations zpl_fops_root;
extern const struct inode_operations zpl_ops_root;

extern const struct file_operations zpl_fops_snapdir;
extern const struct inode_operations zpl_ops_snapdir;

extern const struct inode_operations zpl_ops_snapdirs;

extern const struct file_operations zpl_fops_shares;
extern const struct inode_operations zpl_ops_shares;

/*
 * Snapentry. Held on the snapdir dentry, coordinates mount, unmount and
 * access through the snapdir mountpoint.
 */
typedef struct zfs_snapentry {
	/* The snapdir dentry itself, that owns this snapentry (via d_fsdata) */
	struct dentry	*se_dentry;

	/*
	 * State flags, see below. Early in struct to be in first cacheline,
	 * for unlocked RCU-walk check in zpl_snapdir_manage().
	 */
	unsigned long	se_flags;

	/* Time of last transit through this snapdir. */
	uint64_t	se_atime;

	/* se_mtx protects se_flags, se_taskqid, se_mount_task and se_cv */
	kmutex_t	se_mtx;

	/* ID of expiry timer. */
	taskqid_t	se_taskqid;

	/* Mount task, see zpl_snapdir_manage(). */
	struct task_struct *se_mount_task;

	/* Pool & snapshot objset that we mounted */
	spa_t		*se_spa;
	uint64_t	se_objsetid;

	/* Signal state transition completed, SE_BUSY clear. */
	kcondvar_t	se_cv;
} zfs_snapentry_t;

/*
 * Snapentry flags.
 *
 * Bit 0 indicates that something currently adding a mount or invalidating the
 * dentry.
 *
 * Bit 1 indicates an in-flight VFS op wants to traverse into the mount if
 * it exists; see zpl_snapdir_manage().
 */
enum {
	SE_BUSY,	/* mounting or unmounting, should wait */
	SE_WANT_MOUNT,	/* next VFS op should attempt automount */
};

/*
 * We use atomic bitops for se_flags because we need to test SE_BUSY without
 * holding se_mtx in zpl_snapdir_manage(). Beyond that, they are always
 * protected by se_mtx.
 */
#define	SE_TEST(se, fl)		test_bit((fl), &(se)->se_flags)
#define	SE_SET(se, fl)		set_bit((fl), &(se)->se_flags)
#define	SE_CLEAR(se, fl)	clear_bit((fl), &(se)->se_flags)

extern void zfsctl_snapshot_timer_clear(zfs_snapentry_t *se);

/* zpl_file_range.c */

/* handlers for file_operations of the same name */
extern ssize_t zpl_copy_file_range(struct file *src_file, loff_t src_off,
    struct file *dst_file, loff_t dst_off, size_t len, unsigned int flags);
extern loff_t zpl_remap_file_range(struct file *src_file, loff_t src_off,
    struct file *dst_file, loff_t dst_off, loff_t len, unsigned int flags);
extern int zpl_clone_file_range(struct file *src_file, loff_t src_off,
    struct file *dst_file, loff_t dst_off, uint64_t len);
extern int zpl_dedupe_file_range(struct file *src_file, loff_t src_off,
    struct file *dst_file, loff_t dst_off, uint64_t len);


#if defined(HAVE_INODE_TIMESTAMP_TRUNCATE)
#define	zpl_inode_timestamp_truncate(ts, ip)	timestamp_truncate(ts, ip)
#else
#define	zpl_inode_timestamp_truncate(ts, ip)	\
	timespec64_trunc(ts, (ip)->i_sb->s_time_gran)
#endif

#ifdef HAVE_INODE_GET_CTIME
#define	zpl_inode_get_ctime(ip)	inode_get_ctime(ip)
#else
#define	zpl_inode_get_ctime(ip)	(ip->i_ctime)
#endif
#ifdef HAVE_INODE_SET_CTIME_TO_TS
#define	zpl_inode_set_ctime_to_ts(ip, ts)	inode_set_ctime_to_ts(ip, ts)
#else
#define	zpl_inode_set_ctime_to_ts(ip, ts)	(ip->i_ctime = ts)
#endif
#ifdef HAVE_INODE_GET_ATIME
#define	zpl_inode_get_atime(ip)	inode_get_atime(ip)
#else
#define	zpl_inode_get_atime(ip)	(ip->i_atime)
#endif
#ifdef HAVE_INODE_SET_ATIME_TO_TS
#define	zpl_inode_set_atime_to_ts(ip, ts)	inode_set_atime_to_ts(ip, ts)
#else
#define	zpl_inode_set_atime_to_ts(ip, ts)	(ip->i_atime = ts)
#endif
#ifdef HAVE_INODE_GET_MTIME
#define	zpl_inode_get_mtime(ip)	inode_get_mtime(ip)
#else
#define	zpl_inode_get_mtime(ip)	(ip->i_mtime)
#endif
#ifdef HAVE_INODE_SET_MTIME_TO_TS
#define	zpl_inode_set_mtime_to_ts(ip, ts)	inode_set_mtime_to_ts(ip, ts)
#else
#define	zpl_inode_set_mtime_to_ts(ip, ts)	(ip->i_mtime = ts)
#endif

/*
 * i_op->update_time has three signatures in supported kernels.  The
 * configure probes select one and the matching timestamp helper.
 */
#if defined(HAVE_UPDATE_TIME_FS_UPDATE_TIME)
#define	ZPL_UPDATE_TIME_DECL(name) \
	int name(struct inode *ip, enum fs_update_time type, unsigned int flags)
#define	ZPL_UPDATE_TIME_TYPE_ATIME	FS_UPD_ATIME
#define	ZPL_UPDATE_TIME_TYPE_CMTIME	FS_UPD_CMTIME
#elif defined(HAVE_UPDATE_TIME_INT)
#define	ZPL_UPDATE_TIME_DECL(name)	int name(struct inode *ip, int flags)
#elif defined(HAVE_UPDATE_TIME_TIMESPEC64)
#define	ZPL_UPDATE_TIME_DECL(name) \
	int name(struct inode *ip, struct timespec64 *time, int flags)
#else
#error "no supported i_op->update_time signature"
#endif

/* The selected update_time signature and helper must agree. */
#if defined(HAVE_UPDATE_TIME_FS_UPDATE_TIME) && \
	!defined(HAVE_INODE_UPDATE_TIME_FS_UPDATE_TIME)
#error "update_time requires inode_update_time"
#endif
#if defined(HAVE_UPDATE_TIME_INT) && !defined(HAVE_INODE_UPDATE_TIMESTAMPS)
#error "update_time requires inode_update_timestamps"
#endif
#if defined(HAVE_INODE_UPDATE_TIMESTAMPS) && !defined(HAVE_UPDATE_TIME_INT)
#error "inode_update_timestamps requires the matching update_time"
#endif
#if defined(HAVE_INODE_UPDATE_TIME_FS_UPDATE_TIME) && \
	!defined(HAVE_UPDATE_TIME_FS_UPDATE_TIME)
#error "inode_update_time requires the matching update_time"
#endif

#endif	/* _SYS_ZPL_H */
