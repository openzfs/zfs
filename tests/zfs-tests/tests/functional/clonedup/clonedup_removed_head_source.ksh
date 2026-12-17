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
. $STF_SUITE/tests/functional/removal/removal.kshlib

#
# DESCRIPTION:
#	A snapshot taken after a walk, and a clone of it, can share a
#	source's pointer.  A sync in the clone can move the clone's
#	copy off a removed vdev while the head keeps the old DVA.  A
#	clone of the head's pointer would then count in the BRT
#	under the old DVA, and a free of the moved copy would free
#	the block under the new one.  So a run whose walk saw a
#	head's block on a live vdev must not clone it once that vdev
#	is removed.
#
# STRATEGY:
#	1. Make a pool of two file vdevs.  With only the second
#	   allocating, write RH_N blocks as o in src.  With only the
#	   first allocating, copy o to d in dst.
#	2. Park a run in its apply phase, so its walk has indexed o's
#	   blocks on a live vdev.
#	3. Remove the second vdev and wait.  o's pointers stay on it.
#	4. Let the run go.  Every pair must be stale, and d must keep
#	   its blocks.
#	5. Overwrite o and sync twice, so its old blocks are freed.
#	   d must read back as written, and zdb must find no leak.
#

verify_runnable "global"

typeset -ri RH_N=4
typeset va=$TEST_BASE_DIR/clonedup_removed_head_source.a
typeset vb=$TEST_BASE_DIR/clonedup_removed_head_source.b
typeset want=$TEST_BASE_DIR/clonedup_removed_head_source.d

function cleanup
{
	log_must restore_tunable CLONEDUP_APPLY_ENABLED
	clonedup_cleanup
	rm -f $va $vb $want
}

# The top-level vdev of block k of a file.
function rh_vdev # ds file k
{
	clonedup_file_blocks $1 $2 |
	    awk -v k=$3 '$1 == k { split($2, d, ":"); print d[1] }'
}

log_assert "a head's block on a removed vdev is no source"
log_onexit cleanup
log_must save_tunable CLONEDUP_APPLY_ENABLED

typeset -i k

log_must truncate -s 512m $va
log_must truncate -s $MINVDEVSIZE $vb
log_must zpool create -f -o feature@clonedup=enabled \
    -o clonedup_table=$CD_TABLE -O recordsize=128k \
    -O compression=off $TESTPOOL $va $vb
log_must zfs create $TESTPOOL/src
log_must zfs create $TESTPOOL/dst
log_must zpool set allocating=off $TESTPOOL $va
clonedup_write /$TESTPOOL/src/o $RH_N
clonedup_sync
log_must zpool set allocating=on $TESTPOOL $va
log_must zpool set allocating=off $TESTPOOL $vb
clonedup_dup /$TESTPOOL/src/o /$TESTPOOL/dst/d
clonedup_sync
log_must zpool set allocating=on $TESTPOOL $vb
log_must cp /$TESTPOOL/dst/d $want
for ((k = 0; k < RH_N; k++)); do
	log_must [ "$(rh_vdev $TESTPOOL/src o $k)" = 1 ]
	log_must [ "$(rh_vdev $TESTPOOL/dst d $k)" = 0 ]
done

log_must set_tunable32 CLONEDUP_APPLY_ENABLED 0
log_must zpool clonedup $TESTPOOL
clonedup_wait_applying

log_must zpool remove $TESTPOOL $vb
log_must wait_for_removal $TESTPOOL
for ((k = 0; k < RH_N; k++)); do
	log_must [ "$(rh_vdev $TESTPOOL/src o $k)" = 1 ]
done

log_must set_tunable32 CLONEDUP_APPLY_ENABLED 1
log_must zpool wait -t clonedup $TESTPOOL

clonedup_jstat_is state FINISHED
clonedup_jstat_is clonedup_applied 0
clonedup_check_skips 0 $RH_N 0 0 0 0
for ((k = 0; k < RH_N; k++)); do
	log_must [ "$(rh_vdev $TESTPOOL/dst d $k)" = 0 ]
done

log_must dd if=/dev/urandom of=/$TESTPOOL/src/o bs=$CD_BS \
    count=$RH_N conv=notrunc status=none
# the second sync frees what the first deferred
clonedup_sync
clonedup_sync
log_must cmp /$TESTPOOL/dst/d $want
clonedup_leakcheck

log_pass "a head's block on a removed vdev is no source"
