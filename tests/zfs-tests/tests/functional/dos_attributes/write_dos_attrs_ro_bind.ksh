#!/bin/ksh -p
# SPDX-License-Identifier: CDDL-1.0
#
# This file and its contents are supplied under the terms of the
# Common Development and Distribution License ("CDDL"), version 1.0.
# You may only use this file in accordance with the terms of version
# 1.0 of the CDDL.
#
# A full copy of the text of the CDDL should have accompanied this
# source.  A copy of the CDDL is also available via the Internet at
# https://opensource.org/license/CDDL-1.0.
#

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
#	File attribute ioctls honour a read-only bind mount.
#
#	A read-only bind mount of a writable file system is read-only
#	only in its vfsmount (MNT_READONLY); the superblock stays
#	writable.  ZFS_IOC_SETDOSFLAGS, FS_IOC_SETFLAGS and
#	FS_IOC_FSSETXATTR, issued on a descriptor opened through such a
#	mount, must fail with EROFS and leave the attributes unchanged.
#	The same changes through the writable mount must still work.
#
# STRATEGY:
#	1. Create a file and a directory, and a read-only bind mount of
#	   the file system.
#	2. Set DOS flags on both through the bind mount: expect EROFS,
#	   and the flags unchanged.
#	3. chattr +d (FS_IOC_SETFLAGS) and zfs project -p
#	   (FS_IOC_FSSETXATTR) through the bind mount: expect EROFS, and
#	   the flags and project ID unchanged.
#	4. zfs rewrite through the bind mount: expect EROFS.
#	5. Make the same changes through the writable mount: expect
#	   success, then revert them.
#

verify_runnable "global"

BINDDIR=$TEST_BASE_DIR/dos_ro_bind.$$
FILE=dos_ro_bind_file
DIR=dos_ro_bind_dir

function cleanup
{
	if grep -q " $BINDDIR " /proc/mounts; then
		log_must umount $BINDDIR
	fi
	[[ -d $BINDDIR ]] && log_must rmdir $BINDDIR
	rm -f $TESTDIR/$FILE
	[[ -d $TESTDIR/$DIR ]] && rmdir $TESTDIR/$DIR
}

log_onexit cleanup

log_assert "File attribute ioctls honour a read-only bind mount"

log_must eval "echo 'This is a test file.' > $TESTDIR/$FILE"
log_must mkdir $TESTDIR/$DIR

log_must mkdir $BINDDIR
log_must mount --bind $TESTDIR $BINDDIR
log_must mount -o remount,bind,ro $BINDDIR
log_mustnot_expect "Read-only file system" touch $BINDDIR/newfile
log_must eval "grep -q ' $BINDDIR zfs ro[, ]' /proc/mounts"
log_must eval "grep -q ' $TESTDIR zfs rw[, ]' /proc/mounts"

# Project ID of a file, or of a directory itself.
function projid
{
	typeset d=""

	[[ -d $1 ]] && d=-d
	zfs project $d $1 | awk '{print $1}'
}

# The inode flags lsattr shows, for a file or a directory itself.
function iflags
{
	lsattr -d $1 | awk '{print $1}'
}

for obj in $FILE $DIR; do
	# Nothing below is set to start with, so each change is visible.
	before=$(read_dos_attributes $TESTDIR/$obj)
	log_note "$obj DOS flags before: $before"
	[[ "$before" == *offline* || "$before" == *nodump* ]] && \
	    log_fail "$obj already has offline or nodump: $before"
	[[ "$(iflags $TESTDIR/$obj)" == *d* ]] && \
	    log_fail "$obj already has the d flag"
	[[ "$(projid $TESTDIR/$obj)" == "0" ]] || \
	    log_fail "$obj project ID is not 0: $(projid $TESTDIR/$obj)"

	# ZFS_IOC_SETDOSFLAGS
	log_mustnot_expect "Read-only file system" \
	    write_dos_attributes offline $BINDDIR/$obj
	log_mustnot_expect "Read-only file system" \
	    write_dos_attributes nodump $BINDDIR/$obj
	after=$(read_dos_attributes $TESTDIR/$obj)
	[[ "$after" == "$before" ]] || \
	    log_fail "$obj DOS flags changed through a read-only bind" \
	    "mount: '$before' -> '$after'"
	[[ "$(read_dos_attributes $BINDDIR/$obj)" == "$before" ]] || \
	    log_fail "$obj DOS flags differ through the bind mount"

	# FS_IOC_SETFLAGS
	log_mustnot_expect "Read-only file system" chattr +d $BINDDIR/$obj
	[[ "$(iflags $TESTDIR/$obj)" == *d* ]] && \
	    log_fail "$obj got the d flag through a read-only bind mount"

	# FS_IOC_FSSETXATTR
	log_mustnot_expect "Read-only file system" \
	    zfs project -p 1234 $BINDDIR/$obj
	[[ "$(projid $TESTDIR/$obj)" == "0" ]] || \
	    log_fail "$obj project ID changed through a read-only bind" \
	    "mount: 0 -> $(projid $TESTDIR/$obj)"
done

# ZFS_IOC_REWRITE needs a descriptor open for writing.
log_mustnot_expect "Read-only file system" zfs rewrite $BINDDIR/$FILE

# The same changes through the writable mount still work.
for obj in $FILE $DIR; do
	log_must write_dos_attributes offline $TESTDIR/$obj
	log_must eval "read_dos_attributes $TESTDIR/$obj | grep -q offline"
	log_must eval "read_dos_attributes $BINDDIR/$obj | grep -q offline"
	log_must write_dos_attributes nooffline $TESTDIR/$obj
	log_must chattr +d $TESTDIR/$obj
	[[ "$(iflags $TESTDIR/$obj)" == *d* ]] || \
	    log_fail "chattr +d $obj through the writable mount had no effect"
	log_must chattr -d $TESTDIR/$obj
	log_must zfs project -p 1234 $TESTDIR/$obj
	[[ "$(projid $TESTDIR/$obj)" == "1234" ]] || \
	    log_fail "zfs project -p $obj through the writable mount" \
	    "had no effect"
	log_must zfs project -C $TESTDIR/$obj
done
log_must zfs rewrite $TESTDIR/$FILE

log_pass "File attribute ioctls honour a read-only bind mount"
