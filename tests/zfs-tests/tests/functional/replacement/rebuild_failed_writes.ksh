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
# A sequential rebuild must not copy stale data over blocks that were
# written while it ran, when the old leaf failed those writes.
#
# STRATEGY:
# For 'zpool attach -s', 'zpool replace -s' and 'zpool replace -s' to a
# hot spare:
# 1. Create a pool on one leaf and write file A.
# 2. With the rebuild paused, attach the new leaf.
# 3. Make writes to the old leaf fail without reaching it, and write
#    file B, which lands on the new leaf only.
# 4. Clear the injection, resume the rebuild, and wait for it and for
#    the scrub after it.
# 5. Remove the old leaf, import the pool from the new leaf alone, and
#    verify A and B.
#

verify_runnable "global"

DIR=$TEST_BASE_DIR/rebuild_failed_writes
REF=$DIR/ref

function cleanup
{
	zinject -c all >/dev/null 2>&1
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS \
	    $ORIG_SCAN_SUSPEND_PROGRESS
	log_must set_tunable32 REBUILD_SCRUB_ENABLED \
	    $ORIG_REBUILD_SCRUB_ENABLED
	# A pool that lost data may fail to destroy; see test_case.
	if poolexists $TESTPOOL1; then
		zpool export -f $TESTPOOL1 || destroy_pool $TESTPOOL1
	fi
	rm -rf $DIR
}

function write_file # name
{
	log_must cp $REF/$1 /$TESTPOOL1/$1
	sync_pool $TESTPOOL1
}

function test_case # attach | replace | spare
{
	typeset how=$1
	typeset old=$DIR/old/f
	typeset new=$DIR/new/f

	log_note "Case: $how"
	log_must mkdir -p $DIR/old $DIR/new
	log_must truncate -s 512M $old $new
	if [[ $how == "spare" ]]; then
		log_must zpool create -f $TESTPOOL1 $old spare $new
	else
		log_must zpool create -f $TESTPOOL1 $old
	fi
	write_file A

	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 1
	if [[ $how == "attach" ]]; then
		log_must zpool attach -s $TESTPOOL1 $old $new
	else
		log_must zpool replace -s $TESTPOOL1 $old $new
	fi

	log_must zinject -d $old -e io-prefail -T write $TESTPOOL1
	write_file B
	log_must zinject -c all

	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
	log_must zpool wait -t resilver $TESTPOOL1
	log_must zpool wait -t scrub $TESTPOOL1
	zpool status -v $TESTPOOL1
	log_must zpool export $TESTPOOL1

	log_must rm $old
	log_must zpool import -d $DIR/new $TESTPOOL1
	zpool status -v $TESTPOOL1
	for f in A B; do
		cmp -s $REF/$f /$TESTPOOL1/$f || bad="$bad $how:$f"
	done
	# Export instead of destroy: on a pool that lost data, destroy can fail
	# because the root dataset can't be opened.
	log_must zpool export $TESTPOOL1
	log_must rm -rf $DIR/old $DIR/new
}

log_assert "A rebuild does not copy stale data from a leaf that failed writes"

ORIG_SCAN_SUSPEND_PROGRESS=$(get_tunable SCAN_SUSPEND_PROGRESS)
ORIG_REBUILD_SCRUB_ENABLED=$(get_tunable REBUILD_SCRUB_ENABLED)

log_onexit cleanup

# The scrub after the rebuild repairs what the rebuild could not copy.
log_must set_tunable32 REBUILD_SCRUB_ENABLED 1

# B lands in metaslabs the rebuild hasn't reached: it is paused on the
# first metaslab, which is disabled for allocation meanwhile.
log_must mkdir -p $REF
log_must dd if=/dev/urandom of=$REF/A bs=1M count=32
log_must dd if=/dev/urandom of=$REF/B bs=1M count=32

typeset bad=""
for how in attach replace spare; do
	test_case $how
done
[[ -z "$bad" ]] || log_fail "the new leaf alone is missing data in:$bad"

log_pass "A rebuild does not copy stale data from a leaf that failed writes"
