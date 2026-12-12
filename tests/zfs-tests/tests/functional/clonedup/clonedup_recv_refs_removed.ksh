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
#	zfs receive clones the block a DRR_CLONE record names.  When
#	the record names a block of the from-snapshot on a removed
#	vdev, the receive copies its data instead.  A sync of the
#	received dataset's indirect block can move its pointer off
#	that vdev while the snapshot keeps the old DVA, and a clone
#	of that DVA would lose the block once the moved pointer is
#	freed.
#
# STRATEGY:
#	1. Make a pool of two file vdevs.  With only the first
#	   allocating, write o in src, snapshot src@s and send it.
#	   With only the second allocating, receive it as dst and as
#	   enc/dst, an encrypted dataset.
#	2. Clone o into p and overwrite o's last block, snapshot
#	   src@s2 and send -k -i @s @s2.  p goes out as DRR_CLONE
#	   records into the from-snapshot, after o's write.
#	3. Remove the second vdev and wait.
#	4. Receive the incremental into both.  bcloneused must not
#	   change, p must read as in src, and no block of dst's p may
#	   sit on the removed vdev.
#	5. Overwrite o, destroy both snapshots and sync twice in each.
#	   p must still read back, and zdb must find no leak.
#

verify_runnable "global"

typeset -ri RR_N=4
typeset va=$TEST_BASE_DIR/clonedup_recv_refs_removed.a
typeset vb=$TEST_BASE_DIR/clonedup_recv_refs_removed.b
typeset full=$TEST_BASE_DIR/clonedup_recv_refs_removed.full
typeset incr=$TEST_BASE_DIR/clonedup_recv_refs_removed.incr
typeset want=$TEST_BASE_DIR/clonedup_recv_refs_removed.p
typeset pass=password

function cleanup
{
	clonedup_cleanup
	rm -f $va $vb $full $incr $want
}

# The top-level vdev of block k of a file.
function rr_vdev # ds file k
{
	clonedup_file_blocks $1 $2 |
	    awk -v k=$3 '$1 == k { split($2, d, ":"); print d[1] }'
}

log_assert "a received clone of a block on a removed vdev is a copy"
log_onexit cleanup

typeset d nc u0
typeset -i k

log_must truncate -s 512m $va
log_must truncate -s $MINVDEVSIZE $vb
log_must zpool create -f -o feature@clonedup=enabled \
    -o clonedup_table=$CD_TABLE -O recordsize=128k \
    -O compression=off $TESTPOOL $va $vb
log_must zfs create $TESTPOOL/src
log_must eval "echo $pass | zfs create -o encryption=on" \
    "-o keyformat=passphrase $TESTPOOL/enc"
log_must zpool set allocating=off $TESTPOOL $vb
clonedup_write /$TESTPOOL/src/o $RR_N
clonedup_sync
log_must zfs snapshot $TESTPOOL/src@s
log_must eval "zfs send $TESTPOOL/src@s > $full"
log_must zpool set allocating=on $TESTPOOL $vb
log_must zpool set allocating=off $TESTPOOL $va
for d in dst enc/dst; do
	log_must eval "zfs recv $TESTPOOL/$d < $full"
done
clonedup_sync
log_must zpool set allocating=on $TESTPOOL $va
for ((k = 0; k < RR_N; k++)); do
	log_must [ "$(rr_vdev $TESTPOOL/dst@s o $k)" = 1 ]
done

log_must clonefile -f /$TESTPOOL/src/o /$TESTPOOL/src/p
log_must dd if=/dev/urandom of=/$TESTPOOL/src/o bs=$CD_BS \
    seek=$((RR_N - 1)) count=1 conv=notrunc status=none
clonedup_sync
log_must zfs snapshot $TESTPOOL/src@s2
log_must eval "zfs send -k -i @s $TESTPOOL/src@s2 > $incr"
nc=$(zstream dump $incr |
    awk '/Total DRR_CLONE records/ { print $5 }')
log_note "DRR_CLONE records: $nc"
log_must [ "$nc" = $RR_N ]
log_must cp /$TESTPOOL/src/p $want

log_must zpool remove $TESTPOOL $vb
log_must wait_for_removal $TESTPOOL
clonedup_sync
u0=$(zpool get -Hpo value bcloneused $TESTPOOL)
for d in dst enc/dst; do
	log_must eval "zfs recv -F $TESTPOOL/$d < $incr"
done
clonedup_sync
log_note "bcloneused $(zpool get -Hpo value bcloneused $TESTPOOL)," \
    "was $u0"
log_must [ "$(zpool get -Hpo value bcloneused $TESTPOOL)" = "$u0" ]
for d in dst enc/dst; do
	log_must cmp /$TESTPOOL/$d/p $want
done
for ((k = 0; k < RR_N; k++)); do
	log_must [ "$(rr_vdev $TESTPOOL/dst p $k)" = 0 ]
done

for d in dst enc/dst; do
	log_must dd if=/dev/urandom of=/$TESTPOOL/$d/o bs=$CD_BS \
	    count=$RR_N conv=notrunc status=none
	log_must zfs destroy $TESTPOOL/$d@s2
	log_must zfs destroy $TESTPOOL/$d@s
done
# the second sync frees what the first deferred
clonedup_sync
clonedup_sync
for d in dst enc/dst; do
	log_must cmp /$TESTPOOL/$d/p $want
done
clonedup_leakcheck

log_pass "a received clone of a block on a removed vdev is a copy"
