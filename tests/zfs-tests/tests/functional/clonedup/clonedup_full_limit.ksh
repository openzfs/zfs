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
#	A pool whose usage has reached its limit refuses a write while
#	a run's growth is in flight.  The growth takes no pool space,
#	and it gives the pool none either.
#
# STRATEGY:
#	1. On a pool of one file vdev, measure how much
#	   spa_slop_shift 1 takes off the pool's available space.
#	2. Write FL_N blocks as a in h, then copy a to b.  Snapshot h
#	   and write one more block there, so the run redirects b onto
#	   a and each redirect grows USED by a block that the snapshot
#	   holds.
#	3. Fill a dataset with clonedup=off until the pool has about
#	   FL_OVER bytes less left than spa_slop_shift 1 takes off.
#	4. Park a run in its apply phase, raise zfs_txg_timeout and
#	   sync, so no txg syncs on its own.  Set spa_asize_inflation
#	   to 1, so the estimates of the redirects' metadata cannot
#	   make the write below wait for a sync.  Let the apply go
#	   and wait for every pair, so all the growth is in the open
#	   txg.
#	5. Set spa_slop_shift to 1.  The pool's usage is now about
#	   FL_OVER past its limit.  A new file in the filled dataset
#	   must fail with ENOSPC, and h's USED must be what it was
#	   before the apply, so no txg with the growth synced first.
#	6. Restore the slop and the inflation and sync.  The run must
#	   redirect every block of b and skip none.
#

verify_runnable "global"

typeset -ri FL_N=512
typeset -ri FL_OVER=4*1024*1024
typeset vdev=$TEST_BASE_DIR/clonedup_full_limit.v

function cleanup
{
	log_must restore_tunable SPA_SLOP_SHIFT
	log_must restore_tunable SPA_ASIZE_INFLATION
	log_must restore_tunable TXG_TIMEOUT
	log_must restore_tunable CLONEDUP_APPLY_ENABLED
	clonedup_cleanup
	rm -f $vdev
}

function fl_objset
{
	zfs get -Hp -o value objsetid $1
}

#
# Snapshot ds as ds@s until the snapshot sorts after ds, so the head's
# copy makes the redirect.  A try takes at least two MOS objects from
# the sync thread's per-CPU chunk of 128, so after 64 tries on a CPU
# its chunk lies past the head.
#
function fl_snapshot # ds
{
	typeset -i head=$(fl_objset $1) tries
	typeset -i max=64*$(get_num_cpus)+64

	for ((tries = 0; tries < max; tries++)); do
		log_must zfs snapshot $1@s
		(( $(fl_objset $1@s) > head )) && return
		log_must zfs destroy $1@s
	done
	log_fail "$1@s never sorted after $1"
}

log_assert "growth in flight lets no write into a pool at its limit"
log_onexit cleanup
log_must save_tunable SPA_SLOP_SHIFT
log_must save_tunable SPA_ASIZE_INFLATION
log_must save_tunable TXG_TIMEOUT
log_must save_tunable CLONEDUP_APPLY_ENABLED
typeset txg_timeout=$(get_tunable TXG_TIMEOUT)
typeset slop_shift=$(get_tunable SPA_SLOP_SHIFT)
typeset inflation=$(get_tunable SPA_ASIZE_INFLATION)

typeset -i avail drop over fill i n ap sk used
typeset out

log_must truncate -s 512m $vdev
log_must zpool create -f -o feature@clonedup=enabled \
    -o clonedup_table=$CD_TABLE -O recordsize=128k \
    -O compression=off $TESTPOOL $vdev
log_must zfs create $TESTPOOL/h
log_must zfs create -o clonedup=off $TESTPOOL/f
clonedup_sync
avail=$(get_prop available $TESTPOOL)
log_must set_tunable32 SPA_SLOP_SHIFT 1
((drop = avail - $(get_prop available $TESTPOOL)))
log_must set_tunable32 SPA_SLOP_SHIFT $slop_shift
log_note "spa_slop_shift 1 takes $drop of $avail bytes available"
log_must [ $drop -gt $((4 * FL_OVER)) ]

clonedup_write /$TESTPOOL/h/a $FL_N
clonedup_sync
clonedup_dup /$TESTPOOL/h/a /$TESTPOOL/h/b
clonedup_sync
fl_snapshot $TESTPOOL/h
# written since the snapshot, so the run may still rewrite h
clonedup_write /$TESTPOOL/h/n 1
clonedup_sync

avail=$(get_prop available $TESTPOOL)
((fill = (avail - drop + FL_OVER) / 1048576))
log_must dd if=/dev/zero of=/$TESTPOOL/f/fill bs=1048576 \
    count=$fill status=none
clonedup_sync
avail=$(get_prop available $TESTPOOL)
((over = drop - avail))
log_note "$avail bytes available, $over short of $drop"
log_must [ $over -ge $((FL_OVER / 2)) ]
log_must [ $over -le $((FL_OVER * 3 / 2)) ]

log_must set_tunable32 CLONEDUP_APPLY_ENABLED 0
log_must zpool clonedup $TESTPOOL
clonedup_wait_applying
log_must set_tunable32 TXG_TIMEOUT 60
# the sync thread reads the timeout after each sync
log_must zpool sync $TESTPOOL
used=$(get_prop used $TESTPOOL/h)
log_must set_tunable32 SPA_ASIZE_INFLATION 1
log_must set_tunable32 CLONEDUP_APPLY_ENABLED 1
# the apply wakes at a sync, and a property set syncs one txg
log_must zfs set clonedup:wake=1 $TESTPOOL
for ((i = 0; i < 1200; i++)); do
	ap=$(clonedup_jstat clonedup_applied)
	sk=$(clonedup_jstat clonedup_skipped)
	((n = ap + sk))
	(( n >= FL_N )) && break
	sleep 0.1
done
log_note "the apply finished $n of $FL_N pairs, $ap applied"
log_must [ $ap -eq $FL_N ]

log_must set_tunable32 SPA_SLOP_SHIFT 1
out=$(dd if=/dev/zero of=/$TESTPOOL/f/more bs=$CD_BS count=1 \
    status=none 2>&1) &&
    log_fail "a write went into the pool past its limit"
log_note "the write failed: $out"
log_must set_tunable32 SPA_SLOP_SHIFT $slop_shift
log_must set_tunable32 SPA_ASIZE_INFLATION $inflation
[[ $out == *"No space left on device"* ]] ||
    log_fail "the write failed, but not with ENOSPC"
log_note "h used $used before the apply," \
    "$(get_prop used $TESTPOOL/h) after the write"
(( $(get_prop used $TESTPOOL/h) == used )) ||
    log_fail "a txg with the growth synced before the write"

log_must set_tunable32 TXG_TIMEOUT $txg_timeout
log_must zpool sync $TESTPOOL
log_must zpool wait -t clonedup $TESTPOOL
clonedup_jstat_is state FINISHED
clonedup_jstat_is clonedup_applied $FL_N
clonedup_check_skips 0 0 0 0 0 0
clonedup_check_shared $TESTPOOL/h a $TESTPOOL/h b \
    "$(clonedup_all_blocks $FL_N)"
log_must cmp /$TESTPOOL/h/a /$TESTPOOL/h/b
clonedup_leakcheck

log_pass "growth in flight lets no write into a pool at its limit"
