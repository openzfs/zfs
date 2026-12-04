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

#
# Copyright (c) 2026 by Will Rouesnel. All rights reserved.
#
#
# DESCRIPTION:
#	Extent sizes can be set without the project_quota feature, and
#	survive enabling it and setting a project ID later.
#
# STRATEGY:
#	1. On a pool without project_quota, pin a file and set a directory;
#	   check that a new file in the directory inherits the size and that
#	   data uses it.
#	2. Export and import, and check that the settings remain.
#	3. Enable project_quota, export and import, set a project ID on the
#	   files and directory, then export and import again.  Check the settings and project IDs.
#

. $STF_SUITE/tests/functional/fileblocksize/fileblocksize.kshlib

verify_runnable "global"

typeset nopq=nopq_$$
typeset vdir=$TEST_BASE_DIR/nopq018.d
typeset mnt=$TEST_BASE_DIR/nopq018
typeset -i prj=1018

function cleanup
{
	poolexists $nopq && destroy_pool $nopq
	rm -rf $vdir
	rmdir $mnt 2>/dev/null
}

function check_settings
{
	verify_ext $mnt/file extsize 8192
	verify_ext $mnt/dir extszinherit 16384
	verify_ext $mnt/dir/new extsize 16384
	verify_blksz $mnt/file 8192
	verify_blksz $mnt/dir/new 16384
}

log_onexit cleanup
log_assert "extent sizes can be set without project_quota"

log_must mkdir -p $vdir
log_must truncate -s $MINVDEVSIZE $vdir/vdev
log_must zpool create -o feature@project_quota=disabled -O mountpoint=none \
    $nopq $vdir/vdev
log_must zfs create -o mountpoint=$mnt $nopq/fs

log_must touch $mnt/file
log_must mkdir $mnt/dir
log_must extsize -s 8192 $mnt/file
log_must extsize -s 16384 $mnt/dir
log_must touch $mnt/dir/new
write_mib $mnt/file
write_mib $mnt/dir/new
check_settings

log_must zpool export $nopq
log_must zpool import -d $vdir $nopq
check_settings

log_must zpool set feature@project_quota=enabled $nopq
log_must zpool export $nopq
log_must zpool import -d $vdir $nopq
log_must zfs project -p $prj $mnt/file $mnt/dir $mnt/dir/new
log_must zpool export $nopq
log_must zpool import -d $vdir $nopq
check_settings
for f in $mnt/file $mnt/dir/new $mnt/dir; do
	[[ $(projid $f) == $prj ]] ||
	    log_fail "$f: project ID not $prj"
done

log_pass "extent sizes can be set without project_quota"
