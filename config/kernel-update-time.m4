dnl # SPDX-License-Identifier: CDDL-1.0
AC_DEFUN([ZFS_AC_KERNEL_SRC_UPDATE_TIME], [
	ZFS_LINUX_TEST_SRC([update_time_timespec64], [
		#include <linux/fs.h>

		static int zfs_test_update_time(struct inode *inode,
		    struct timespec64 *time, int flags)
		{
			(void)inode; (void)time; (void)flags;
			return (0);
		}

		static const struct inode_operations zfs_test_iops
		    __attribute__((unused)) = {
			.update_time = zfs_test_update_time,
		};
	],[])

	ZFS_LINUX_TEST_SRC([update_time_int], [
		#include <linux/fs.h>

		static int zfs_test_update_time(struct inode *inode, int flags)
		{
			(void)inode; (void)flags;
			return (0);
		}

		static const struct inode_operations zfs_test_iops
		    __attribute__((unused)) = {
			.update_time = zfs_test_update_time,
		};
	],[])

	ZFS_LINUX_TEST_SRC([update_time_fs_update_time], [
		#include <linux/fs.h>

		static int zfs_test_update_time(struct inode *inode,
		    enum fs_update_time type, unsigned int flags)
		{
			(void)inode; (void)type; (void)flags;
			return (0);
		}

		static const struct inode_operations zfs_test_iops
		    __attribute__((unused)) = {
			.update_time = zfs_test_update_time,
		};
	],[])

	dnl # 6.6 - 6.19
	ZFS_LINUX_TEST_SRC([inode_update_timestamps], [
		#include <linux/fs.h>
	], [
		struct inode ip;
		int updated;

		memset(&ip, 0, sizeof (ip));
		updated = inode_update_timestamps(&ip, S_ATIME);
		(void)updated;
	])

	dnl # 7.0 - 7.4
	ZFS_LINUX_TEST_SRC([inode_update_time_fs_update_time], [
		#include <linux/fs.h>
	], [
		struct inode ip;
		int ret;

		memset(&ip, 0, sizeof (ip));
		ret = inode_update_time(&ip, FS_UPD_ATIME, 0);
		(void)ret;
	])
])

AC_DEFUN([ZFS_AC_KERNEL_UPDATE_TIME], [
	zfs_update_time_sig=none
	zfs_have_inode_update_timestamps=no
	zfs_have_inode_update_time_fs_update_time=no

	AC_MSG_CHECKING([i_op->update_time signature])
	ZFS_LINUX_TEST_RESULT([update_time_fs_update_time], [
		AC_MSG_RESULT([(inode, enum fs_update_time, unsigned int)])
		zfs_update_time_sig=fs_update_time
		AC_DEFINE(HAVE_UPDATE_TIME_FS_UPDATE_TIME, 1,
		    [i_op->update_time takes enum fs_update_time and flags])
	], [
		ZFS_LINUX_TEST_RESULT([update_time_int], [
			AC_MSG_RESULT([(inode, int flags)])
			zfs_update_time_sig=int
			AC_DEFINE(HAVE_UPDATE_TIME_INT, 1,
			    [i_op->update_time takes int flags])
		], [
			ZFS_LINUX_TEST_RESULT([update_time_timespec64], [
				AC_MSG_RESULT([(inode, timespec64 *, int)])
				zfs_update_time_sig=timespec64
				AC_DEFINE(HAVE_UPDATE_TIME_TIMESPEC64, 1,
				    [i_op->update_time takes timespec64 * and int])
			], [
				AC_MSG_RESULT([unsupported])
				ZFS_LINUX_TEST_ERROR([i_op->update_time])
			])
		])
	])

	AC_MSG_CHECKING([whether inode_update_timestamps() exists])
	ZFS_LINUX_TEST_RESULT_SYMBOL([inode_update_timestamps],
	    [inode_update_timestamps], [fs/inode.c], [
		AC_MSG_RESULT([yes])
		zfs_have_inode_update_timestamps=yes
		AS_IF([test "x$zfs_update_time_sig" = xint], [
			AC_DEFINE(HAVE_INODE_UPDATE_TIMESTAMPS, 1,
			    [inode_update_timestamps() exists])
		])
	], [
		AC_MSG_RESULT([no])
	])

	AC_MSG_CHECKING([whether inode_update_time() takes enum fs_update_time])
	ZFS_LINUX_TEST_RESULT_SYMBOL([inode_update_time_fs_update_time],
	    [inode_update_time], [fs/inode.c], [
		AC_MSG_RESULT([yes])
		zfs_have_inode_update_time_fs_update_time=yes
		AS_IF([test "x$zfs_update_time_sig" = xfs_update_time], [
			AC_DEFINE(HAVE_INODE_UPDATE_TIME_FS_UPDATE_TIME, 1,
			    [inode_update_time() takes enum fs_update_time and flags])
		])
	], [
		AC_MSG_RESULT([no])
	])

	AS_IF([test "x$zfs_update_time_sig" = xfs_update_time &&
	    test "x$zfs_have_inode_update_time_fs_update_time" != xyes], [
		AC_MSG_ERROR([i_op->update_time requires inode_update_time()])
	])
	AS_IF([test "x$zfs_update_time_sig" = xint &&
	    test "x$zfs_have_inode_update_timestamps" != xyes], [
		AC_MSG_ERROR([i_op->update_time requires inode_update_timestamps()])
	])
])
