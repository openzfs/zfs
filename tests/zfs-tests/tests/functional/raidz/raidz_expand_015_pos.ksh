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
#	A raidz expansion leaves stale copies of the reflowed data in the
#	free space of the old children.  With zfs_trim_on_add enabled, all
#	children of the vdev are trimmed once the expansion completes.
#
# STRATEGY:
#	1. Create a raidz1 pool with zfs_trim_on_add disabled and write some
#	   data, so that the reflow has something to copy.
#	2. Enable zfs_trim_on_add and attach a disk.
#	3. Wait for the expansion to complete.
#	4. Verify that the TRIM of all the children completes.
#

typeset -r devs=4
typeset -r dev_size_mb=512

typeset -a disks

function cleanup
{
	poolexists "$TESTPOOL" && log_must_busy zpool destroy "$TESTPOOL"

	for i in {1..$devs}; do
		log_must rm -f "$TEST_BASE_DIR/dev-$i"
	done

	log_must set_tunable32 TRIM_ON_ADD $trim_on_add
}

typeset trim_on_add=$(get_tunable TRIM_ON_ADD)
log_onexit cleanup

for i in {1..$devs}; do
	device=$TEST_BASE_DIR/dev-$i
	log_must truncate -s ${dev_size_mb}M $device
	disks[$i]=$device
done

log_must set_tunable32 TRIM_ON_ADD 0
log_must zpool create -f -o cachefile=none $TESTPOOL raidz1 ${disks[1..3]}
log_must file_write -o create -f /$TESTPOOL/file -b 1048576 -c 128 -d R
log_must zpool sync $TESTPOOL
for disk in ${disks[1..3]}; do
	zpool status -t $TESTPOOL | grep "$disk " | grep -q untrimmed || \
	    log_fail "$disk trimmed before the expansion"
done

log_must set_tunable32 TRIM_ON_ADD 1
log_must zpool attach $TESTPOOL raidz1-0 ${disks[4]}
log_must zpool wait -t raidz_expand $TESTPOOL

#
# The TRIM starts once the expansion completes.  Poll for it with a bounded
# wait, which also catches a TRIM left active without ever starting.
#
typeset -i waited=0
while ((waited < 300)); do
	typeset -i done=0
	for disk in ${disks[1..4]}; do
		zpool status -t $TESTPOOL | grep "$disk " | \
		    grep -q "trimmed, completed" && ((done += 1))
	done
	((done == devs)) && break
	sleep 1
	((waited += 1))
done
if ((done != devs)); then
	zpool status -t $TESTPOOL
	log_fail "Children not trimmed after the expansion"
fi

is_pool_scrubbing $TESTPOOL && wait_scrubbed $TESTPOOL
verify_pool $TESTPOOL

log_pass "All children are trimmed after a raidz expansion."
