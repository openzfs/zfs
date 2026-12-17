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
#	A walk indexes a block on a vdev being removed.  An overwrite
#	frees the block before the removal copies it, so no mapping of
#	the removed vdev covers its range.  The take of its pair finds
#	the new block, and the remap of the block it expects must
#	count the pair stale.
#
# STRATEGY:
#	1. Make a pool of two file vdevs.  With only the first
#	   allocating, write RU_N blocks as o in src.  With only the
#	   second allocating, copy o to d in dst.
#	2. Keep the removal from copying anything and remove the
#	   second vdev.
#	3. Park a run in its apply phase, so its walk has indexed d's
#	   blocks on the vdev being removed.
#	4. Overwrite block RU_K of d and sync twice, so its old block
#	   is freed before the removal reaches it.
#	5. Let the removal finish and the run go.  The pair of block
#	   RU_K must be stale and keep the new data, and every other
#	   block of d must go onto o's.
#

verify_runnable "global"

typeset -ri RU_N=8
typeset -ri RU_K=4
typeset va=$TEST_BASE_DIR/clonedup_removed_unmapped.a
typeset vb=$TEST_BASE_DIR/clonedup_removed_unmapped.b

function cleanup
{
	log_must set_tunable32 REMOVAL_SUSPEND_PROGRESS 0
	log_must restore_tunable CLONEDUP_APPLY_ENABLED
	clonedup_cleanup
	rm -f $va $vb
}

# The top-level vdev of block k of a file.
function ru_vdev # ds file k
{
	clonedup_file_blocks $1 $2 |
	    awk -v k=$3 '$1 == k { split($2, d, ":"); print d[1] }'
}

# Block k of a file, as cksum prints it.
function ru_sum # file k
{
	dd if=$1 bs=$CD_BS skip=$2 count=1 status=none | cksum
}

log_assert "a block freed before the removal copied it is stale"
log_onexit cleanup
log_must save_tunable CLONEDUP_APPLY_ENABLED

typeset -i k
typeset want="" sum

log_must truncate -s 512m $va
log_must truncate -s $MINVDEVSIZE $vb
log_must zpool create -f -o feature@clonedup=enabled \
    -o clonedup_table=$CD_TABLE -O recordsize=128k \
    -O compression=off $TESTPOOL $va $vb
log_must zfs create $TESTPOOL/src
log_must zfs create $TESTPOOL/dst
log_must zpool set allocating=off $TESTPOOL $vb
clonedup_write /$TESTPOOL/src/o $RU_N
clonedup_sync
log_must zpool set allocating=on $TESTPOOL $vb
log_must zpool set allocating=off $TESTPOOL $va
clonedup_dup /$TESTPOOL/src/o /$TESTPOOL/dst/d
clonedup_sync
log_must zpool set allocating=on $TESTPOOL $va
for ((k = 0; k < RU_N; k++)); do
	log_must [ "$(ru_vdev $TESTPOOL/src o $k)" = 0 ]
	log_must [ "$(ru_vdev $TESTPOOL/dst d $k)" = 1 ]
	((k == RU_K)) || want="$want $k"
done

log_must set_tunable32 REMOVAL_SUSPEND_PROGRESS 1
log_must zpool remove $TESTPOOL $vb
log_must set_tunable32 CLONEDUP_APPLY_ENABLED 0
log_must zpool clonedup $TESTPOOL
clonedup_wait_applying

log_must dd if=/dev/urandom of=/$TESTPOOL/dst/d bs=$CD_BS \
    seek=$RU_K count=1 conv=notrunc status=none
# the second sync frees what the first deferred
clonedup_sync
clonedup_sync
log_must [ "$(ru_vdev $TESTPOOL/dst d $RU_K)" = 0 ]
sum=$(ru_sum /$TESTPOOL/dst/d $RU_K)

log_must set_tunable32 REMOVAL_SUSPEND_PROGRESS 0
log_must wait_for_removal $TESTPOOL
log_must set_tunable32 CLONEDUP_APPLY_ENABLED 1
clonedup_bounded 120 zpool wait -t clonedup $TESTPOOL

clonedup_jstat_is state FINISHED
clonedup_jstat_is clonedup_applied $((RU_N - 1))
clonedup_check_skips 0 1 0 0 0 0
clonedup_check_shared $TESTPOOL/src o $TESTPOOL/dst d "${want# }"
log_must [ "$(ru_sum /$TESTPOOL/dst/d $RU_K)" = "$sum" ]
clonedup_leakcheck

log_pass "a block freed before the removal copied it is stale"
