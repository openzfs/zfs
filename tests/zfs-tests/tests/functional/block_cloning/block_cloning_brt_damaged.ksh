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
#	A pool with a block of the block cloning table (BRT) that is damaged on
#	disk for good stays usable, and doesn't free blocks that are in use.
#
# STRATEGY:
#	1. Create a file and two clones.  Overwrite one copy of a leaf of the
#	   BRT.  Delete a clone: nothing leaks, the read uses another copy.
#	2. The same with all copies overwritten.  The blocks with an entry in
#	   that leaf leak.  So do blocks that were never cloned, if they would
#	   have their entry there.  Clone, delete, scrub, export and import,
#	   and destroy the filesystem.  The files stay intact when the free
#	   space is overwritten.  zdb must not mistake the references it can't check for
#	   blocks that are both in use and free.
#	3. Leave a clone in the intent log only, and overwrite all copies of the
#	   leaf.  The import fails, except read-only or with zfs_recover set,
#	   which drops the clone.  Once the leaf is back, the pool can be
#	   imported, and has the clone.
#	4. The same, with blocks that have the dedup bit, but no DDT entry.
#	5. With a DDT entry, the clone doesn't need the BRT.  The import works.
#

verify_runnable "global"

claim="A damaged block of the BRT costs space, not data"

typeset COPIES=$BRT_DIR/copies

function cleanup
{
	restore_tunable RECOVER
	brt_dedup_cleanup
	brt_cleanup
}

function copy_leaf # index offset(hex) size(hex) <save|damage|restore>
{
	typeset sec=$(((0x$2 + 0x400000) / 512))
	typeset nsec=$((0x$3 / 512))

	case $4 in
	save)
		log_must dd if=$BRT_VDEV of=$BRT_DIR/leaf$1 bs=512 skip=$sec \
		    count=$nsec ;;
	damage)
		log_must dd if=/dev/urandom of=$BRT_VDEV bs=512 seek=$sec \
		    count=$nsec conv=notrunc ;;
	restore)
		log_must dd if=$BRT_DIR/leaf$1 of=$BRT_VDEV bs=512 seek=$sec \
		    count=$nsec conv=notrunc ;;
	esac
}

# Do it with the first $2 copies of the leaf.  The pool must be exported.
function leaf # <save|damage|restore> [copies]
{
	typeset -i i=0
	typeset off size

	while IFS=: read -r off size; do
		((i < ${2:-3})) || break
		copy_leaf $i $off $size $1
		((i += 1))
	done <$COPIES
	log_must test $i -gt 0
}

function find_leaf
{
	typeset obj

	obj=$(brt_entries_object) || log_fail "no BRT entries object found"
	brt_leaf_copies $obj >$COPIES
	log_note "copies of the BRT leaf:" $(<$COPIES)
}

log_assert "$claim"
log_onexit cleanup

typeset -i n total
log_must save_tunable RECOVER
brt_setup

log_note "one copy damaged"
brt_create_pool
find_leaf
log_must test $(wc -l <$COPIES) -ge 2
log_must zpool export $TESTPOOL
leaf damage 1
brt_import
log_must rm $BRT_MNT/c1
brt_sync_frees
brt_check_zdb 0 0
brt_reuse_space
brt_check_files src c2
log_must test "$(brt_leaked_blocks)" -eq 0
# The damaged copy is found and repaired, by one of the reads or by the scrub.
log_must zpool scrub -w $TESTPOOL
log_must test "$(zpool status -p $TESTPOOL | \
    awk -v v=$BRT_VDEV '$1 == v { print $5 }')" -gt 0
log_must check_pool_status $TESTPOOL "errors" "No known data errors"

log_note "all copies damaged"
brt_create_pool
find_leaf
log_must zpool export $TESTPOOL
leaf damage
brt_import
log_must rm $BRT_MNT/c1
brt_sync_frees
n=$(brt_leaked_blocks)
log_note "$n blocks leaked"
brt_check_zdb 0 0
log_must grep "BRT entries of $n blocks could not be read" $BRT_DIR/zdb.out
brt_reuse_space
brt_check_files src c2
log_must test $n -gt 0
log_must test $n -lt $BRT_BLOCKS
log_must clonefile -f $BRT_MNT/src $BRT_MNT/c3
sync_pool $TESTPOOL
brt_reimport
brt_check_files src c2 c3
total=$(brt_leaked_blocks)
log_must rm $BRT_MNT/src
brt_sync_frees
log_must test "$(brt_leaked_blocks)" -eq $((total + n))
brt_reuse_space
log_must zpool scrub -w $TESTPOOL
brt_reimport
brt_check_files c2 c3
log_must zfs destroy -r $TESTPOOL/$TESTFS
log_must zpool wait -t free $TESTPOOL
brt_sync_frees
# Each of the three files that shared n blocks has leaked its reference, so the
# pool has counted these blocks three times.
total=$(brt_leaked_blocks)
log_must test $total -ge $((3 * n))
brt_check_zdb 0 $(((total - 2 * n) * BRT_BS))
brt_reimport

# Leave a clone in the intent log only.
function clone_in_log # source clone
{
	# Commit something, so that the log exists before the pool is frozen.
	log_must zfs set sync=always $TESTPOOL/$TESTFS
	log_must dd if=/dev/zero of=$BRT_MNT/log bs=512 count=1
	sync_pool $TESTPOOL
	find_leaf
	log_must zpool freeze $TESTPOOL
	log_must clonefile -f $BRT_MNT/$1 $BRT_MNT/$2
	log_must zfs unmount $TESTPOOL/$TESTFS
	log_must zpool export $TESTPOOL
}

function test_log # [dedup]
{
	brt_create_pool $1
	log_must zfs set dedup=off $TESTPOOL/$TESTFS
	clone_in_log src c3
	leaf save
	leaf damage
	# In the background, since a hang here can't be interrupted.
	zpool import -f -d $BRT_DIR $TESTPOOL &
	typeset pid=$!
	log_must wait_for 60 eval "! kill -0 $pid 2>/dev/null"
	log_mustnot wait $pid
	log_must zpool import -f -o readonly=on -d $BRT_DIR $TESTPOOL
	brt_check_files src c1 c2
	log_must zpool export $TESTPOOL
	log_must cp $BRT_VDEV $BRT_DIR/saved

	leaf restore
	log_must zpool import -f -d $BRT_DIR $TESTPOOL
	sync_pool $TESTPOOL
	brt_check_files src c1 c2 c3
	log_must test "$(get_pool_prop bclonesaved $TESTPOOL)" -eq \
	    $((3 * BRT_BS * BRT_BLOCKS))
	brt_check_zdb 0 0
	log_must zpool export $TESTPOOL

	log_must mv $BRT_DIR/saved $BRT_VDEV
	log_must set_tunable32 RECOVER 1
	log_must zpool import -f -d $BRT_DIR $TESTPOOL
	log_must set_tunable32 RECOVER 0
	sync_pool $TESTPOOL
	sync_pool $TESTPOOL
	brt_check_files src c1 c2
	log_mustnot test -s $BRT_MNT/c3
	brt_reuse_space
	brt_reimport
	brt_check_files src c1 c2
}

log_note "a clone in the intent log"
test_log

log_note "a clone in the intent log, of blocks pruned from the DDT"
brt_dedup_setup
test_log dedup
brt_dedup_cleanup

# These clones don't need the BRT, so it doesn't matter that it is damaged.
log_note "a clone in the intent log, of blocks in the DDT"
brt_create_pool
log_must zfs set dedup=on $TESTPOOL/$TESTFS
log_must dd if=$BRT_SEED of=$BRT_MNT/src2 bs=$BRT_BS
sync_pool $TESTPOOL
clone_in_log src2 c3
leaf damage
log_must zpool import -f -d $BRT_DIR $TESTPOOL
sync_pool $TESTPOOL
brt_check_files src c1 c2 src2 c3
brt_check_zdb 0 0
log_must rm $BRT_MNT/src2
brt_sync_frees
brt_reuse_space
brt_reimport
brt_check_files src c1 c2 c3

log_pass "$claim"
