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


. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zpool_import/zpool_import.kshlib

#
# DESCRIPTION:
# When an import falls back to an older txg, it discards the ZIL.  It must not
# free a log block that was allocated after the txg it loads.
#
# STRATEGY:
# 1. Create a pool with a log device, and file systems that write a file and
#    then fsync it.
# 2. While the writers run, delay each I/O to the main vdev, and make each txg
#    close while the one before it still syncs.  Then copy the pool's vdevs.
# 3. Use zdb to find a txg, two or three txgs before the newest one, whose ZIL
#    header points to a block allocated after that txg.  If there is none, go
#    to step 2.
# 4. In the copy, damage the root block of each txg after that one.
# 5. Import the copy with -F, and check that it loads that txg.
# 6. Check the pool with a scrub and zdb.
#
# NOTES:
#	An fsync can write records of a txg that is closed but not synced.
#	The next log block is then allocated in the open txg, and zil_sync()
#	stores its address in the header of the older txg.
#
#	Normally a txg closes only when the one before it has synced, so it
#	then starts to sync almost at once, and an fsync rarely fits in
#	between.  But a truncate that exceeds the limit on dirty frees closes
#	the open txg without this wait.  The test lowers the limit so that a
#	loop of small truncates does this for each txg.  The closed txg then
#	waits for the slow sync of the one before it, while the log blocks go
#	to the log device, which has no delay.
#
#	The import must fall back by two or more txgs, and the block must be
#	older than the first txg that fails to load, because that txg must
#	not decide which log blocks are allocated.
#
#	The test imports a copy of the vdevs because an export syncs more txgs,
#	which can overwrite the blocks of the older ones.  ZFS does not reuse
#	the space that a txg frees in the next two txgs, so the state is
#	still intact when the test copies it.
#
#	Without the fix, the import hangs and the pool can't be destroyed.
#

verify_runnable "global"

typeset pool=rewind_zil_clear
typeset newpool=rewind_zil_clear_new
typeset dir=$TEST_BASE_DIR/rewind_zil_clear
typeset -i nfs=4

function cleanup
{
	log_pos zinject -c all
	touch $dir/stop
	wait
	poolexists $newpool && destroy_pool $newpool
	poolexists $pool && destroy_pool $pool
	rm -rf $dir
	log_pos restore_tunable TXG_TIMEOUT
	log_pos restore_tunable DIRTY_DATA_MAX
	log_pos restore_tunable PER_TXG_DIRTY_FREES_PERCENT
}

# Run zdb on the copy, at a given txg.
function zdb_at # txg args...
{
	typeset txg=$1
	shift
	zdb -e -p $dir/copy -t $txg "$@"
}

# Print the txg of the uberblock that an import at a given txg uses.  This is
# an older txg if the given one changed nothing and has no uberblock.
function ub_txg # txg
{
	zdb_at $1 -u $pool | awk '$1 == "txg" {print $3}'
}

# Print the birth txg of a file system's first log block at a given txg.
function zil_head_birth # txg fs
{
	zdb_at $1 -iiiii $pool/$2 2>/dev/null |
	    sed -n '/Block seqno/s/.* birth=\([0-9]*\)L.*/\1/p' | head -n 1
}

# Write to a file and then fsync it, until told to stop.
function writer # file
{
	while [[ ! -f $dir/stop ]]; do
		dd if=/dev/urandom of=$1 bs=4k count=4 conv=notrunc 2>/dev/null
		sleep 0.1
		dd if=/dev/null of=$1 conv=notrunc,fsync 2>/dev/null
	done
}

# Truncate a file and extend it again, until told to stop.  Only a file with
# indirect blocks counts towards the limit on dirty frees, so write past 1M.
function truncater # file
{
	while [[ ! -f $dir/stop ]]; do
		dd if=/dev/zero of=$1 bs=4k seek=256 count=1 2>/dev/null
	done
}

# Copy the vdevs of the idle pool.  A txg can still be syncing, so repeat this
# until the copy matches.
function copy_vdevs
{
	typeset -i n
	for (( n = 0; n < 60; n++ )); do
		log_must cp $dir/live/vdev $dir/live/log $dir/copy
		sleep 0.5
		cmp -s $dir/live/vdev $dir/copy/vdev &&
		    cmp -s $dir/live/log $dir/copy/log && return
	done
	log_fail "the pool did not become idle"
}

log_onexit cleanup

log_assert "An import that falls back to an older txg frees only the log" \
    "blocks allocated in that txg"

# Only the truncates below advance the txg.
log_must save_tunable TXG_TIMEOUT
log_must set_tunable32 TXG_TIMEOUT 5000
# One truncate counts as 128K of dirty frees, which exceeds 1% of 10M.
log_must save_tunable DIRTY_DATA_MAX
log_must set_tunable64 DIRTY_DATA_MAX $((10 * 1024 * 1024))
log_must save_tunable PER_TXG_DIRTY_FREES_PERCENT
log_must set_tunable32 PER_TXG_DIRTY_FREES_PERCENT 1

log_must rm -rf $dir
log_must mkdir -p $dir/live $dir/copy
log_must truncate -s $MINVDEVSIZE $dir/live/vdev $dir/live/log
# zdb can only open the copy if the pool is not in the default cache file.
log_must zpool create -o cachefile=none $pool $dir/live/vdev \
    log $dir/live/log
typeset -i i
for (( i = 0; i < nfs; i++ )); do
	log_must zfs create $pool/fs$i
done

typeset -i try newest txg target=0
for (( try = 1; try <= 30 && target == 0; try++ )); do
	rm -f $dir/stop $dir/copy/*
	log_must zinject -d $dir/live/vdev -D 10:4 $pool
	for (( i = 0; i < nfs; i++ )); do
		writer $(get_prop mountpoint $pool/fs$i)/file &
	done
	truncater $(get_prop mountpoint $pool)/file &
	sleep 3
	log_must touch $dir/stop
	wait
	log_must zinject -c all
	copy_vdevs

	newest=$(zdb -e -p $dir/copy -u $pool | awk '$1 == "txg" {print $3}')
	(( newest > 3 )) || log_fail "no uberblock found"
	for (( txg = newest - 3; txg <= newest - 2; txg++ )); do
		[[ "$(ub_txg $txg)" == $txg ]] || continue
		for (( i = 0; i < nfs; i++ )); do
			typeset -i birth=$(zil_head_birth $txg fs$i)
			log_note "try $try: newest txg $newest, fs$i first" \
			    "log block at txg $txg born in txg $birth"
			if (( birth > txg && birth < newest )); then
				target=$txg
				break 2
			fi
		done
	done
done
(( target > 0 )) || log_fail "no ZIL header points to a later log block"

# The copy has the same guid, so the original pool must go first.
log_must zpool destroy $pool

# Find all the root blocks before damaging any of them.
typeset dva dvas=""
for (( txg = target + 1; txg <= newest; txg++ )); do
	[[ "$(ub_txg $txg)" == $txg ]] || continue
	dvas+=" $(zdb_at $txg -u $pool | grep 'bp = ' |
	    grep -o '<0:[0-9a-f:]*>' | tr -d '<>')"
done
[[ -n ${dvas// /} ]] || log_fail "no root block found"
for dva in $dvas; do
	typeset -i off=$((16#$(echo $dva | cut -d: -f2)))
	typeset -i size=$((16#$(echo $dva | cut -d: -f3)))
	# Skip the labels and the boot block at the front (4M).
	log_must dd if=/dev/urandom of=$dir/copy/vdev bs=512 \
	    seek=$((off / 512 + 8192)) count=$((size / 512)) conv=notrunc
done

typeset out
out=$(zpool import -F -d $dir/copy $pool $newpool 2>&1) ||
    log_fail "zpool import -F failed: $out"
log_note "$out"
typeset -i loaded=$(echo "$out" |
    sed -n 's/.*(txg \([0-9][0-9]*\)).*/\1/p' | head -n 1)
(( loaded == target )) ||
    log_fail "The import loaded txg $loaded, not txg $target"

log_must zpool scrub -w $newpool
log_must check_pool_status $newpool "errors" "No known data errors"
log_must zpool export $newpool
log_must zdb -e -p $dir/copy -b $newpool

log_pass "An import that falls back to an older txg frees only the log" \
    "blocks allocated in that txg"
