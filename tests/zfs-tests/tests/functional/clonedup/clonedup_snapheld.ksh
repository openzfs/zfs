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
#	A block held by a snapshot is the surviving copy.  A live
#	file's block that a snapshot also holds is redirected onto
#	the survivor.
#
#	The apply redirects a snapshot's blocks in its head, so two
#	workers can take the blocks of one head, one through the
#	head and one through its snapshot.  The last part of the
#	test unmounts such a head and runs two workers that wait
#	SH_DELAY ms before they queue each block.  Whichever worker
#	finds the head owned by the other waits for it, so no pair
#	counts as busy, and a worker waited for the other.
#

verify_runnable "global"

typeset -ri SH_NBLK=8
typeset -ri SH_DELAY=500

function cleanup
{
	log_must restore_tunable CLONEDUP_APPLY_TXG_DELAY
	poolexists $TESTPOOL &&
	    zpool clonedup -s $TESTPOOL 2>/dev/null
	log_must restore_tunable CLONEDUP_APPLY_ENABLED
	log_must restore_tunable CLONEDUP_APPLY_THREADS
	clonedup_cleanup
}

log_assert "snapshot-held blocks are sources, heads are redirected"
log_onexit cleanup
log_must save_tunable CLONEDUP_APPLY_TXG_DELAY
log_must save_tunable CLONEDUP_APPLY_ENABLED
log_must save_tunable CLONEDUP_APPLY_THREADS

clonedup_pool_create
clonedup_write /$TESTPOOL/a
clonedup_sync
log_must zfs snapshot $TESTPOOL@s1

# a is held by s1: g must be redirected onto a, never the reverse.
clonedup_dup /$TESTPOOL/a /$TESTPOOL/g
clonedup_sync
clonedup_run
clonedup_check_shared $TESTPOOL a $TESTPOOL g "$(clonedup_all_blocks)"
clonedup_check_shared $TESTPOOL@s1 a $TESTPOOL a \
    "$(clonedup_all_blocks)"

# h is held by s2 as well: the head copy is redirected, s2 keeps it.
clonedup_dup /$TESTPOOL/a /$TESTPOOL/h
clonedup_sync
log_must zfs snapshot $TESTPOOL@s2
# written since s2, so the run may still rewrite the pool's root
clonedup_write /$TESTPOOL/n 1
clonedup_sync
clonedup_run
clonedup_check_shared $TESTPOOL a $TESTPOOL h "$(clonedup_all_blocks)"
clonedup_check_shared $TESTPOOL@s2 h $TESTPOOL h ""
clonedup_jstat_is clonedup_saved_snapheld \
    $((CD_BLOCKS * $(clonedup_blk_asize $TESTPOOL a)))
# zpool status -j reports the same saved total as the plain output.
typeset line=$(zpool status $TESTPOOL | grep 'clonedup completed')
typeset nice=$(zpool status -j $TESTPOOL | jq -r --arg p $TESTPOOL \
    '.pools[$p].scan_stats | "\(.clonedup_saved) saved" +
    " (\(.clonedup_saved_snapheld) held by snapshots)"')
log_note "status: '$line', status -j: '$nice'"
[[ $line == *", $nice in "* || $line == *", $nice, skipped "* ]] ||
    log_fail "zpool status -j does not match the scan line"
typeset alloc_before=$(zpool get -Hpo value allocated $TESTPOOL)
log_must zfs destroy $TESTPOOL@s2
clonedup_sync
typeset alloc_after=$(zpool get -Hpo value allocated $TESTPOOL)
clonedup_assert_counts "$alloc_before" "$alloc_after"
log_must [ $alloc_after -lt $alloc_before ]
clonedup_leakcheck

# An unmounted head h with blocks of its own and blocks its snapshot
# holds, on two workers.  z's snapshot makes z's copies the sources.
destroy_pool $TESTPOOL
clonedup_pool_create
log_must set_tunable32 CLONEDUP_APPLY_THREADS 2
log_must zfs create $TESTPOOL/z
log_must zfs create $TESTPOOL/h
clonedup_write /$TESTPOOL/z/s $SH_NBLK
clonedup_write /$TESTPOOL/z/n $SH_NBLK
clonedup_sync
log_must zfs snapshot $TESTPOOL/z@s
clonedup_dup /$TESTPOOL/z/s /$TESTPOOL/h/s
clonedup_sync
log_must zfs snapshot $TESTPOOL/h@s
clonedup_dup /$TESTPOOL/z/n /$TESTPOOL/h/n
clonedup_sync
log_must zfs unmount $TESTPOOL/h

log_must set_tunable32 CLONEDUP_APPLY_TXG_DELAY $SH_DELAY
log_must set_tunable32 CLONEDUP_APPLY_ENABLED 0
log_must zpool clonedup $TESTPOOL
clonedup_wait_applying
typeset s0=$(clonedup_kstat sibling_waits)
clonedup_assert_counts "$s0"
log_must set_tunable32 CLONEDUP_APPLY_ENABLED 1
log_must zpool wait -t clonedup $TESTPOOL
log_must set_tunable32 CLONEDUP_APPLY_TXG_DELAY 0

clonedup_jstat_is state FINISHED
log_must [ $(clonedup_kstat sibling_waits) -gt $s0 ]
clonedup_jstat_is clonedup_applied $((2 * SH_NBLK))
clonedup_check_skips 0 0 0 0 0 0
log_must zfs mount $TESTPOOL/h
log_must cmp /$TESTPOOL/z/s /$TESTPOOL/h/s
log_must cmp /$TESTPOOL/z/n /$TESTPOOL/h/n
clonedup_check_shared $TESTPOOL/z s $TESTPOOL/h s \
    "$(clonedup_all_blocks $SH_NBLK)"
clonedup_check_shared $TESTPOOL/z n $TESTPOOL/h n \
    "$(clonedup_all_blocks $SH_NBLK)"
clonedup_leakcheck

log_pass "snapshot-held blocks are sources, heads are redirected"
