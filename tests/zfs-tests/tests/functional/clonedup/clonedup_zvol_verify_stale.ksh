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
#	zfs set volsize waits for the verify passes that held a block
#	it frees when it wrote the new size.
#	The shrink frees the blocks past the new size under their
#	range lock as a writer, and a pass holds the range locks of
#	its pairs as a reader, so no verify read meets space the
#	shrink freed and the pool then wrote over.  Such a read would
#	count a checksum error on a healthy disk, and on a mirror or
#	raidz its repair would write the old data over the new.  The
#	shrink writes the new size before it takes the lock, and a
#	pass that locks a block past that size lets go of it at once.
#	The pairs past the new end count as stale, and the pool
#	records no error.  No pass of this test meets a block past
#	the new size before the shrink frees it, since the first
#	pass locks its pairs before the size changes, and a pass
#	takes no lock while the shrink waits for one.  So the test
#	does not check the bound that the size puts on a pass.
#
# STRATEGY:
#	1. On a pool of one small file, fill a volume from a file and
#	   keep the volume open, so the apply takes the open volume's
#	   path.  Note where the volume's second block lies.
#	2. A zfs_scan_vdev_limit of 1 leaves a budget of 1M, so a pass
#	   reads two pairs and the batch takes VS_NBLK / 2 passes.
#	   With one worker, room for every block in one batch, and a
#	   wait of up to VS_VDELAY ms under the locks of each verify
#	   pass before its reads go out, start a run and wait until
#	   its first pass has locked and checked its pairs.  A read of
#	   the first block must finish within VS_BOUND seconds, since
#	   a pass holds its locks as a reader.
#	3. Shrink the volume to one block in the background.  Once the
#	   new size shows, sync the pool and initialize it, which
#	   writes a pattern over all free space.  Check that no verify
#	   read went out yet, and note whether the shrink still waits
#	   and whether the second block's old space still holds its
#	   data.
#	4. Take the wait away, which ends the first pass's wait at
#	   once, so the first pass waits as long as steps 2 and 3
#	   take on the test system.  Check that the shrink returns
#	   within VS_SHRINK seconds of that, and that it succeeded.
#	   Let the run finish.  Check that the pool shows no READ,
#	   WRITE or CKSUM error, no data error and no error ereport,
#	   and that the shrink still waited after the initialize.
#	   Check that only the first pass read anything, that no read
#	   failed, that the first block's pair was cloned and every
#	   other pair skipped as stale.
#
# A resize makes the system probe the volume, FreeBSD's GEOM by
# tasting it again, after the shrink returns.  The probe reads the
# first block, which the shrink keeps.
#

verify_runnable "global"

typeset -r VS_DIR=$TEST_BASE_DIR/clonedup_vs
typeset -ri VS_NBLK=16
typeset -ri VS_VDELAY=600000
typeset -ri VS_BOUND=5
typeset -ri VS_SHRINK=10
typeset vs_zpid=""
typeset vs_rpid=""
typeset -F SECONDS

function cleanup
{
	exec 3<&-
	log_must restore_tunable CLONEDUP_APPLY_VERIFY_DELAY
	[[ -n $vs_rpid ]] && clonedup_reap $vs_rpid 600
	[[ -n $vs_zpid ]] && clonedup_reap $vs_zpid 600
	log_must restore_tunable CLONEDUP_APPLY_ENABLED
	log_must restore_tunable CLONEDUP_APPLY_BLOCKS_PER_TXG
	log_must restore_tunable CLONEDUP_APPLY_THREADS
	log_must restore_tunable SCAN_VDEV_LIMIT
	log_must restore_tunable TXG_TIMEOUT
	clonedup_cleanup
	rm -f $VS_DIR/v1 $VS_DIR/want $VS_DIR/now
	[[ -d $VS_DIR ]] && rmdir $VS_DIR
}

#
# Wait up to two minutes for a verify pass to lock and check its
# pairs, which then wait until the test takes the wait away.
#
function vs_pass_held # passes before
{
	typeset -i i

	for ((i = 0; i < 1200; i++)); do
		(( $(clonedup_kstat verify_passes) > $1 )) && return 0
		sleep 0.1
	done
	log_fail "no verify pass locked its pairs"
}

#
# Fail unless a read of the first block, which the pass holds,
# finishes within VS_BOUND seconds.  On Linux, drop the device's
# cached pages first, so the read goes to ZFS.  A late read is left
# to the cleanup, which waits for it once the pass has let go.
#
function vs_block0_read
{
	typeset -i i rc

	is_linux &&
	    log_must blockdev --flushbufs $ZVOL_DEVDIR/$TESTPOOL/v
	dd if=$ZVOL_DEVDIR/$TESTPOOL/v of=/dev/null bs=$CD_BS \
	    count=1 status=none &
	vs_rpid=$!
	for ((i = 0; i < VS_BOUND * 10; i++)); do
		kill -0 $vs_rpid 2>/dev/null || break
		sleep 0.1
	done
	kill -0 $vs_rpid 2>/dev/null &&
	    log_fail "a read of the first block waits for the pass"
	wait $vs_rpid
	rc=$?
	vs_rpid=""
	log_note "the read of the first block exited $rc"
	log_must [ $rc -eq 0 ]
}

#
# Fail on a vdev error count, a logged data error or an error
# ereport.
#
function vs_clean
{
	typeset out ev v

	out=$(zpool status -p $TESTPOOL | awk '
	    /NAME +STATE +READ +WRITE +CKSUM/ { t = 1; next }
	    t && NF == 0 { exit }
	    t && NF >= 5 { print $1 ":" $3 "/" $4 "/" $5 }')
	log_note "read/write/cksum:" $out
	for v in $out; do
		[[ ${v#*:} == 0/0/0 ]] || log_fail "errors on $v"
	done
	out=$(zpool status -v $TESTPOOL | grep '^errors:')
	log_note "$out"
	[[ $out == "errors: No known data errors" ]] ||
	    log_fail "$(zpool status -v $TESTPOOL)"
	ev=$(zpool events -H $TESTPOOL | awk '{ print $NF }' |
	    grep -E '^ereport\.fs\.zfs\.(checksum|data|io)$')
	log_note "error ereports:" $ev
	[[ -z $ev ]] || log_fail "$(zpool events -v $TESTPOOL)"
}

log_assert "zfs set volsize waits for one verify pass"
log_onexit cleanup
log_must save_tunable CLONEDUP_APPLY_VERIFY_DELAY
log_must save_tunable CLONEDUP_APPLY_ENABLED
log_must save_tunable CLONEDUP_APPLY_BLOCKS_PER_TXG
log_must save_tunable CLONEDUP_APPLY_THREADS
log_must save_tunable SCAN_VDEV_LIMIT
log_must save_tunable TXG_TIMEOUT

# A small pool keeps the initialize short.
log_must mkdir $VS_DIR
log_must truncate -s $MINVDEVSIZE $VS_DIR/v1
log_must zpool create -f -o clonedup_table=$CD_TABLE \
    -o feature@clonedup=enabled \
    -O recordsize=128k -O compression=off $TESTPOOL $VS_DIR/v1

clonedup_write /$TESTPOOL/a $VS_NBLK
clonedup_sync
log_must zfs create -V $((CD_BS * VS_NBLK)) -b $CD_BS $TESTPOOL/v
block_device_wait $ZVOL_DEVDIR/$TESTPOOL/v
clonedup_zvol_fill /$TESTPOOL/a $TESTPOOL/v
clonedup_sync

# Where the volume's second block lies in the file, in 512-byte
# sectors.  The labels and the boot block take the first 4M.
typeset blk dva hex sect1=""
typeset -i off
clonedup_vol_blocks $TESTPOOL/v | tr -d '<>' | while read blk dva; do
	(( blk == 1 )) || continue
	hex=${dva#*:}
	hex=${hex%%:*}
	[[ $hex == +([0-9a-f]) ]] ||
	    log_fail "block $blk: no offset in '$dva'"
	off=16#$hex
	(( sect1 = (off + (4 << 20)) / 512 ))
done
log_note "the second block starts at sector $sect1"
log_must [ -n "$sect1" ]

log_must set_tunable32 CLONEDUP_APPLY_THREADS 1
log_must set_tunable32 CLONEDUP_APPLY_VERIFY_DELAY $VS_VDELAY
log_must set_tunable32 CLONEDUP_APPLY_BLOCKS_PER_TXG $((2 * VS_NBLK))
log_must set_tunable64 SCAN_VDEV_LIMIT 1
log_must set_tunable32 TXG_TIMEOUT 1

exec 3<> $ZVOL_DEVDIR/$TESTPOOL/v
log_must zpool events -c

log_must set_tunable32 CLONEDUP_APPLY_ENABLED 0
log_must zpool clonedup $TESTPOOL
clonedup_wait_applying
typeset v0=$(clonedup_kstat verify_reads)
typeset rs0=$(clonedup_kstat verify_recheck_stale)
typeset rd0=$(clonedup_kstat verify_recheck_dirty)
typeset ro0=$(clonedup_kstat verify_recheck_other)
typeset p0=$(clonedup_kstat verify_passes)
clonedup_assert_counts "$v0" "$rs0" "$rd0" "$ro0" "$p0"
log_must set_tunable32 CLONEDUP_APPLY_ENABLED 1
typeset -i i total=0
for ((i = 0; i < 600 && total == 0; i++)); do
	total=$(clonedup_jstat clonedup_apply_total)
	(( total == 0 )) && sleep 0.1
done
log_note "the apply holds $total blocks"
log_must [ $total -eq $VS_NBLK ]
clonedup_wait_apply_done $total
vs_pass_held $p0
vs_block0_read
typeset -F ts took
zfs set volsize=$CD_BS $TESTPOOL/v &
vs_zpid=$!
for ((i = 0; i < 300; i++)); do
	(( $(zfs get -Hpo value volsize $TESTPOOL/v) == CD_BS )) &&
	    break
	sleep 0.1
done
log_must [ $(zfs get -Hpo value volsize $TESTPOOL/v) -eq $CD_BS ]
for ((i = 0; i < 4; i++)); do
	log_must zpool sync $TESTPOOL
done
log_must zpool initialize -w $TESTPOOL
typeset waits=no kept=no
kill -0 $vs_zpid 2>/dev/null && waits=yes
log_must dd if=/$TESTPOOL/a of=$VS_DIR/want bs=$CD_BS skip=1 \
    count=1 status=none
log_must dd if=$VS_DIR/v1 of=$VS_DIR/now bs=512 skip=$sect1 \
    count=$((CD_BS / 512)) status=none
cmp -s $VS_DIR/want $VS_DIR/now && kept=yes
log_note "after the initialize the shrink still waits: $waits," \
    "the second block's space holds its data: $kept"
typeset v1=$(clonedup_kstat verify_reads)
clonedup_assert_counts "$v1"
log_note "after the initialize, $((v1 - v0)) verify reads"
log_must [ $v1 -eq $v0 ]

typeset -i rc
log_must set_tunable32 CLONEDUP_APPLY_VERIFY_DELAY 0
ts=$SECONDS
while kill -0 $vs_zpid 2>/dev/null; do
	(( SECONDS - ts < VS_SHRINK )) || break
	sleep 0.1
done
(( took = SECONDS - ts ))
kill -0 $vs_zpid 2>/dev/null &&
    log_fail "the shrink still waits after $took seconds"
wait $vs_zpid
rc=$?
vs_zpid=""
log_note "the shrink exited $rc after $took seconds"
log_must [ $rc -eq 0 ]
log_must [ $(zfs get -Hpo value volsize $TESTPOOL/v) -eq $CD_BS ]

log_must zpool wait -t clonedup $TESTPOOL
vs_clean
log_must [ $waits = yes ]

typeset v2=$(clonedup_kstat verify_reads)
typeset rs=$(clonedup_kstat verify_recheck_stale)
typeset rd=$(clonedup_kstat verify_recheck_dirty)
typeset ro=$(clonedup_kstat verify_recheck_other)
clonedup_assert_counts "$v2" "$rs" "$rd" "$ro"
log_note "$((v2 - v0)) verify reads; rechecks: $((rs - rs0)) stale," \
    "$((rd - rd0)) dirty, $((ro - ro0)) other"
log_must [ $((v2 - v0)) -eq 4 ]
log_must [ $rs -eq $rs0 -a $rd -eq $rd0 -a $ro -eq $ro0 ]
exec 3<&-
clonedup_sync

clonedup_jstat_is state FINISHED
clonedup_jstat_is clonedup_applied 1
clonedup_jstat_is clonedup_skipped_other 0
typeset stale=$(clonedup_jstat clonedup_skipped_stale)
typeset dirty=$(clonedup_jstat clonedup_skipped_dirty)
typeset skipped=$(clonedup_jstat clonedup_skipped)
clonedup_assert_counts "$stale" "$dirty" "$skipped"
log_note "skipped $skipped of $VS_NBLK: $stale stale, $dirty dirty"
log_must [ $((stale + dirty)) -eq $((VS_NBLK - 1)) ]
log_must [ $skipped -eq $((VS_NBLK - 1)) ]
clonedup_leakcheck

log_pass "zfs set volsize waits for one verify pass"
