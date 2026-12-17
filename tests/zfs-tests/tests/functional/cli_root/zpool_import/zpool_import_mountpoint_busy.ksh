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
# zpool import warns about a file system that will be mounted over a
# directory that is already a mount point, and not when -R puts it
# elsewhere or when the directory is not a mount point.
#
# STRATEGY:
# 1. Mount a file system of one pool at a directory.
# 2. Export a second pool whose file system has that mountpoint.
# 3. Import it: the warning names the file system and the directory.
# 4. Import it again with -R: no warning.
# 5. Import it again with the first file system unmounted: no warning.
#

verify_runnable "global"

BUSY="$TEST_BASE_DIR/busy"
VDEV1="$TEST_BASE_DIR/busy-vdev1"
VDEV2="$TEST_BASE_DIR/busy-vdev2"
ALTROOT="$TEST_BASE_DIR/busy-altroot"
ERR="$TEST_BASE_DIR/busy-stderr"

function cleanup
{
	destroy_pool $TESTPOOL2
	destroy_pool $TESTPOOL1
	rm -rf $VDEV1 $VDEV2 $BUSY $ALTROOT $ERR
}

log_assert "zpool import warns when a mountpoint is already a mount point"
log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $VDEV1 $VDEV2
log_must zpool create -O mountpoint=none $TESTPOOL1 $VDEV1
log_must zfs create -o mountpoint=$BUSY $TESTPOOL1/fs
log_must zpool create -O mountpoint=none $TESTPOOL2 $VDEV2
log_must zfs create -o mountpoint=$BUSY -o canmount=noauto $TESTPOOL2/fs
log_must zfs set canmount=on $TESTPOOL2/fs
log_must zpool export $TESTPOOL2

log_must eval "zpool import -d $TEST_BASE_DIR $TESTPOOL2 2>$ERR"
cat $ERR
log_must grep -q "'$TESTPOOL2/fs' will be mounted over '$BUSY'" $ERR
log_must zpool export $TESTPOOL2

log_must eval "zpool import -d $TEST_BASE_DIR -R $ALTROOT $TESTPOOL2 2>$ERR"
cat $ERR
log_mustnot grep -q "will be mounted over" $ERR
log_must zpool export $TESTPOOL2

log_must zfs unmount $TESTPOOL1/fs
log_must eval "zpool import -d $TEST_BASE_DIR $TESTPOOL2 2>$ERR"
cat $ERR
log_mustnot grep -q "will be mounted over" $ERR

log_pass "zpool import warns when a mountpoint is already a mount point"
