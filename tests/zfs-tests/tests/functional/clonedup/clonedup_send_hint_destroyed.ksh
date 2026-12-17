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
#	zfs send -k reads the tree of the snapshot a clone hint names
#	under the config lock.  A destroy of that snapshot that comes
#	during the read waits for it, so the read never sees the tree
#	freed.
#
# STRATEGY:
#	1. Write 32 blocks to hsrc/a, clone them into out/a, snapshot
#	   hsrc and run, so the table names hsrc@s for out/a's blocks.
#	   Overwrite hsrc/a, so that hsrc@s alone holds a's level-1
#	   block and destroying it frees that block.  Snapshot out.
#	2. Export and import the pool to empty the caches, then make
#	   every read of a's level-1 block in hsrc@s fail with EIO.
#	   zfs send -k out@1 must log a failed read of hsrc@s, which
#	   shows that the log sees the hint reader's read of it.
#	3. Export and import again.  Delay the ready stage of every
#	   read of a's level-1 blocks in hsrc@s by 40 seconds, start
#	   the send and give its reader 5 seconds to reach that read.
#	   Destroy hsrc@s, logging how long it takes, then make reads
#	   of that block fail with EIO again.
#	4. The send must succeed and log no failed read of hsrc@s.
#	   A read that went on after the destroy would get the EIO.
#	   The destroy must take at least 10 seconds, which shows it
#	   waited for the read.
#

verify_runnable "global"

typeset -r HD_BASE=$TEST_BASE_DIR/clonedup_send_hint_destroyed
typeset -ri HD_N=32
typeset spid=""

function cleanup
{
	zinject -c all >/dev/null 2>&1
	[[ -n $spid ]] && wait $spid
	log_must restore_tunable TXG_TIMEOUT
	rm -f $HD_BASE.*
	clonedup_cleanup
}

function hd_cold
{
	log_must zpool export $TESTPOOL
	log_must zpool import $TESTPOOL
}

log_assert "a destroy waits for a clone hint's read of the snapshot"
log_onexit cleanup
log_must save_tunable TXG_TIMEOUT
# the table phases of a run wait for txgs to turn over
log_must set_tunable32 TXG_TIMEOUT 1

clonedup_pool_create -o clonedup_table=on
log_must zfs create $TESTPOOL/hsrc
log_must zfs create $TESTPOOL/out
clonedup_write /$TESTPOOL/hsrc/a $HD_N
clonedup_sync
log_must clonefile -f /$TESTPOOL/hsrc/a /$TESTPOOL/out/a 0 0 \
    $((HD_N * CD_BS))
clonedup_sync
log_must zfs snapshot $TESTPOOL/hsrc@s
clonedup_run
clonedup_write /$TESTPOOL/hsrc/a $HD_N
clonedup_sync
log_must zfs snapshot $TESTPOOL/out@1

typeset -i sobj=$(zfs get -Hpo value objsetid $TESTPOOL/hsrc@s)
typeset -i obj=$(ls -i /$TESTPOOL/hsrc/.zfs/snapshot/s/a |
    awk '{ print $1 }')
typeset bm=$(printf "%x:%x:1:0" $sobj $obj)
typeset fpat="reader of snapshot $sobj fails"
typeset n0
typeset -i nf
typeset -F t0 took
log_note "hsrc@s is objset $sobj, a is object $obj, bookmark $bm"

hd_cold
log_must zinject -b $bm $TESTPOOL
n0=$(clonedup_dbgmsg_mark)
log_must eval "zfs send -k $TESTPOOL/out@1 > /dev/null"
nf=$(clonedup_dbgmsg_count \
    "$fpat at object $obj, error 5" $n0)
log_note "failed reads of hsrc@s with EIO injected: $nf"
(( nf > 0 )) || log_fail "the log shows no read of hsrc@s"
log_must zinject -c all

hd_cold
n0=$(clonedup_dbgmsg_mark)
log_must zinject -E 40000 -T read -t data -l 1 \
    /$TESTPOOL/hsrc/.zfs/snapshot/s/a
zfs send -k $TESTPOOL/out@1 > $HD_BASE.k &
spid=$!
log_must sleep 5
(( t0 = SECONDS ))
log_must zfs destroy $TESTPOOL/hsrc@s
(( took = SECONDS - t0 ))
log_note "zfs destroy took $took seconds"
log_must zinject -b $bm $TESTPOOL
wait $spid || log_fail "the send failed"
spid=""
log_must zinject -c all

nf=$(clonedup_dbgmsg_count "$fpat" $n0)
log_note "failed reads of hsrc@s since the delay: $nf"
(( took >= 10 )) || log_note "the destroy did not wait for the read"
(( nf == 0 )) || log_fail "a read of hsrc@s ran after its destroy"
(( took >= 10 )) || log_fail "the destroy did not wait for the read"

log_pass "a destroy waits for a clone hint's read of the snapshot"
