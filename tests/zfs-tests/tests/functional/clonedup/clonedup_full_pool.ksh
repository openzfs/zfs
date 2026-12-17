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
#	A full pool gets no clones.  The run counts every pair it
#	could not clone as a policy skip and changes no file.  Once
#	there is room again, a run clones the same pairs.
#
# STRATEGY:
#	1. On a pool of one file vdev, write a file and a byte copy in
#	   h, and a 4M file p.  Fill a dataset with clonedup=off until
#	   a write fails, twice, with a sync after each.  Remove p and
#	   write a single 16M block.  The pool checks the space in use
#	   before a write against its limit, not the write itself, so
#	   it takes the whole block and ends some 12M over the limit.
#	2. A run clones nothing, skips every pair for policy, and
#	   both files still read back.
#	3. Remove the fill and the 16M block.  A -f run clones every
#	   pair.
#

verify_runnable "global"

typeset vdev=$TEST_BASE_DIR/clonedup_full_pool.v

function cleanup
{
	clonedup_cleanup
	rm -f $vdev
}

log_assert "a full pool gets no clones"
log_onexit cleanup

typeset all="$(clonedup_all_blocks)"
typeset -i i

log_must truncate -s $MINVDEVSIZE $vdev
log_must zpool create -f -o feature@clonedup=enabled \
    -o clonedup_table=$CD_TABLE -O recordsize=128k \
    -O compression=off $TESTPOOL $vdev
log_must zfs create $TESTPOOL/h
log_must zfs create -o clonedup=off $TESTPOOL/f
log_must zfs create -o recordsize=16M $TESTPOOL/f/big
clonedup_write /$TESTPOOL/h/a
clonedup_dup /$TESTPOOL/h/a /$TESTPOOL/h/b
log_must dd if=/dev/zero of=/$TESTPOOL/f/p bs=1048576 count=4 \
    status=none
clonedup_sync

# dd runs until the pool refuses a write
for ((i = 0; i < 2; i++)); do
	log_mustnot dd if=/dev/zero of=/$TESTPOOL/f/fill$i \
	    bs=1048576 status=none
	clonedup_sync
done
log_must rm /$TESTPOOL/f/p
clonedup_sync
log_must zpool sync $TESTPOOL
log_must zpool sync $TESTPOOL
# one transaction under the limit takes the pool 12M over it
log_must dd if=/dev/zero of=/$TESTPOOL/f/big/x bs=16777216 \
    count=1 conv=notrunc status=none
clonedup_sync
log_note "$(get_prop available $TESTPOOL) bytes available"

clonedup_run
clonedup_jstat_is clonedup_applied 0
clonedup_check_skips 0 0 0 0 $CD_BLOCKS 0
clonedup_check_shared $TESTPOOL/h a $TESTPOOL/h b ""
log_must cmp /$TESTPOOL/h/a /$TESTPOOL/h/b

log_must rm -f /$TESTPOOL/f/fill0 /$TESTPOOL/f/fill1 \
    /$TESTPOOL/f/big/x
clonedup_sync
# what the removal freed stays deferred for two more txgs
log_must zpool sync $TESTPOOL
log_must zpool sync $TESTPOOL
clonedup_run -f
clonedup_jstat_is clonedup_applied $CD_BLOCKS
clonedup_check_skips 0 0 0 0 0 0
clonedup_check_shared $TESTPOOL/h a $TESTPOOL/h b "$all"
log_must cmp /$TESTPOOL/h/a /$TESTPOOL/h/b
clonedup_leakcheck

log_pass "a full pool gets no clones"
