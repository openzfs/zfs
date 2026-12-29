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

. $STF_SUITE/tests/functional/upgrade/upgrade_common.kshlib

#
# DESCRIPTION:
#	Project 0 (no project ID) is accounted on a pool that enables
#	feature@project_quota by upgrade, as on a pool created with it.
#	Every object is charged to its user and to its project alike, so
#	the project totals must equal the user totals, and no project may
#	underflow when objects created before the upgrade move to another
#	project or are removed.
#
# STRATEGY:
#	1. Create a pool with feature@project_quota disabled, and files,
#	   a directory and an xattr in a filesystem.
#	2. Upgrade the pool and remount: the feature becomes active, and
#	   project 0 holds the user totals.
#	3. Move a file to project 111, write a new file, remove an old
#	   file: the project totals stay equal to the user totals.
#	4. A filesystem created after the upgrade, and the same after an
#	   export and import.
#	5. The same on a pool created with feature@project_quota.
#

verify_runnable "global"

typeset fs=$TESTPOOL/fs1
typeset newfs=$TESTPOOL/fs2

function cleanup
{
	destroy_pool $TESTPOOL
}

log_assert "project 0 is accounted after the project_quota upgrade"
log_onexit cleanup

#
# Fail unless the project totals of $1 equal its user totals, project 0
# is accounted, and no project's usage exceeds the user total.
#
function check_project_totals # fs label
{
	typeset fs=$1
	typeset label=$2
	typeset uused uobj pused pobj p0used p0obj

	sync_pool $TESTPOOL true
	uused=$(zfs userspace -Hp -o used $fs | awk '{s += $1} END {print s}')
	uobj=$(zfs userspace -Hp -o objused $fs | \
	    awk '{s += $1} END {print s}')
	zfs projectspace -Hp -o name,used,objused $fs | \
	    while read name used obj; do
		log_note "$label: $fs project $name used=$used objused=$obj"
	done
	pused=$(zfs projectspace -Hp -o used $fs | \
	    awk '{s += $1} END {print s}')
	pobj=$(zfs projectspace -Hp -o objused $fs | \
	    awk '{s += $1} END {print s}')
	p0used=$(zfs get -Hp -o value projectused@0 $fs)
	p0obj=$(zfs get -Hp -o value projectobjused@0 $fs)
	log_note "$label: $fs users used=$uused objused=$uobj," \
	    "projects used=$pused objused=$pobj"

	zfs projectspace -Hp -o used,objused $fs | awk -v u=$uused -v o=$uobj \
	    '$1 > u || $2 > o { bad = 1 } END { exit bad }' ||
	    log_fail "$label: a project of $fs exceeds the user totals" \
	    "($uused bytes, $uobj objects): underflow"
	[[ "$pused" == "$uused" && "$pobj" == "$uobj" ]] ||
	    log_fail "$label: $fs project totals $pused/$pobj !=" \
	    "user totals $uused/$uobj"
	(( p0used > 0 && p0obj > 0 )) ||
	    log_fail "$label: $fs project 0 not accounted: $p0used/$p0obj"
}

function populate # dir
{
	log_must mkdir $1/dir
	log_must set_xattr_stdin passwd $1/dir < /etc/passwd
	log_must dd if=/dev/urandom of=$1/file1 bs=64k count=2
	log_must dd if=/dev/urandom of=$1/file2 bs=64k count=3
	log_must mkfiles $1/dir/tf 20
}

function exercise # fs label
{
	typeset fs=$1
	typeset mnt=$(get_prop mountpoint $fs)

	log_must zfs project -p 111 -s $mnt/file1
	check_project_totals $fs "$2, file1 in project 111"
	[[ $(get_prop projectobjused@111 $fs) == 1 ]] ||
	    log_fail "$2: projectobjused@111 of $fs is not 1"

	log_must dd if=/dev/urandom of=$mnt/file3 bs=64k count=1
	check_project_totals $fs "$2, file3 written"

	log_must rm $mnt/file2
	check_project_totals $fs "$2, file2 removed"
}

# 1. A pool without feature@project_quota.
log_must zpool create -f -o feature@project_quota=disabled -m $TESTDIR \
    $TESTPOOL $TMPDEV
log_must zfs create -o xattr=sa $fs
populate $TESTDIR/fs1
log_must sync_pool $TESTPOOL true

# 2. Upgrade and remount.
log_must zpool upgrade $TESTPOOL
log_must zfs unmount $fs
log_must zfs mount $fs
wait_project_quota_active $TESTPOOL
check_project_totals $fs "upgraded pool"

# 3. Objects from before the upgrade move and go away.
exercise $fs "upgraded pool"

# 4. A new filesystem on the upgraded pool, and a cold reload.
log_must zfs create -o xattr=sa $newfs
populate $TESTDIR/fs2
check_project_totals $newfs "upgraded pool, new fs"
exercise $newfs "upgraded pool, new fs"
log_must zpool export $TESTPOOL
log_must zpool import -d $(dirname $TMPDEV) $TESTPOOL
check_project_totals $fs "upgraded pool, reimported"
check_project_totals $newfs "upgraded pool, new fs, reimported"
log_must zpool destroy $TESTPOOL

# 5. A pool created with feature@project_quota.
log_must zpool create -f -m $TESTDIR $TESTPOOL $TMPDEV
project_quota_active $TESTPOOL ||
    log_fail "feature@project_quota not active on a new pool"
log_must zfs create -o xattr=sa $fs
populate $TESTDIR/fs1
check_project_totals $fs "new pool"
exercise $fs "new pool"
log_must zpool export $TESTPOOL
log_must zpool import -d $(dirname $TMPDEV) $TESTPOOL
check_project_totals $fs "new pool, reimported"

log_pass "project 0 is accounted after the project_quota upgrade"
