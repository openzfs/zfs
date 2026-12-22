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
# Copyright (c) 2026, Patrick Domack. All rights reserved.
#

. $STF_SUITE/tests/functional/clonedup/clonedup.kshlib

#
# DESCRIPTION:
#	A verify read is an ordinary read, not a scan read.  When it
#	meets a bad copy on a mirror, the disk that holds the copy
#	counts a checksum error, ZFS posts a checksum ereport, and the
#	mirror repairs the copy from the good one.  The repair adds
#	nothing to the bytes the scan processed, and no disk gets the
#	scan bytes that zpool status shows as "(repairing)" while a
#	scan runs.
#
# STRATEGY:
#	1. On a two-way mirror, write a file and a copy of it.
#	2. Export the pool and write over block i of each file on
#	   side i % 2 of the mirror, so that each block has one bad
#	   copy.  In a run only the verify reads read level 0 blocks.
#	3. Import the pool, clear the event log and run.
#	4. Check that the disks counted checksum errors and healed
#	   some bytes, that a checksum ereport was posted, that every
#	   pair was cloned, that the scan processed 0 bytes and that
#	   no disk has scan bytes.
#
# A mirror reads one side, chosen by load and offset, so no test can
# send a verify read to the bad side.  Reads that keep to one side
# and reads that alternate between the sides both meet bad copies
# here, and a run that heals nothing fails the test.
#

verify_runnable "global"

function cleanup
{
	clonedup_cleanup
}

# A field of every vdev in zpool status -j, summed.  zpool status -j
# leaves out a field that is 0.
function sh_vdev_sum # key
{
	zpool status -j --json-int $TESTPOOL |
	    jq --arg p $TESTPOOL --arg k "$1" '[.pools[$p] | .. |
	    objects | select(has("vdev_type")) | .[$k] // 0] |
	    add // 0'
}

log_assert "a verify read's mirror repair is not a scan repair"
log_onexit cleanup

CD_VDEV=mirror
CD_NDISKS=2
clonedup_pool_create
clonedup_write /$TESTPOOL/a
clonedup_dup /$TESTPOOL/a /$TESTPOOL/b
clonedup_sync

# list_file_blocks prints each block once per side, side 0 first.
typeset bad=$(for f in a b; do list_file_blocks /$TESTPOOL/$f; done |
    awk '$1 == "L0" { k = n % 2; i = int(n / 2); n++
	if (k == i % 2) print $2, $3, $4 }')
typeset -i nbad=$(echo "$bad" | grep -c .)
log_note "bad copies to write: $nbad"
log_must [ $nbad -eq $((2 * CD_BLOCKS)) ]

log_must zpool export $TESTPOOL
echo "$bad" | while read path offset length; do
	log_must dd if=/dev/urandom of=$path bs=512 count=$length \
	    seek=$offset conv=notrunc status=none
done
log_must sync
log_must zpool import $TESTPOOL
log_must zpool events -c

clonedup_run
clonedup_jstat_is state FINISHED
typeset cksum=$(sh_vdev_sum checksum_errors)
log_note "checksum errors on the disks: $cksum"
clonedup_assert_counts "$cksum"
log_must [ $cksum -gt 0 ]
typeset nev=$(zpool events -H $TESTPOOL | awk '
    $NF == "ereport.fs.zfs.checksum" { n++ } END { print n + 0 }')
log_note "checksum ereports: $nev"
clonedup_assert_counts "$nev"
log_must [ $nev -gt 0 ]
typeset healed=$(sh_vdev_sum self_healed)
log_note "bytes the disks healed: $healed"
clonedup_assert_counts "$healed"
log_must [ $healed -gt 0 ]
clonedup_jstat_is processed 0
typeset scanned=$(sh_vdev_sum scan_processed)
log_note "scan bytes on the disks: $scanned"
clonedup_assert_counts "$scanned"
log_must [ $scanned -eq 0 ]
clonedup_jstat_is clonedup_applied $CD_BLOCKS
clonedup_check_shared $TESTPOOL a $TESTPOOL b "$(clonedup_all_blocks)"
log_must cmp /$TESTPOOL/a /$TESTPOOL/b
clonedup_leakcheck

log_pass "a verify read's mirror repair is not a scan repair"
