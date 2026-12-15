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
. $STF_SUITE/tests/functional/block_cloning/block_cloning.kshlib

#
# DESCRIPTION:
#	A block cloned into and then freed in the same txg, while the
#	previous txg still syncs a buffered write of that block, must
#	afterwards behave like any freed block: reads return zeros, a
#	partial or full write into it succeeds and reads back as written,
#	also after export/import, and the pool's accounting is unchanged.
#
#	Without the fix the dbuf stays DB_NOFILL without its clone record.
#	A partial write into the block fails with EIO while the dnode
#	still covers the block (truncate to 128K, hole punch), and can
#	copy to a NULL db_data after a truncate to 0 (seen on 2.4 on
#	Linux as a usercopy BUG).
#
# STRATEGY:
#	1. Create a pool on one file vdev.
#	2. Per variant, on block B = block 1 (offset 128K) of a 2-block
#	   file: in txg N-1 write 8K into B, delay the vdev's I/O with
#	   zinject and start a sync in the background; wait until N-1 is
#	   syncing. In txg N clone a block into B, free B and write into B.
#	   - truncate to 128K, write 8K at 128K
#	   - truncate to 0, write 8K at 128K
#	   - punch a hole over B, read B (O_DIRECT, then buffered), write
#	     8K
#	   - truncate to 128K, write the full block B
#	   - clone into B in txg N-1 instead, truncate and write in N
#	   - clone into B in txg N-1 and again in N, truncate and write
#	   The last three also pass without the fix (a full-block write
#	   overwrites the block; with an older clone at the head of the
#	   dirty records the free is found through it, and the fix makes
#	   the dbuf UNCACHED only in the last one); they cover the
#	   neighbouring cases. A run counts only if the N-1 write went to
#	   N-1, N-1 still synced after the write in N, and the clone, free
#	   and write all went to N; others are repeated on a new file.
#	3. Verify each file's content, then again after export/import.
#	4. Remove the files; verify block cloning accounting is back to
#	   zero, zdb -b and a scrub find no errors.
#

verify_runnable "global"

claim="A cloned block freed in the same txg reads and writes correctly"

typeset -i BS=131072
typeset -i WSIZE=8192
typeset TXGS=/proc/spl/kstat/zfs/$TESTPOOL/txgs
typeset WORK=$TEST_BASE_DIR/bclone_trunc_write
typeset VDEV=$WORK/vdev
typeset SYNC_PID=

function cleanup
{
	zinject -c all >/dev/null 2>&1
	[[ -n $SYNC_PID ]] && wait $SYNC_PID
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
	restore_tunable TXG_HISTORY
	rm -rf $WORK
}

# Print the state (O, Q, W, S, C) of txg $1.
function txg_state
{
	awk -v t=$1 '$1 == t { print $3 }' $TXGS
}

# Print the open txg.
function open_txg
{
	awk '$3 == "O" { t = $1 } END { print t }' $TXGS
}

# Wait until txg $1 is syncing; fail if it got past that or timed out.
function wait_syncing
{
	typeset txg=$1
	typeset -i i

	for i in {1..300}; do
		case $(txg_state $txg) in
		S) return 0 ;;
		C) return 1 ;;
		esac
		sleep 0.1
	done
	return 1
}

# Write COUNT bytes from file SRC at byte offset OFF of FILE.
function write_at # SRC FILE OFF COUNT
{
	dd if=$1 of=$2 bs=$4 count=1 seek=$(($3 / $4)) conv=notrunc \
	    2>&1 >/dev/null
}

# Delay the vdev's I/O, sync the open txg TXG in the background (setting
# SYNC_PID) and wait until it is syncing: 1 s per I/O, 4 at a time,
# keeps it syncing for several seconds.
function start_slow_sync # TXG
{
	log_must zinject -d $VDEV -D 1000:4 -T write $TESTPOOL
	zpool sync $TESTPOOL &
	SYNC_PID=$!
	log_must wait_syncing $1
}

function stop_slow_sync
{
	log_must zinject -c all
	log_must wait $SYNC_PID
	SYNC_PID=
}

# Print the content FILE must have after VARIANT: built from $WORK/old
# (the file's first content), $WORK/cc (8K of 0xcc), $WORK/cc-full.
function expected # VARIANT
{
	case $1 in
	trunc128k|clone_prev|clone_both)
		dd if=$WORK/old bs=$BS count=1 2>/dev/null
		cat $WORK/cc ;;
	trunc0)
		dd if=/dev/zero bs=$BS count=1 2>/dev/null
		cat $WORK/cc ;;
	punch)
		dd if=$WORK/old bs=$BS count=1 2>/dev/null
		cat $WORK/cc
		dd if=/dev/zero bs=$((BS - WSIZE)) count=1 2>/dev/null ;;
	fullblock)
		dd if=$WORK/old bs=$BS count=1 2>/dev/null
		cat $WORK/cc-full ;;
	esac
}

# Run VARIANT on FILE and check its content. Return 1 if the run did not
# exercise the sequence (see STRATEGY).
function run_variant # VARIANT FILE
{
	typeset variant=$1 file=$2
	typeset prev txg

	log_note "variant $variant on $file"
	log_must cp $WORK/old $file
	log_must sync_pool $TESTPOOL
	prev=$(open_txg)
	if [[ $variant == clone_prev || $variant == clone_both ]]; then
		log_must clonefile -r /$TESTPOOL/donor $file 0 $BS $BS
	else
		log_must write_at $WORK/cc $file $BS $WSIZE
	fi
	if [[ $(open_txg) != $prev ]]; then
		log_note "txg $prev closed during the write, repeating"
		log_must rm -f $file
		return 1
	fi
	start_slow_sync $prev

	txg=$(open_txg)
	[[ $variant != clone_prev ]] && \
	    log_must clonefile -r /$TESTPOOL/donor $file 0 $BS $BS
	case $variant in
	trunc128k|fullblock|clone_prev|clone_both)
		log_must truncate -s $BS $file ;;
	trunc0)
		log_must truncate -s 0 $file ;;
	punch)
		log_must fallocate -p -o $BS -l $BS $file
		log_must eval "dd if=$file bs=$BS skip=1 count=1 \
		    iflag=direct 2>/dev/null | cmp -s - $WORK/zero"
		log_must eval "dd if=$file bs=$BS skip=1 count=1 2>/dev/null |
		    cmp -s - $WORK/zero"
		;;
	esac
	if [[ $variant == fullblock ]]; then
		log_must write_at $WORK/cc-full $file $BS $BS
	else
		log_must write_at $WORK/cc $file $BS $WSIZE
	fi
	typeset done_state=$(txg_state $prev) done_txg=$(open_txg)
	stop_slow_sync

	expected $variant > $WORK/expect.$variant
	log_must cmp $file $WORK/expect.$variant
	if [[ $done_state != S || $done_txg != $txg ]]; then
		log_note "txg $prev $done_state, open txg $txg -> $done_txg" \
		    "after the write, repeating"
		return 1
	fi
	return 0
}

log_assert $claim
log_onexit cleanup

log_must rm -rf $WORK
log_must mkdir -p $WORK
# The txgs kstat is empty without txg history.
log_must save_tunable TXG_HISTORY
log_must set_tunable32 TXG_HISTORY 100
log_must truncate -s $MINVDEVSIZE $VDEV
log_must zpool create -o feature@block_cloning=enabled \
    -O recordsize=128K -O compression=off $TESTPOOL $VDEV
log_must test -r $TXGS

log_must dd if=/dev/urandom of=/$TESTPOOL/donor bs=$BS count=1
log_must dd if=/dev/urandom of=$WORK/old bs=$BS count=2
log_must dd if=/dev/zero of=$WORK/zero bs=$BS count=1
log_must eval "dd if=/dev/zero bs=$WSIZE count=1 2>/dev/null |
    tr '\\0' '\\314' > $WORK/cc"
log_must eval "dd if=/dev/zero bs=$BS count=1 2>/dev/null |
    tr '\\0' '\\314' > $WORK/cc-full"
log_must sync_pool $TESTPOOL
typeset -i used0=$(get_pool_prop bcloneused $TESTPOOL)

# Two runs per variant that exercise the sequence, at most 6 tries.
typeset variants="trunc128k trunc0 punch fullblock clone_prev clone_both"
typeset tries=
for v in $variants; do
	typeset -i n=0 try=0
	while (( n < 2 )); do
		(( ++try <= 6 )) || log_fail "variant $v: only $n of $try" \
		    "runs exercised the sequence"
		run_variant $v /$TESTPOOL/file.$v.$try && (( ++n ))
	done
	tries="$tries $v:$try"
done

log_must zpool export $TESTPOOL
log_must zpool import -d $WORK $TESTPOOL
for f in /$TESTPOOL/file.*; do
	v=${f#/$TESTPOOL/file.}
	log_must cmp $f $WORK/expect.${v%.*}
done

log_must rm -f /$TESTPOOL/file.*
log_must sync_pool $TESTPOOL
log_must test $(get_pool_prop bcloneused $TESTPOOL) -eq $used0
log_must test $(get_pool_prop bclonesaved $TESTPOOL) -eq 0
log_must zdb -b $TESTPOOL
log_must zpool scrub -w $TESTPOOL
log_must check_pool_status $TESTPOOL "errors" "No known data errors"

log_note "runs for 2 that exercised the sequence:$tries"
log_pass $claim
