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
#	A resilver of a raidz or dRAID child that was offline skips the
#	child's columns of the blocks it lacks. When such a block fails its
#	checksum because a second child returns bad data, every column is
#	read, the stale one of the resilvered child too. The reconstruction
#	repairs both columns, but only the second child has a checksum
#	error. The resilvered child's copy is stale, and its DTL says so.
#
# STRATEGY:
#	1. Create a raidz2 (then a draid2) pool of five disks.
#	2. Offline disk 3 and write a file.
#	3. Pause the scan, online disk 3, and corrupt every read of disk 1.
#	4. Resume the scan and wait for the resilver.
#	5. Disk 1 has checksum errors, disk 3 has none, the file reads back
#	   intact, and a scrub finds no data errors.
#

verify_runnable "global"

typeset -r devdir=$TEST_BASE_DIR/raidz_stale_cksum
set -A disks

function cleanup
{
	zinject -c all > /dev/null 2>&1
	set_tunable32 SCAN_SUSPEND_PROGRESS 0
	poolexists "$TESTPOOL" && destroy_pool "$TESTPOOL"
	rm -rf "$devdir"
}

log_onexit cleanup

log_assert "A resilver does not count a checksum error for the stale copy " \
    "of the child it resilvers"

log_must mkdir -p $devdir
for i in {0..4}; do
	disks[$i]=$devdir/dev-$i
done

for type in "raidz2" "draid2:2d:5c:1s"; do
	for i in {0..4}; do
		log_must truncate -s 256M ${disks[$i]}
	done
	log_must zpool create -f -o cachefile=none -O compression=off \
	    $TESTPOOL $type ${disks[@]}

	log_must zpool offline $TESTPOOL ${disks[3]}
	log_must dd if=/dev/urandom of=/$TESTPOOL/file bs=1M count=8
	typeset digest=$(xxh128digest /$TESTPOOL/file)
	log_must zpool sync $TESTPOOL

	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 1
	log_must zpool online $TESTPOOL ${disks[3]}
	log_must zinject -d ${disks[1]} -e corrupt -T read -f 100 $TESTPOOL
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
	log_must zpool wait -t resilver $TESTPOOL
	log_must zinject -c all

	typeset -i bad=$(get_vdev_prop checksum_errors $TESTPOOL ${disks[1]})
	typeset -i stale=$(get_vdev_prop checksum_errors $TESTPOOL ${disks[3]})
	(( bad > 0 )) || log_fail "$type: no checksum errors on the bad disk"
	(( stale == 0 )) || log_fail "$type: $stale checksum errors on the" \
	    "resilvered disk"

	[[ $(xxh128digest /$TESTPOOL/file) == $digest ]] || \
	    log_fail "$type: the file differs after the resilver"
	log_must zpool scrub -w $TESTPOOL
	log_must check_pool_status $TESTPOOL "errors" "No known data errors"

	log_must destroy_pool $TESTPOOL
	log_must rm -f ${disks[@]}
done

log_pass "A resilver does not count a checksum error for the stale copy " \
    "of the child it resilvers"
