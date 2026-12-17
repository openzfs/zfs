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
#	zfs receive -K tests a source's vdev when it queues the block
#	and again in the clone batch's transaction.  The batch skips
#	a source whose vdev was removed in between.  A sync of the
#	head's indirect block can move the head's pointer off that
#	vdev while the snapshot keeps the old DVA, and a clone of
#	that DVA would lose the block once the head's pointer is
#	freed.
#
# STRATEGY:
#	1. Make a pool of two file vdevs.  With only the second
#	   allocating, seed the table with a file in src@s and keep
#	   the stream of a third copy.
#	2. With only the first allocating, receive the stream with
#	   -K and hold its clone batch before it takes its txg.
#	3. Remove the second vdev and wait, then let the batch go.
#	4. The receive must clone nothing, and c must keep its blocks
#	   on the first vdev and read back as written.
#	5. Overwrite a and b, destroy src@s and sync twice.  c must
#	   still read back, and zdb must find no leak.
#

verify_runnable "global"

typeset va=$TEST_BASE_DIR/clonedup_recv_src_removed.a
typeset vb=$TEST_BASE_DIR/clonedup_recv_src_removed.b
typeset stream=$TEST_BASE_DIR/clonedup_recv_src_removed.stream
typeset keep=$TEST_BASE_DIR/clonedup_recv_src_removed.c
typeset rpid=""

function cleanup
{
	log_must restore_tunable CLONEDUP_RECV_ASSIGN_DELAY_MS
	[[ -n $rpid ]] && wait $rpid
	clonedup_cleanup
	rm -f $va $vb $stream $keep
}

# The top-level vdev of block k of a file.
function rs_vdev # ds file k
{
	clonedup_file_blocks $1 $2 |
	    awk -v k=$3 '$1 == k { split($2, d, ":"); print d[1] }'
}

log_assert "zfs receive -K clones no source on a removed vdev"
log_onexit cleanup
log_must save_tunable CLONEDUP_RECV_ASSIGN_DELAY_MS

typeset -i k t0 r0
typeset n0

log_must truncate -s 512m $va
log_must truncate -s $MINVDEVSIZE $vb
log_must zpool create -f -o feature@clonedup=enabled \
    -o clonedup_table=on -O recordsize=128k -O compression=off \
    $TESTPOOL $va $vb
log_must zpool set allocating=off $TESTPOOL $va
clonedup_table_seed $stream
log_must zpool set allocating=on $TESTPOOL $va
log_must zpool set allocating=off $TESTPOOL $vb
for ((k = 0; k < CD_BLOCKS; k++)); do
	log_must [ "$(rs_vdev $TESTPOOL/src@s a $k)" = 1 ]
done
log_must cp /$TESTPOOL/src/a $keep

t0=$(clonedup_kstat recv_table_clones)
r0=$(clonedup_kstat recv_miss_rejected)
n0=$(clonedup_dbgmsg_mark)
log_must set_tunable32 CLONEDUP_RECV_ASSIGN_DELAY_MS 600000
zfs recv -K $TESTPOOL/rcv < $stream &
rpid=$!
clonedup_wait_dbgmsg "waits before its txg" $n0 120

log_must zpool remove $TESTPOOL $vb
log_must wait_for_removal $TESTPOOL
log_must set_tunable32 CLONEDUP_RECV_ASSIGN_DELAY_MS 0
wait $rpid || log_fail "the receive failed"
rpid=""
clonedup_sync

clonedup_kstat_is recv_table_clones $t0
clonedup_kstat_is recv_miss_rejected $((r0 + CD_BLOCKS))
for ((k = 0; k < CD_BLOCKS; k++)); do
	log_must [ "$(rs_vdev $TESTPOOL/rcv c $k)" = 0 ]
done
log_must cmp /$TESTPOOL/rcv/c $keep

clonedup_write /$TESTPOOL/src/a
clonedup_write /$TESTPOOL/src/b
log_must zfs destroy $TESTPOOL/src@s
# the second sync frees what the first deferred
clonedup_sync
clonedup_sync
log_must cmp /$TESTPOOL/rcv/c $keep
clonedup_leakcheck

log_pass "zfs receive -K clones no source on a removed vdev"
