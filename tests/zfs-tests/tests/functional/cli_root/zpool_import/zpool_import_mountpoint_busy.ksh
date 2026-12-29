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
# zpool import warns about the file systems that it mounts over one that is
# already mounted, and only about those.
#
# STRATEGY:
# 1. Mount a file system of one pool at a directory, and make a second pool
#    whose file system has the same mountpoint.
# 2. Import the second pool: the warning names the file system and the
#    directory, also if the mountpoint ends in a slash.
# 3. Import it with file systems that are not mounted at that mountpoint: no
#    warning.
# 4. Import it with -R, also if the other root is a mount point: no warning.
# 5. Let the pool's root dataset have the mountpoint and canmount=noauto,
#    which does not keep it from being mounted: the warning is there.
# 6. Import it with nothing mounted at the directory: no warning.
#

verify_runnable "global"

typeset dir=$TEST_BASE_DIR/import_mountpoint_busy
typeset busy=$dir/mnt
typeset err=$dir/stderr
typeset pool1=mountpoint_busy1
typeset pool2=mountpoint_busy2

function cleanup
{
	poolexists $pool2 && destroy_pool $pool2
	poolexists $pool1 && destroy_pool $pool1
	rm -rf $dir
}

# Export and import $pool2; the arguments are for zpool import
function reimport
{
	log_must zpool export $pool2
	log_must eval "zpool import -d $dir $* $pool2 2>$err"
	log_note "$(<$err)"
}

function no_warning
{
	log_mustnot grep -q "will be mounted over" $err
}

log_onexit cleanup

log_assert "zpool import warns about mounting over a mounted file system"

log_must mkdir -p $dir
log_must truncate -s $MINVDEVSIZE $dir/vdev1 $dir/vdev2
log_must zpool create -O mountpoint=none $pool1 $dir/vdev1
log_must zfs create -o mountpoint=$busy $pool1/fs
log_must zpool create -O mountpoint=none $pool2 $dir/vdev2
log_must zfs create -u -o mountpoint=$busy $pool2/fs

reimport
log_must grep -q "'$pool2/fs' will be mounted over '$busy'" $err
log_must grep -q "export it and import it with -R" $err
log_must zfs set -u mountpoint=$busy/ $pool2/fs
reimport
log_must grep -q "'$pool2/fs' will be mounted over '$busy/'" $err

# Not mounted: canmount=noauto and what is below it, canmount=off
log_must zfs unmount $pool2/fs
log_must zfs set -u mountpoint=$busy $pool2/fs
log_must zfs set canmount=noauto $pool2/fs
log_must zfs create -u -o mountpoint=$busy $pool2/fs/child
reimport
no_warning
log_must mounted $pool1/fs
log_mustnot mounted $pool2/fs/child
log_must zfs destroy $pool2/fs/child
log_must zfs set canmount=off $pool2/fs
reimport
no_warning

log_must zfs set -u canmount=on $pool2/fs
reimport -R $dir/altroot
no_warning
log_must zfs set -u mountpoint=/ $pool2/fs
reimport -R $busy
no_warning

log_must zfs set -u canmount=off $pool2/fs
log_must zfs set canmount=noauto $pool2
log_must zfs set -u mountpoint=$busy $pool2
reimport
log_must grep -q "'$pool2' will be mounted over '$busy'" $err
log_must mounted $pool2

log_must zfs unmount $pool2
log_must zfs unmount $pool1/fs
reimport
no_warning
log_must mounted $pool2

log_pass "zpool import warns about mounting over a mounted file system"
