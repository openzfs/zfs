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
#	zdb -d reports a dataset whose objects can't all be listed, because
#	a block of its meta-dnode can't be read, and goes on with the other
#	datasets rather than abort.
#
# STRATEGY:
#	1. Create a pool on a file and a file system with enough files to
#	   spread its dnodes over several meta-dnode blocks.  Export the
#	   pool.
#	2. Check that zdb -dddd succeeds on the exported pool.
#	3. Overwrite every copy of the last meta-dnode block of the file
#	   system.
#	4. Run zdb -dd on the file system and zdb -dddd on the pool.  They
#	   must report the error and exit with status 3, not be killed by a
#	   signal, and zdb -dddd must still dump the pool's root dataset,
#	   which it visits after the file system.
#

verify_runnable "global"

VDEV_DIR=$TEST_BASE_DIR/zdb_meta_dnode
VDEV=$VDEV_DIR/vdev

function cleanup
{
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	log_must rm -rf $VDEV_DIR
}

log_assert "zdb -d reports a damaged meta-dnode block instead of aborting"
log_onexit cleanup

log_must mkdir -p $VDEV_DIR
log_must truncate -s $MINVDEVSIZE $VDEV
log_must zpool create $TESTPOOL $VDEV
log_must zfs create $TESTPOOL/$TESTFS
mntpnt=$(get_prop mountpoint $TESTPOOL/$TESTFS)
for i in {1..200}; do
	touch $mntpnt/file$i || log_fail "touch $mntpnt/file$i failed"
done
log_must sync_pool $TESTPOOL
log_must zpool export $TESTPOOL

log_must eval "zdb -e -p $VDEV_DIR -dddd $TESTPOOL >/dev/null"

#
# Find the offset and the DVAs of the last allocated level 0 block of the
# file system's meta-dnode (object 0).
#
set -A blk $(zdb -e -p $VDEV_DIR -dddddd $TESTPOOL/$TESTFS 0 | awk '
    /Indirect blocks:/ { n++ }
    n == 1 && $2 == "L0" {
	d = ""
	for (i = 3; i <= NF; i++)
		if ($i ~ /^0:[0-9a-f]+:[0-9a-f]+$/)
			d = d " " $i
	if (d != "")
		last = $1 d
    }
    END { print last }')
((${#blk[@]} > 1)) || log_fail "no meta-dnode block with DVAs"
[[ ${blk[0]} != 0 ]] || log_fail "the meta-dnode has a single block"
log_note "meta-dnode block at offset ${blk[0]}: ${blk[*]:1}"

for dva in "${blk[@]:1}"; do
	set -A d $(echo $dva | tr ':' ' ')
	typeset -i offset=$((16#${d[1]}))
	typeset -i asize=$((16#${d[2]}))
	# DVA offsets start after the 4M of front labels and boot block.
	log_must dd if=/dev/urandom of=$VDEV bs=512 conv=notrunc \
	    seek=$(((4194304 + offset) / 512)) count=$((asize / 512))
done

#
# Without the fix, zdb aborts after dmu_object_next() fails.
#
for target in "-dd $TESTPOOL/$TESTFS" "-dddd $TESTPOOL"; do
	out=$(zdb -e -p $VDEV_DIR $target 2>&1)
	typeset -i ret=$?
	log_note "zdb $target exited $ret"
	((ret == 3)) || log_fail "zdb $target exited $ret, expected 3"
	echo "$out" | grep -q "dmu_object_next() = " || \
	    log_fail "zdb $target did not report the dmu_object_next() error"
done
echo "$out" | grep -q "^Dataset $TESTPOOL \[ZPL\]" || \
    log_fail "zdb -dddd did not dump $TESTPOOL after the damaged dataset"

log_pass "zdb -d reports a damaged meta-dnode block instead of aborting"
