dnl # SPDX-License-Identifier: CDDL-1.0
dnl #
dnl # 6.6 API change
dnl # The argument of the setlease() file operation changed from long to int.
dnl #
dnl # 6.9 API change
dnl # Leases got their own struct file_lease instead of struct file_lock.
dnl #
AC_DEFUN([ZFS_AC_KERNEL_SRC_SETLEASE], [
	ZFS_LINUX_TEST_SRC([setlease_long], [
		#include <linux/fs.h>

		static int test_setlease(struct file *filp, long arg,
		    struct file_lock **flp, void **priv) { return 0; }
		static const struct file_operations
		    fops __attribute__ ((unused)) = {
			.setlease = test_setlease,
		};
	], [])

	ZFS_LINUX_TEST_SRC([setlease_file_lease], [
		#include <linux/fs.h>
		#include <linux/filelock.h>

		static int test_setlease(struct file *filp, int arg,
		    struct file_lease **flp, void **priv) { return 0; }
		static const struct file_operations
		    fops __attribute__ ((unused)) = {
			.setlease = test_setlease,
		};
	], [])
])

AC_DEFUN([ZFS_AC_KERNEL_SETLEASE], [
	AC_MSG_CHECKING([whether fops->setlease() takes a long])
	ZFS_LINUX_TEST_RESULT([setlease_long], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_SETLEASE_LONG, 1,
		    [fops->setlease() takes a long])
	], [
		AC_MSG_RESULT(no)
	])

	AC_MSG_CHECKING([whether fops->setlease() takes a struct file_lease])
	ZFS_LINUX_TEST_RESULT([setlease_file_lease], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_SETLEASE_FILE_LEASE, 1,
		    [fops->setlease() takes a struct file_lease])
	], [
		AC_MSG_RESULT(no)
	])
])
