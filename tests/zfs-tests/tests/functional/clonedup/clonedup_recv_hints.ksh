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
#	zfs receive -k clones a block whose DRR_WRITE record carries a
#	clone hint from the snapshot the hint names.  The received
#	file shares that snapshot's blocks and reads back the same.
#	zfs receive refuses -K with -A.
#
# STRATEGY:
#	1. Write 32 blocks to hsrc/a, clone them into out/a, snapshot
#	   hsrc and run, so the table names hsrc@s for out/a's blocks.
#	   Snapshot out and send it -k.  Every DRR_WRITE record of
#	   out/a carries a hint.
#	2. Receive the stream with -k on the same pool.
#	   recv_hint_clones grows by 32, the received file shares
#	   every block of hsrc@s's file, and both read back the same.
#	3. Leave a partial receive with -s.  zfs recv -A -K fails and
#	   leaves it, and zfs recv -A removes it.
#

verify_runnable "global"

typeset -r RH_BASE=$TEST_BASE_DIR/clonedup_recv_hints
typeset -ri RH_N=32

function cleanup
{
	log_must restore_tunable TXG_TIMEOUT
	rm -f $RH_BASE.*
	clonedup_cleanup
}

log_assert "zfs receive -k clones hinted blocks from the snapshot" \
    "the hint names"
log_onexit cleanup
log_must save_tunable TXG_TIMEOUT
# the table phases of a run wait for txgs to turn over
log_must set_tunable32 TXG_TIMEOUT 1

typeset all="$(clonedup_all_blocks $RH_N)"
typeset partds=$TESTPOOL/part

clonedup_pool_create -o clonedup_table=on
log_must zfs create $TESTPOOL/hsrc
log_must zfs create $TESTPOOL/out
clonedup_write /$TESTPOOL/hsrc/a $RH_N
clonedup_sync
log_must clonefile -f /$TESTPOOL/hsrc/a /$TESTPOOL/out/a 0 0 \
    $((RH_N * CD_BS))
clonedup_sync
log_must zfs snapshot $TESTPOOL/hsrc@s
clonedup_run
log_must zfs snapshot $TESTPOOL/out@1
log_must eval "zfs send -k $TESTPOOL/out@1 > $RH_BASE.k"
typeset -i hints=$(zstream dump -v < $RH_BASE.k |
    grep -c 'hint refguid')
log_note "the stream carries $hints hints"
log_must [ $hints -eq $RH_N ]

typeset -i c0=$(clonedup_kstat recv_hint_clones)
log_must eval "zfs recv -k $TESTPOOL/rcv < $RH_BASE.k"
typeset -i c1=$(clonedup_kstat recv_hint_clones)
log_note "recv_hint_clones $c0 -> $c1"
log_must [ $((c1 - c0)) -eq $RH_N ]
clonedup_check_shared $TESTPOOL/hsrc@s a $TESTPOOL/rcv a "$all"
log_must cmp /$TESTPOOL/rcv/a /$TESTPOOL/hsrc/a

log_must eval "zfs send $TESTPOOL/hsrc@s > $RH_BASE.plain"
log_must eval "head -c $((RH_N * CD_BS / 2)) $RH_BASE.plain" \
    "> $RH_BASE.part"
log_mustnot eval "zfs recv -s $partds < $RH_BASE.part"
log_mustnot [ "$(get_prop receive_resume_token $partds)" = "-" ]
log_mustnot zfs recv -A -K $partds
log_mustnot [ "$(get_prop receive_resume_token $partds)" = "-" ]
log_must zfs recv -A $partds
log_mustnot datasetexists $partds

log_pass "zfs receive -k clones hinted blocks from the snapshot" \
    "the hint names"
