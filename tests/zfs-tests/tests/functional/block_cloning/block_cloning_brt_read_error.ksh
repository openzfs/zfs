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
. $STF_SUITE/tests/functional/block_cloning/block_cloning_brt.kshlib

#
# DESCRIPTION:
#	While a part of the block cloning table (BRT) can't be read, freeing
#	a clone must not free blocks that other files use, and a new clone
#	must not make the BRT forget the references it had.
#
# STRATEGY:
#	Each case starts with a file, two clones of it, nothing of the BRT in
#	memory, and injected I/O errors for one leaf of the BRT.
#	1. Delete a clone.  The blocks with an entry in that leaf leak.  The
#	   "leaked" property and zdb agree on how many.  Deleting the other
#	   files frees the rest.
#	2. The same with blocks that have the dedup bit, but no DDT entry.
#	3. Clone the file, and delete the older clones.  FICLONE fails, and
#	   copy_file_range() copies the data.
#	4. The same, but the error starts after the file was cloned, and before
#	   the clone is synced.
#	5. Delete a clone, and clear the error before the next txg.  The frees
#	   that failed are retried, and nothing leaks.
#	6. As 3, with blocks that have the dedup bit, but no DDT entry.  The
#	   first clone is accepted, since no error was seen yet, and becomes a
#	   copy.  After that, FICLONE fails.
#	7. Clone a file whose blocks are in the DDT.  That doesn't read the BRT.
#	   After an error, it still works, also if a part of the DDT that is
#	   searched after the entries can't be read.
#	8. Clone a file with no cloned blocks near it, and delete it.  The error
#	   starts before that is synced, and passes while it is.  Then clone
#	   the clone, before it was synced.
#	After each, the space that is free is overwritten, the remaining files
#	are compared, and zdb checks that no block is both in use and free.
#

verify_runnable "global"

claim="No block is freed while it is in use if the BRT can't be read"

function cleanup
{
	brt_cleanup
	restore_tunable DBUF_CACHE_MAX_BYTES
	brt_dedup_cleanup
}

function setup_case # name [dedup]
{
	log_note "case: $1"
	brt_create_pool $2
	obj=$(brt_entries_object) || log_fail "no BRT entries object found"
	brt_reimport
}

# Delete all files.  Only what was leaked may stay allocated.
function delete_all # leaked blocks
{
	log_must rm -f $BRT_MNT/src $BRT_MNT/c1 $BRT_MNT/c2 $BRT_MNT/c3
	brt_sync_frees
	log_must test "$(get_pool_prop bcloneused $TESTPOOL)" -eq 0
	brt_check_zdb 0 $(($1 * BRT_BS))
	log_must test "$(brt_leaked_blocks)" -eq $1
}

function test_free
{
	brt_inject $obj
	log_must rm $BRT_MNT/c1
	brt_sync_frees
	brt_check_injected
	log_must zinject -c all
	n=$(brt_leaked_blocks)
	log_note "$n blocks leaked"
	brt_check_zdb $n 0
	log_must test $n -gt 0
	log_must test $n -lt $BRT_BLOCKS
	brt_reuse_space
	brt_reimport
	brt_check_files src c2
	log_must zpool scrub -w $TESTPOOL
	log_must check_pool_status $TESTPOOL "scan" "with 0 errors"
	brt_check_zdb $n 0
	log_must test "$(brt_leaked_blocks)" -eq $n
	delete_all $n
}

log_assert "$claim"
log_onexit cleanup

typeset -i obj ddt n saved
brt_dedup_setup
brt_setup

setup_case "free"
test_free

setup_case "free, dedup" dedup
test_free

setup_case "clone"
brt_inject $obj
if is_linux; then
	log_mustnot clonefile -c $BRT_MNT/src $BRT_MNT/c3
fi
log_must clonefile -f $BRT_MNT/src $BRT_MNT/c3
brt_sync_one
brt_check_injected
log_must zinject -c all
sync_pool $TESTPOOL
brt_check_files src c1 c2 c3
brt_check_zdb 0 0
log_must rm $BRT_MNT/c1 $BRT_MNT/c2
brt_sync_frees
brt_reuse_space
brt_reimport
brt_check_files src c3
delete_all 0

setup_case "clone, the error comes later"
log_must clonefile -f $BRT_MNT/src $BRT_MNT/c3
# Drop from memory what cloning has loaded.
brt_evict $BRT_MNT/src
brt_inject $obj
brt_sync_one
brt_check_injected
log_must zinject -c all
sync_pool $TESTPOOL
# The blocks that could not be counted were copied.
n=$(get_pool_prop bclonesaved $TESTPOOL)
log_must test $n -gt $((2 * BRT_BS * BRT_BLOCKS))
log_must test $n -lt $((3 * BRT_BS * BRT_BLOCKS))
brt_check_files src c1 c2 c3
brt_check_zdb 0 0
log_must rm $BRT_MNT/c1
brt_sync_frees
log_must rm $BRT_MNT/c2
brt_sync_frees
brt_reuse_space
brt_reimport
brt_check_files src c3
delete_all 0

setup_case "free, the error passes"
brt_inject $obj
log_must rm $BRT_MNT/c1
brt_sync_one
brt_check_injected
log_must zinject -c all
brt_sync_frees
brt_check_zdb 0 0
brt_reuse_space
brt_reimport
brt_check_files src c2
log_must test "$(get_pool_prop bclonesaved $TESTPOOL)" -eq \
    $((BRT_BS * BRT_BLOCKS))
delete_all 0

setup_case "clone, dedup" dedup
brt_inject $obj
if is_linux; then
	log_must clonefile -c $BRT_MNT/src $BRT_MNT/c3
else
	log_must clonefile -f $BRT_MNT/src $BRT_MNT/c3
fi
log_must test $(brt_inject_count) -eq 0
brt_sync_one
brt_check_injected
# The blocks of c3 that could not be counted were copied.
saved=$(get_pool_prop bclonesaved $TESTPOOL)
log_must test $saved -gt $((2 * BRT_BS * BRT_BLOCKS))
log_must test $saved -lt $((3 * BRT_BS * BRT_BLOCKS))
if is_linux; then
	log_mustnot clonefile -c $BRT_MNT/src $BRT_MNT/c4
fi
log_must clonefile -f $BRT_MNT/src $BRT_MNT/c4
brt_sync_one
log_must zinject -c all
sync_pool $TESTPOOL
brt_check_files src c1 c2 c3 c4
# Nothing of c4 is a clone.
log_must test "$(get_pool_prop bclonesaved $TESTPOOL)" -eq $saved
brt_check_zdb 0 0
log_must rm $BRT_MNT/c4
# The last free of each block that could not be counted leaks.
delete_all $((3 * BRT_BLOCKS - saved / BRT_BS))

setup_case "clone, in the DDT"
log_must zfs set dedup=on $TESTPOOL/$TESTFS
log_must dd if=$BRT_SEED of=$BRT_MNT/d1 bs=$BRT_BS
log_must dd if=/dev/urandom of=$BRT_MNT/unique bs=$BRT_BS count=4
sync_pool $TESTPOOL
# Written, not cloned, so this moves the entries to the duplicate class.
log_must dd if=$BRT_SEED of=$BRT_MNT/d2 bs=$BRT_BS
sync_pool $TESTPOOL
sync_pool $TESTPOOL
log_must zfs set dedup=off $TESTPOOL/$TESTFS
log_must eval "zdb -D $TESTPOOL | \
    grep -q 'DDT-sha256-zap-duplicate:.*entries=$BRT_BLOCKS'"
log_must eval "zdb -D $TESTPOOL | grep -q 'DDT-sha256-zap-unique:.*entries=4'"
ddt=$(brt_ddt_object unique)
log_must test $ddt -gt 0
brt_reimport
brt_inject $obj
log_must clonefile -f $BRT_MNT/d1 $BRT_MNT/c3
log_must test $(brt_inject_count) -eq 0
# These blocks do need the BRT, so this is the first error.
log_must clonefile -f $BRT_MNT/src $BRT_MNT/c4
brt_check_injected
# Block 1 is the only leaf of this ZAP.
log_must zinject -b "$(printf '0:%x:0:1' $ddt)" -e io $TESTPOOL
log_must clonefile -f $BRT_MNT/d1 $BRT_MNT/c5
brt_sync_one
log_must zinject -c all
sync_pool $TESTPOOL
for f in c3 c5; do
	log_must test "$(get_same_blocks $TESTPOOL/$TESTFS d1 \
	    $TESTPOOL/$TESTFS $f | wc -w)" -eq $BRT_BLOCKS
done
brt_check_files src c1 c2 d1 d2 c3 c4 c5
brt_check_zdb 0 0
log_must rm $BRT_MNT/d1 $BRT_MNT/d2 $BRT_MNT/unique $BRT_MNT/c4 $BRT_MNT/c5
delete_all 0

#
# The BRT decides by the number of entries in a 16 MiB range of the vdev whether
# a block that is freed may have one.  Here, src is in a range without any, and
# the BRT has one leaf, with the entries of another file.
#
# Txg N clones src to c3, and frees src.  It can't read the BRT, so it writes
# copies for c3.  Until it has done that, c4 can still get the old blocks.  They
# must not have been freed with src.
#
# The first copy that txg N writes is held back for some seconds, so c4 has that
# long to be cloned.  If that wasn't enough, c4 has the blocks of the copies,
# and we try again with more time.
#
function test_clone_of_clone
{
	typeset -i try id half=$((BRT_BLOCKS / 2)) before start
	typeset pid old new

	for try in 1 2 3 4 5; do
		log_note "case: clone of a clone that isn't counted, try $try"
		poolexists $TESTPOOL && destroy_pool $TESTPOOL
		log_must rm -f $BRT_VDEV
		log_must truncate -s 192M $BRT_VDEV
		log_must zpool create -f -O compression=off \
		    -O recordsize=$BRT_BS $TESTPOOL $BRT_VDEV
		log_must zfs create $TESTPOOL/$TESTFS
		log_must dd if=/dev/urandom of=$BRT_MNT/a bs=$BRT_BS count=4
		sync_pool $TESTPOOL
		log_must dd if=/dev/urandom of=$BRT_MNT/pad bs=1M count=20
		sync_pool $TESTPOOL
		log_must dd if=$BRT_SEED of=$BRT_MNT/src bs=$BRT_BS
		sync_pool $TESTPOOL
		old=$(brt_file_blocks src | tail -n $half)
		log_must test $(echo "$old" | wc -l) -eq $half
		log_must clonefile -f $BRT_MNT/a $BRT_MNT/a1
		sync_pool $TESTPOOL
		obj=$(brt_entries_object 4) || log_fail "no BRT object found"
		brt_reimport

		log_must clonefile -f $BRT_MNT/src $BRT_MNT/c3
		log_must rm $BRT_MNT/src
		brt_evict $BRT_MNT/pad
		id=$(zinject -b "$(printf '0:%x:0:1' $obj)" -e io $TESTPOOL | \
		    awk '/Added handler/ { print $3 }')
		log_must test $id -gt 0
		# The lanes are for writes at the same time: delay each once.
		log_must zinject -d $BRT_VDEV -D $((try * 5000)):100 -T write \
		    $TESTPOOL
		before=$(kstat brtstats.addref_entry_unreadable)
		zpool sync $TESTPOOL &
		pid=$!
		# Wait until every block of c3 was looked up, and none counted.
		start=$SECONDS
		while (($(kstat brtstats.addref_entry_unreadable) - before < \
		    BRT_BLOCKS)); do
			((SECONDS - start < 120)) || log_fail "c3 wasn't looked up"
			sleep 0.1
		done
		log_must zinject -c $id

		log_must clonefile -f $BRT_MNT/c3 $BRT_MNT/c4 \
		    $((half * BRT_BS)) 0 $((half * BRT_BS))
		log_must zinject -c all
		log_must wait $pid
		sync_pool $TESTPOOL

		zdb -b $TESTPOOL >$BRT_DIR/zdb.out 2>&1
		log_mustnot grep "block claim error" $BRT_DIR/zdb.out
		log_must test "$(brt_leaked_blocks)" -eq $BRT_BLOCKS

		new=$(brt_file_blocks c4)
		if [[ "$new" != "$old" ]]; then
			log_note "c4 was cloned after c3 was copied"
			continue
		fi
		brt_reuse_space
		brt_reimport
		log_must cmp $BRT_SEED $BRT_MNT/c3
		log_must eval "tail -c $((half * BRT_BS)) $BRT_SEED | \
		    cmp - $BRT_MNT/c4"
		return
	done
	log_fail "c4 was never cloned before c3 was copied"
}
test_clone_of_clone

log_pass "$claim"
