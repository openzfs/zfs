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
#	On a nearly full pool, the redirects of blocks that snapshots
#	hold never make a transaction wait for room.  Their growth in
#	flight takes no pool space.
#
# STRATEGY:
#	1. On a pool of one file vdev, write FT_N blocks as a in h,
#	   then copy a to b.  Snapshot h and write one more block
#	   there, so the run redirects b onto a and each redirect
#	   grows USED by a block that the snapshot holds.
#	2. Fill a dataset with clonedup=off until the pool has about
#	   FT_ROOM bytes left, no less than FT_FLOOR and no more than
#	   FT_MAX.  The test of the pool's space lets writes in flight
#	   run a thirty-second of the pool past its free space, 11M
#	   of 352M here.  The growth of FT_N redirects, 32M, passes
#	   the free space by more than that, so a test that counted
#	   it would make the next write wait.
#	3. Park a run in its apply phase with one apply worker, raise
#	   zfs_txg_timeout and sync, so no txg syncs on its own.  Set
#	   spa_asize_inflation to 1.  The estimates of the redirects'
#	   metadata and of the write's create below, 34M at 24 times,
#	   then stay under 2M.  Let the apply go and wait for every
#	   pair, so the redirects are one batch in the open txg.
#	4. Write a block into the filled dataset and restore the
#	   inflation.  The write must not meet a quota or the pool out
#	   of room: the dmu_tx_quota counter must not move.  h's USED
#	   must be what it was before the apply, before the write and
#	   after it, so the growth was still in flight.
#	5. The run must redirect every block of b and skip none.
#

verify_runnable "global"

typeset -ri FT_N=256
typeset -ri FT_ROOM=14*1024*1024
typeset -ri FT_FLOOR=12*1024*1024
typeset -ri FT_MAX=16*1024*1024
typeset vdev=$TEST_BASE_DIR/clonedup_full_tx_quota.v

function cleanup
{
	log_must restore_tunable SPA_ASIZE_INFLATION
	log_must restore_tunable TXG_TIMEOUT
	log_must restore_tunable CLONEDUP_APPLY_ENABLED
	log_must restore_tunable CLONEDUP_APPLY_THREADS
	clonedup_cleanup
	rm -f $vdev
}

function ft_objset
{
	zfs get -Hp -o value objsetid $1
}

#
# Snapshot ds as ds@s until the snapshot sorts after ds, so the head's
# copy makes the redirect.  A try takes at least two MOS objects from
# the sync thread's per-CPU chunk of 128, so after 64 tries on a CPU
# its chunk lies past the head.
#
function ft_snapshot # ds
{
	typeset -i head=$(ft_objset $1) tries
	typeset -i max=64*$(get_num_cpus)+64

	for ((tries = 0; tries < max; tries++)); do
		log_must zfs snapshot $1@s
		(( $(ft_objset $1@s) > head )) && return
		log_must zfs destroy $1@s
	done
	log_fail "$1@s never sorted after $1"
}

log_assert "redirects on a nearly full pool never wait for room"
log_onexit cleanup
log_must save_tunable SPA_ASIZE_INFLATION
log_must save_tunable TXG_TIMEOUT
log_must save_tunable CLONEDUP_APPLY_ENABLED
log_must save_tunable CLONEDUP_APPLY_THREADS
log_must set_tunable32 CLONEDUP_APPLY_THREADS 1
typeset txg_timeout=$(get_tunable TXG_TIMEOUT)
typeset inflation=$(get_tunable SPA_ASIZE_INFLATION)

typeset -i avail fill i n ap sk q0 q1 u0 u1 u2

log_must truncate -s 512m $vdev
log_must zpool create -f -o feature@clonedup=enabled \
    -o clonedup_table=$CD_TABLE -O recordsize=128k \
    -O compression=off $TESTPOOL $vdev
log_must zfs create $TESTPOOL/h
log_must zfs create -o clonedup=off $TESTPOOL/f
clonedup_write /$TESTPOOL/h/a $FT_N
clonedup_sync
clonedup_dup /$TESTPOOL/h/a /$TESTPOOL/h/b
clonedup_sync
ft_snapshot $TESTPOOL/h
# written since the snapshot, so the run may still rewrite h
clonedup_write /$TESTPOOL/h/n 1
clonedup_sync

avail=$(get_prop available $TESTPOOL)
((fill = (avail - FT_ROOM) / 1048576))
log_must dd if=/dev/zero of=/$TESTPOOL/f/fill bs=1048576 \
    count=$fill status=none
clonedup_sync
avail=$(get_prop available $TESTPOOL)
log_note "$avail bytes available, b holds $((FT_N * CD_BS))"
log_must [ $avail -ge $FT_FLOOR ]
log_must [ $avail -le $FT_MAX ]

log_must set_tunable32 CLONEDUP_APPLY_ENABLED 0
log_must zpool clonedup $TESTPOOL
clonedup_wait_applying
log_must set_tunable32 TXG_TIMEOUT 60
# the sync thread reads the timeout after each sync
log_must zpool sync $TESTPOOL
u0=$(get_prop used $TESTPOOL/h)
log_must set_tunable32 SPA_ASIZE_INFLATION 1
log_must set_tunable32 CLONEDUP_APPLY_ENABLED 1
# the apply wakes at a sync, and a property set syncs one txg
log_must zfs set clonedup:wake=1 $TESTPOOL
for ((i = 0; i < 1200; i++)); do
	ap=$(clonedup_jstat clonedup_applied)
	sk=$(clonedup_jstat clonedup_skipped)
	((n = ap + sk))
	(( n >= FT_N )) && break
	sleep 0.1
done
log_note "the apply finished $n of $FT_N pairs"
u1=$(get_prop used $TESTPOOL/h)
q0=$(kstat dmu_tx.dmu_tx_quota)
log_must dd if=/dev/urandom of=/$TESTPOOL/f/probe bs=$CD_BS \
    count=1 status=none
q1=$(kstat dmu_tx.dmu_tx_quota)
u2=$(get_prop used $TESTPOOL/h)
log_must set_tunable32 SPA_ASIZE_INFLATION $inflation
log_note "h used $u0 before the apply, $u1 and $u2 around the" \
    "write, dmu_tx_quota $q0 -> $q1"
((u1 == u0)) || log_fail "a txg with the growth synced first"
((q1 == q0)) || log_fail "the write met the growth in flight"
((u2 == u0)) || log_fail "a txg with the growth synced under it"
log_must set_tunable32 TXG_TIMEOUT $txg_timeout
log_must zpool sync $TESTPOOL
log_must zpool wait -t clonedup $TESTPOOL

clonedup_jstat_is state FINISHED
clonedup_jstat_is clonedup_applied $FT_N
clonedup_check_skips 0 0 0 0 0 0
clonedup_check_shared $TESTPOOL/h a $TESTPOOL/h b \
    "$(clonedup_all_blocks $FT_N)"
log_must cmp /$TESTPOOL/h/a /$TESTPOOL/h/b
clonedup_leakcheck

log_pass "redirects on a nearly full pool never wait for room"
