dnl # SPDX-License-Identifier: CDDL-1.0
dnl #
dnl # 5.13 API change
dnl # inode_operations gained fileattr_get() and fileattr_set(), through
dnl # which the VFS serves FS_IOC_[GS]ETFLAGS and FS_IOC_FS[GS]ETXATTR, and
dnl # which overlayfs uses to copy up the flags.  The first argument of
dnl # fileattr_set() follows the id mapping mechanism (see kernel-idmap.m4).
dnl #
dnl # 6.17 API change
dnl # struct fileattr was renamed to struct file_kattr, and the
dnl # file_getattr() and file_setattr() system calls were added, which
dnl # work only through these operations.
dnl #
AC_DEFUN([ZFS_AC_KERNEL_SRC_FILEATTR], [
	ZFS_LINUX_TEST_SRC([inode_operations_fileattr_kattr], [
		#include <linux/fs.h>
		#include <linux/fileattr.h>
		static int fileattr_get(struct dentry *dentry,
		    struct file_kattr *fa) { return 0; }
		static const struct inode_operations
		    iops __attribute__ ((unused)) = {
			.fileattr_get = fileattr_get,
		};
	],[])

	ZFS_LINUX_TEST_SRC([inode_operations_fileattr], [
		#include <linux/fs.h>
		#include <linux/fileattr.h>
		static int fileattr_get(struct dentry *dentry,
		    struct fileattr *fa) { return 0; }
		static const struct inode_operations
		    iops __attribute__ ((unused)) = {
			.fileattr_get = fileattr_get,
		};
	],[])
])

AC_DEFUN([ZFS_AC_KERNEL_FILEATTR], [
	AC_MSG_CHECKING([whether i_op->fileattr_get() exists])
	ZFS_LINUX_TEST_RESULT([inode_operations_fileattr_kattr], [
		AC_MSG_RESULT([yes, struct file_kattr])
		AC_DEFINE(HAVE_FILEATTR, 1,
		    [i_op->fileattr_get() and fileattr_set() exist])
		AC_DEFINE(HAVE_FILEATTR_KATTR, 1,
		    [i_op->fileattr_get() takes struct file_kattr])
	],[
		ZFS_LINUX_TEST_RESULT([inode_operations_fileattr], [
			AC_MSG_RESULT([yes, struct fileattr])
			AC_DEFINE(HAVE_FILEATTR, 1,
			    [i_op->fileattr_get() and fileattr_set() exist])
		],[
			AC_MSG_RESULT([no])
		])
	])
])
