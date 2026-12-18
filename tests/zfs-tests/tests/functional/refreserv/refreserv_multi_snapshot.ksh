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
# Copyright (c) 2026 by TrueNAS. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/refreserv/refreserv.cfg

#
# DESCRIPTION:
#	A multi-snapshot must have space for the refreservations of all
#	its datasets together, not only for each of them individually.
#
# STRATEGY:
#	1. Create a parent filesystem with a quota and two children with
#	   refreservations, leaving the parent enough space to snapshot
#	   either child, but not both.
#	2. Fill the children, so their unique space is within refreservation.
#	3. Verify a recursive snapshot fails and creates no snapshots.
#	4. Verify one child can be snapshotted, but then not the other.
#	5. Verify the parent is not over its quota.
#	6. If channel programs are supported, raise the quota just enough
#	   for both snapshots and verify a channel program can create them
#	   one after another in one txg.
#

verify_runnable "both"

function cleanup
{
	destroy_dataset "$parent" "-rf"
	rm -f $zcp
}

log_assert "Multi-snapshot accounts refreservations of all its datasets"
log_onexit cleanup

parent=$TESTPOOL/$TESTFS/parent
mb=$((1024 * 1024))
refresv=$((64 * mb))
quota=$((2 * refresv + 64 * mb))
fill=48
zcp=$TEST_BASE_DIR/refreserv_multi_snapshot.zcp

log_must zfs create -o quota=$quota $parent
for c in c1 c2; do
	log_must zfs create -o refreservation=$refresv $parent/$c
	mntpnt=$(get_prop mountpoint $parent/$c)
	log_must dd if=/dev/urandom of=$mntpnt/$TESTFILE bs=1M count=$fill
done
sync_pool $TESTPOOL

log_mustnot zfs snapshot -r $parent@snap
for ds in $parent $parent/c1 $parent/c2; do
	log_mustnot datasetexists $ds@snap
done

log_must zfs snapshot $parent/c1@snap
log_mustnot zfs snapshot $parent/c2@snap

used=$(get_prop used $parent)
if [[ $used -gt $quota ]]; then
	log_fail "$parent used $used is over its quota $quota"
fi

# Each check must see the earlier snapshots charged only once.
if zcp_support $TESTPOOL; then
	log_must zfs destroy $parent/c1@snap
	log_must zfs set quota=$((2 * refresv + 2 * fill * mb + 16 * mb)) \
	    $parent
	cat > $zcp <<-EOF
		args = ...
		for _, snap in ipairs(args["argv"]) do
			err = zfs.sync.snapshot(snap)
			if err ~= 0 then
				error(snap .. ": " .. err)
			end
		end
	EOF
	log_must zfs program $TESTPOOL $zcp $parent/c1@snap $parent/c2@snap
	for ds in $parent/c1 $parent/c2; do
		log_must datasetexists $ds@snap
	done
else
	log_note "Channel programs are unavailable, skipping step 6"
fi

log_pass "Multi-snapshot accounts refreservations of all its datasets"
