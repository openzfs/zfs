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

. $STF_SUITE/tests/functional/idmap_mount/idmap_mount_common.kshlib

#
# DESCRIPTION:
#	The owner of a file through an idmapped mount can change its flags
#	with chattr there, and a user who owns it only outside the mount
#	can't.
#
# STRATEGY:
#	1. Create a file owned by UID1 and idmap-mount its directory with
#	   UID1 mapped to UID2.
#	2. As UID2, set and clear FS_NODUMP_FL with chattr on the idmapped
#	   mount, and check the flag on the file.
#	3. As UID1, check that chattr on the idmapped mount fails.
#

verify_runnable "global"

export WORKDIR=$TESTDIR/idmap_test
export IDMAPDIR=$TESTDIR/idmap_dest

function cleanup
{
	if mountpoint $IDMAPDIR; then
		log_must umount $IDMAPDIR
	fi
	log_must rm -rf $IDMAPDIR $WORKDIR
}

log_onexit cleanup

if ! idmap_util -c $TESTDIR; then
	log_unsupported "Idmap mount not supported."
fi

function chattr_as
{
	typeset uid=$1 gid=$2
	shift 2
	setpriv --reuid=$uid --regid=$gid --clear-groups chattr "$@"
}

log_must mkdir -p $WORKDIR $IDMAPDIR
log_must touch $WORKDIR/file1
log_must chown -R $UID1:$GID1 $WORKDIR
log_must idmap_util -m "u:${UID1}:${UID2}:1" -m "g:${GID1}:${GID2}:1" \
    $WORKDIR $IDMAPDIR

log_must chattr_as $UID2 $GID2 +d $IDMAPDIR/file1
log_must eval "lsattr $WORKDIR/file1 | awk '{print \$1}' | grep -q d"
log_must chattr_as $UID2 $GID2 -d $IDMAPDIR/file1
log_mustnot eval "lsattr $WORKDIR/file1 | awk '{print \$1}' | grep -q d"

log_mustnot chattr_as $UID1 $GID1 +d $IDMAPDIR/file1
log_mustnot eval "lsattr $WORKDIR/file1 | awk '{print \$1}' | grep -q d"

log_pass "Flags can be changed by the owner through an idmapped mount."
