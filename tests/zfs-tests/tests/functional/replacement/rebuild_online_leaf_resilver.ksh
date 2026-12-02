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
# A leaf onlined while a sequential rebuild runs keeps the record of the
# writes it missed, and a healing resilver repairs it once the rebuild
# completes.  The rebuild does not write to that leaf.
#
# STRATEGY:
# For the scrub after the rebuild disabled, then enabled:
# 1. Create a two-way mirror, write file A, offline the second leaf
#    and write file B, which that leaf misses.
# 2. With the rebuild paused, attach a third leaf with 'zpool attach -s'
#    and online the second leaf.
# 3. Resume the rebuild and wait for it and for the scan that follows.
# 4. Verify the second leaf has no checksum errors: had it been trusted,
#    a scrub would have read its stale copies.
# 5. Move the other leaves away, import the pool read-only from the
#    second leaf alone, and verify A and B.
#

verify_runnable "global"

DIR=$TEST_BASE_DIR/rebuild_online_leaf_resilver
REF=$DIR/ref

function cleanup
{
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS \
	    $ORIG_SCAN_SUSPEND_PROGRESS
	log_must set_tunable32 REBUILD_SCRUB_ENABLED \
	    $ORIG_REBUILD_SCRUB_ENABLED
	poolexists $TESTPOOL1 && destroy_pool $TESTPOOL1
	rm -rf $DIR
}

function write_file # name
{
	log_must dd if=/dev/urandom of=$REF/$1 bs=1M count=32
	log_must cp $REF/$1 /$TESTPOOL1/$1
	sync_pool $TESTPOOL1
}

function test_online_leaf # rebuild_scrub_enabled
{
	typeset scrub=$1
	typeset bad=""
	typeset cksum

	# Each leaf in its own directory, so the pool can be imported
	# from one.
	log_must mkdir -p $DIR/d0 $DIR/d1 $DIR/d2 $DIR/away $REF
	log_must truncate -s 512M $DIR/d0/f $DIR/d1/f $DIR/d2/f
	log_must zpool create -f -O compression=off $TESTPOOL1 \
	    mirror $DIR/d0/f $DIR/d1/f
	write_file A
	log_must zpool offline $TESTPOOL1 $DIR/d1/f
	write_file B

	log_must set_tunable32 REBUILD_SCRUB_ENABLED $scrub
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 1
	log_must zpool attach -s $TESTPOOL1 $DIR/d0/f $DIR/d2/f
	log_must zpool online $TESTPOOL1 $DIR/d1/f
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
	log_must zpool wait -t resilver,scrub $TESTPOOL1
	log_must eval \
	    "zpool history -i $TESTPOOL1 | grep -q ' rebuild .* complete'"
	zpool status -v $TESTPOOL1

	cksum=$(zpool status -p $TESTPOOL1 |
	    awk -v d=$DIR/d1/f '$1 == d { print $5 }')
	log_note "checksum errors on the onlined leaf: $cksum"
	[[ "$cksum" == 0 ]] ||
	    log_fail "the onlined leaf was read as current (scrub=$scrub)"
	log_must zpool export $TESTPOOL1

	# The import would open the other leaves by path, so move them away.
	log_must mv $DIR/d0/f $DIR/away/d0
	log_must mv $DIR/d2/f $DIR/away/d2
	log_must zpool import -o readonly=on -d $DIR/d1 $TESTPOOL1
	zpool status -v $TESTPOOL1
	for f in A B; do
		cmp -s $REF/$f /$TESTPOOL1/$f || bad="$bad $f"
	done
	log_must zpool export $TESTPOOL1
	log_must mv $DIR/away/d0 $DIR/d0/f
	log_must mv $DIR/away/d2 $DIR/d2/f
	log_must zpool import -d $DIR/d0 -d $DIR/d1 -d $DIR/d2 $TESTPOOL1
	[[ -z "$bad" ]] ||
	    log_fail "the onlined leaf alone is missing data in:$bad" \
	    "(scrub=$scrub)"

	destroy_pool $TESTPOOL1
	rm -rf $DIR
}

log_assert "A leaf onlined during a rebuild is resilvered after it"

ORIG_SCAN_SUSPEND_PROGRESS=$(get_tunable SCAN_SUSPEND_PROGRESS)
ORIG_REBUILD_SCRUB_ENABLED=$(get_tunable REBUILD_SCRUB_ENABLED)

log_onexit cleanup

test_online_leaf 0
test_online_leaf 1

log_pass "A leaf onlined during a rebuild is resilvered after it"
