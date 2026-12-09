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

#
# DESCRIPTION:
# A block pointer whose DVA fails zfs_blkptr_verify() but which is
# covered by a valid checksum in its parent (e.g. a bit flip in memory
# before the parent was written) must not be passed to metaslab_free()
# when the block is freed.  With zfs_recover set the block must be leaked
# and the pool must stay usable.
#
# The pre-packaged pool has two such block pointers, both for block 3 of
# 'file' (4k records), with bit 60 of DVA[0]'s offset set: one in
# invalid_bp/fs1 and one in invalid_bp/fs2.
#
# A second pool, invalid_bp_nd, has six damaged block pointers for
# block 3 of a file, with valid DVA vdevs and offsets:
#   fsc: invalid compression.  The free does not use it, so the block
#        must be freed as before, with or without zfs_recover.
#   fsk: dedup bit set on a fletcher4 block, which has no DDT.
#   fsa: DVA[0] ASIZE not a multiple of the sector size (ashift=12).
#   fsg: gang bit set on a plain block, so its "gang header" can't be
#        read when it is freed.
#   fsb: birth txg later than any txg, in a file with a snapshot, so
#        removing the file would free the snapshot's copy.
#   fsl: 'clone' is a block clone of 'file', and its BP says the block
#        is a dnode block (a valid metadata type).  Freeing it must still
#        drop a reference in the BRT, not free the block 'file' uses.
# fsk, fsa, fsg and fsb cannot be freed safely, so with zfs_recover set
# they must be leaked, and the snapshot must keep its data.
#
# STRATEGY:
# 1. Import the pool read-only; the damaged block reads as an error.
# 2. Set zfs_recover and import the pool read-write.
# 3. Overwrite the damaged block of fs1/file (free via zio_free()).
# 4. Destroy fs2 (free via async destroy and zio_free_sync()).
# 5. Verify the pool is healthy, writable and scrubs clean.
# 6. Verify zdb reports exactly the two damaged blocks as leaked.
# 7. Import invalid_bp_nd without zfs_recover, destroy fsc and remove
#    fsl/clone; fsl/file must still read the same.
# 8. Set zfs_recover, destroy fsk, fsa and fsg, and remove fsb/file.
# 9. Verify fsb@s still reads the same, the pool scrubs clean, zdb finds
#    no referenced block marked free, and it reports exactly the fsk,
#    fsa and fsg blocks as leaked.
#

verify_runnable "global"

POOL_NAME=invalid_bp
POOL_FILE=invalid_bp.dat
POOL2_NAME=invalid_bp_nd
POOL2_FILE=invalid_bp_nondva.dat
BLOCKFILES=$STF_SUITE/tests/functional/cli_root/zpool_import/blockfiles
IMG_DIR=$TEST_BASE_DIR/invalid_bp_free.$$
ALTROOT=$TEST_BASE_DIR/invalid_bp_free_root.$$
ZDB_OUT=$TEST_BASE_DIR/invalid_bp_free_zdb.$$

function cleanup
{
	poolexists $POOL_NAME && destroy_pool $POOL_NAME
	poolexists $POOL2_NAME && destroy_pool $POOL2_NAME
	rm -rf $IMG_DIR $ALTROOT $ZDB_OUT
	log_must set_tunable32 RECOVER $saved_recover
}

log_assert "Freeing an invalid block pointer leaks it with zfs_recover set"
saved_recover=$(get_tunable RECOVER)
log_onexit cleanup

log_must mkdir -p $IMG_DIR $ALTROOT
log_must eval "bzcat <$BLOCKFILES/$POOL_FILE.bz2 >$IMG_DIR/$POOL_FILE"
log_must eval "bzcat <$BLOCKFILES/$POOL2_FILE.bz2 >$IMG_DIR/$POOL2_FILE"

# 1. Read-only import works; the damaged block cannot be read.
log_must zpool import -d $IMG_DIR -o readonly=on -R $ALTROOT $POOL_NAME
log_must dd if=$ALTROOT/$POOL_NAME/fs1/file of=/dev/null bs=4k count=3
log_mustnot dd if=$ALTROOT/$POOL_NAME/fs1/file of=/dev/null bs=4k skip=3 \
    count=1
log_must zpool export $POOL_NAME

# 2. Read-write import with zfs_recover set.
log_must set_tunable32 RECOVER 1
log_must zpool import -d $IMG_DIR -R $ALTROOT $POOL_NAME

# 3. Overwriting the block frees the old, invalid, block pointer.
log_must dd if=/dev/urandom of=$ALTROOT/$POOL_NAME/fs1/file bs=4k \
    count=1 seek=3 conv=notrunc
sync_pool $POOL_NAME
log_must dd if=$ALTROOT/$POOL_NAME/fs1/file of=/dev/null bs=4k

# 4. Destroying the dataset frees it from the async destroy path.
log_must zfs destroy $POOL_NAME/fs2
log_must zpool wait -t free $POOL_NAME
sync_pool $POOL_NAME

# 5. The pool keeps working.
log_must zfs create $POOL_NAME/fs3
log_must dd if=/dev/urandom of=$ALTROOT/$POOL_NAME/fs3/file bs=128k count=8
sync_pool $POOL_NAME
log_must zpool scrub -w $POOL_NAME
log_must check_state $POOL_NAME "" "ONLINE"
log_must eval "zpool status $POOL_NAME | grep -q 'with 0 errors'"
log_must eval "zpool status $POOL_NAME | grep -q 'No known data errors'"
log_must zpool export $POOL_NAME

# 6. Both damaged blocks were leaked rather than freed.
zdb -e -p $IMG_DIR -b $POOL_NAME >$ZDB_OUT 2>&1
log_note "$(grep -i leak $ZDB_OUT)"
log_must test "$(grep -c '^leaked space:' $ZDB_OUT)" -eq 2

log_must zpool import -d $IMG_DIR -R $ALTROOT $POOL_NAME
log_must zpool export $POOL_NAME

# 7. A field that the free does not use doesn't stop the free.
log_must set_tunable32 RECOVER 0
log_must zpool import -d $IMG_DIR -R $ALTROOT $POOL2_NAME
log_must zfs destroy $POOL2_NAME/fsc
log_must zpool wait -t free $POOL2_NAME
FSL=$(get_prop mountpoint $POOL2_NAME/fsl)
file_before=$(xxh128digest $FSL/file)
log_must rm $FSL/clone
for i in 1 2 3; do
	sync_pool $POOL2_NAME
done
log_must zpool wait -t free $POOL2_NAME
log_must test -n "$file_before"
log_must test "$(xxh128digest $FSL/file)" = "$file_before"

# 8. BPs that the free can't handle are leaked with zfs_recover set.
log_must set_tunable32 RECOVER 1
log_must zfs destroy $POOL2_NAME/fsk
log_must zfs destroy $POOL2_NAME/fsa
log_must zfs destroy $POOL2_NAME/fsg
log_must zpool wait -t free $POOL2_NAME
FSB=$(get_prop mountpoint $POOL2_NAME/fsb)
SNAPFILE=$FSB/.zfs/snapshot/s/file
snap_before=$(xxh128digest $SNAPFILE)
log_must rm $FSB/file
for i in 1 2 3; do
	sync_pool $POOL2_NAME
done

# 9. The pool is fine; fsb@s is intact; only the fsk, fsa and fsg blocks
# (4k each) are leaked.
log_must test -n "$snap_before"
log_must test "$(xxh128digest $SNAPFILE)" = "$snap_before"
log_must zpool scrub -w $POOL2_NAME
log_must check_state $POOL2_NAME "" "ONLINE"
log_must eval "zpool status $POOL2_NAME | grep -q 'with 0 errors'"
log_must eval "zpool status $POOL2_NAME | grep -q 'No known data errors'"
log_must zpool export $POOL2_NAME
zdb -e -p $IMG_DIR -b $POOL2_NAME >$ZDB_OUT 2>&1
log_note "$(grep -i leak $ZDB_OUT)"
log_mustnot grep -q 'claim error' $ZDB_OUT
log_must test "$(grep -c '^leaked space:' $ZDB_OUT)" -eq 3
log_must test "$(awk '/^leaked space:/ { s += $NF } END { print s }' \
    $ZDB_OUT)" -eq 12288

log_pass "Freeing an invalid block pointer leaks it with zfs_recover set"
