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
#	A block written before a raidz expansion finished is read with the
#	expanded map, whose last row can have columns past the end of the
#	block.  When one copy of such a block cannot be reconstructed and
#	another copy is intact, the read must return the intact copy and the
#	damage must be reported and repaired.
#
# STRATEGY:
#	1. Create a raidz1 pool of three disks and a dataset with copies=2,
#	   and write a file of one 12K block.  At width 3 the block has two
#	   rows, and its second row has an empty column.
#	2. Attach a fourth disk and wait for the expansion.
#	3. Export the pool and overwrite every sector of the block's first
#	   copy.
#	4. Import the pool, read the file and scrub.  Verify that the file is
#	   intact and that checksum errors were counted.
#	5. Clear the errors and scrub again.  Verify that the first copy was
#	   repaired and that no data errors are listed.
#

typeset -r devdir=$TEST_BASE_DIR/raidz_expand_bad_copy

scrub_after_expand=$(get_tunable SCRUB_AFTER_EXPAND)

function cleanup
{
	poolexists "$TESTPOOL" && log_must_busy zpool destroy "$TESTPOOL"

	log_must rm -rf "$devdir"

	log_must set_tunable32 SCRUB_AFTER_EXPAND $scrub_after_expand
}

function cksum_errors # pool
{
	typeset -i n=0

	for i in {0..3}; do
		(( n += $(get_vdev_prop checksum_errors $1 $devdir/dev-$i) ))
	done
	echo $n
}

log_assert "Reading a block written before an expansion returns the" \
    "intact copy when another copy is damaged"
log_onexit cleanup

log_must mkdir -p $devdir
log_must set_tunable32 SCRUB_AFTER_EXPAND 0

for i in {0..3}; do
	log_must truncate -s 256M $devdir/dev-$i
done

log_must zpool create -f -o cachefile=none -o ashift=12 $TESTPOOL \
    raidz1 $devdir/dev-0 $devdir/dev-1 $devdir/dev-2
log_must zfs create -o copies=2 -o compression=off $TESTPOOL/fs
log_must dd if=/dev/urandom of=/$TESTPOOL/fs/file bs=12k count=1
typeset -r digest=$(xxh128digest /$TESTPOOL/fs/file)
typeset -r object=$(get_objnum /$TESTPOOL/fs/file)
log_must zpool sync $TESTPOOL

log_must zpool attach -w $TESTPOOL raidz1-0 $devdir/dev-3
log_must zpool export $TESTPOOL

#
# The block's two copies, as vdev:offset:asize in hex.
#
set -A dva $(zdb -e -p $devdir -dddddd $TESTPOOL/fs $object | \
    awk '$2 == "L0" { print $3, $4 }')
(( ${#dva[@]} == 2 )) || log_fail "no block with two copies: ${dva[*]}"
typeset off=${dva[0]#*:}
off=${off%%:*}
typeset -i first=$((16#$off / 4096))
typeset -i count=$((16#${dva[0]##*:} / 4096))
log_note "first copy ${dva[0]}: sectors $first to $((first + count - 1))"

#
# The expansion has moved every row.  Sector s of the vdev is now on disk
# s % 4, at byte offset 4M (the labels and boot area) + (s / 4) * 4k.
#
for ((s = first; s < first + count; s++)); do
	log_must dd conv=notrunc if=/dev/urandom of=$devdir/dev-$((s % 4)) \
	    bs=4k seek=$((1024 + s / 4)) count=1
done

log_must zpool import -o cachefile=none -d $devdir $TESTPOOL
[[ $(xxh128digest /$TESTPOOL/fs/file) == $digest ]] || \
    log_fail "the file differs after the damage"
log_must zpool scrub -w $TESTPOOL
[[ $(xxh128digest /$TESTPOOL/fs/file) == $digest ]] || \
    log_fail "the file differs after the scrub"
(( $(cksum_errors $TESTPOOL) > 0 )) || \
    log_fail "no checksum errors counted for the damaged copy"

log_must zpool clear $TESTPOOL
log_must zpool scrub -w $TESTPOOL
(( $(cksum_errors $TESTPOOL) == 0 )) || \
    log_fail "checksum errors after the repair"
log_must check_pool_status $TESTPOOL "errors" "No known data errors"

log_pass "A damaged copy of a block written before an expansion is" \
    "reported and repaired."
