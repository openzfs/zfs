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
. $STF_SUITE/tests/functional/removal/removal.kshlib

#
# DESCRIPTION:
#	A read of a removed vdev at a range that its mapping doesn't
#	cover fails with a checksum error, at the first level of the
#	remap and at a nested one, and zdb lives to report it.  A read
#	of a mapped range still succeeds.
#
# STRATEGY:
#	1. Make a pool of one file vdev, a, and write a file, so
#	   that every block of it is on a.  Add a second vdev, b,
#	   find a block of the file on a, and remove a.
#	2. Export the pool.  zdb -R reads that block through a's
#	   mapping, which must succeed.  It reads a near its end, past
#	   anything the file used, which must fail.
#	3. Import, add a vdev c, delete the file and sync, so that b
#	   frees its copy of the block, and remove b with condensing
#	   off, so that a's mapping keeps the block's entry.
#	4. Export, and zdb -R reads the block on a again.  a's mapping
#	   points into b, whose own mapping no longer covers it, so
#	   the read must fail.
#

verify_runnable "global"

typeset UR_POOL=unmapped_pool
typeset UR_A=$TEST_BASE_DIR/ur_a UR_B=$TEST_BASE_DIR/ur_b
typeset UR_C=$TEST_BASE_DIR/ur_c

function cleanup
{
	poolexists $UR_POOL && destroy_pool $UR_POOL
	log_must restore_tunable CONDENSE_INDIRECT_VDEVS_ENABLE
	rm -f $UR_A $UR_B $UR_C
}

# Read vdev 0 of the exported pool at "$1" with zdb -R, and print
# zdb's exit status and the result line.  A status of 128 or more
# means zdb died.
function ur_read # offset:size
{
	typeset out
	out=$(zdb -e -p $TEST_BASE_DIR -R $UR_POOL "0:$1" 2>&1)
	typeset rc=$?
	echo "$rc $(echo "$out" | grep -v '^Found vdev' | tail -1)"
}

log_assert "a read of an unmapped range of a removed vdev fails" \
    "cleanly"
log_onexit cleanup
log_must save_tunable CONDENSE_INDIRECT_VDEVS_ENABLE

log_must truncate -s $MINVDEVSIZE $UR_A $UR_B $UR_C
log_must zpool create -f $UR_POOL $UR_A
log_must dd if=/dev/urandom of=/$UR_POOL/f bs=128k count=32 \
    status=none
sync_pool $UR_POOL
log_must zpool add -f $UR_POOL $UR_B
typeset obj=$(get_objnum /$UR_POOL/f)
# A bare pool name would dump the MOS object, so name the root
# dataset.
typeset dva=$(zdb -ddddd $UR_POOL/ $obj |
    awk '$2 == "L0" && $3 ~ /^0:/ {print $3; exit}')
[[ -n $dva ]] || log_fail "no block of the file on vdev 0"
typeset blk=${dva#0:}
log_note "block on a: $blk"

log_must zpool remove $UR_POOL $UR_A
wait_for_removal $UR_POOL
typeset -i asize=$(zdb -C $UR_POOL |
    awk '/asize:/ {print $2; exit}')
(( asize > 0 )) || log_fail "no asize for vdev 0"
typeset far=$(printf '%x' $(( (asize - 2 * 131072) & ~131071 )))
log_must zpool export $UR_POOL

set -- $(ur_read $blk)
log_note "mapped read: $*"
(( $1 < 128 )) || log_fail "zdb died reading a mapped range"
[[ $* == *failed* ]] && log_fail "a mapped read failed: $*"

set -- $(ur_read $far:20000)
log_note "unmapped read: $*"
(( $1 < 128 )) || log_fail "zdb died reading an unmapped range"
[[ $* == *failed* ]] || log_fail "an unmapped read did not fail: $*"

log_must zpool import -d $TEST_BASE_DIR $UR_POOL
log_must set_tunable32 CONDENSE_INDIRECT_VDEVS_ENABLE 0
log_must zpool add -f $UR_POOL $UR_C
log_must rm /$UR_POOL/f
sync_pool $UR_POOL true
sync_pool $UR_POOL true
log_must zpool remove $UR_POOL $UR_B
wait_for_removal $UR_POOL
log_must zpool export $UR_POOL

set -- $(ur_read $blk)
log_note "read through two mappings: $*"
(( $1 < 128 )) || log_fail "zdb died reading through two mappings"
[[ $* == *failed* ]] ||
    log_fail "a read b's mapping no longer covers did not fail: $*"

log_must zpool import -d $TEST_BASE_DIR $UR_POOL
log_pass "a read of an unmapped range of a removed vdev fails" \
    "cleanly"
