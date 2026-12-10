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
# Description:
# Forced ganging must not fail the writes of blocks too small to gang.
# metaslab_force_ganging applies to every pool on the system, so a gang
# test that sets a low threshold also reaches pools with a larger
# ashift, like a root pool on 4K-sector disks.
#
# Strategy:
# For an ashift=12 pool with the threshold at 1500 bytes (as the other
# gang tests use), and an ashift=9 pool with the threshold at 512 bytes:
# 1. Create the pool and force every block at or above the threshold to
#    gang.
# 2. Write blocks of the pool's minimum allocation size and a 128K block,
#    and sync.
# 3. Verify that the pool did not suspend and the 128K block was ganged.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/gang_blocks/gang_blocks.kshlib

# A file, so that the ashift=9 pool is really ashift 9 on 4K-sector disks.
typeset -r VDEV=$TEST_BASE_DIR/gang_min_alloc
typeset writer=""

function suspended
{
	[[ $(kstat_pool $TESTPOOL state) == "SUSPENDED" ]]
}

function cleanup_min_alloc
{
	# Turn forcing off, so that the writer can finish and a suspended
	# pool can resume and be destroyed.
	set_tunable32 METASLAB_FORCE_GANGING_PCT 0
	if poolexists $TESTPOOL && suspended; then
		zpool clear $TESTPOOL
	fi
	[[ -n $writer ]] && wait $writer
	destroy_pool $TESTPOOL
	rm -f $VDEV
	restore_tunable METASLAB_FORCE_GANGING
	restore_tunable METASLAB_FORCE_GANGING_PCT
}

function test_min_alloc
{
	typeset -i ashift=$1
	typeset -i threshold=$2
	typeset -i minblock=$((1 << ashift))
	typeset -i waited=0

	log_must truncate -s $MINVDEVSIZE $VDEV
	log_must zpool create -f -o ashift=$ashift $TESTPOOL $VDEV
	# Create the datasets before forcing: without the fix, a sync task
	# would hang on the suspended pool.
	log_must zfs create -o compression=off -o recordsize=$minblock \
	    $TESTPOOL/small
	log_must zfs create -o compression=off -o recordsize=128k \
	    $TESTPOOL/large
	log_must set_tunable64 METASLAB_FORCE_GANGING $threshold
	log_must set_tunable32 METASLAB_FORCE_GANGING_PCT 100

	# Write and sync in the background, so that a suspended pool fails
	# the test instead of hanging it.
	(mkfile $((4 * minblock)) /$TESTPOOL/small/file &&
	    mkfile 128k /$TESTPOOL/large/file &&
	    zpool sync $TESTPOOL) &
	writer=$!
	while kill -0 $writer 2>/dev/null; do
		suspended && log_fail "ashift=$ashift pool suspended" \
		    "(force_ganging=$threshold)"
		(( waited >= 60 )) && log_fail "ashift=$ashift writes hung" \
		    "for ${waited}s"
		sleep 1
		(( waited += 1 ))
	done
	log_must wait $writer
	writer=""

	check_is_gang_dva "$(get_first_block_dva $TESTPOOL/large file)"

	log_must set_tunable32 METASLAB_FORCE_GANGING_PCT 0
	log_must zpool destroy $TESTPOOL
	log_must rm -f $VDEV
}

log_assert "Forced ganging doesn't fail blocks too small to gang."

preamble
log_onexit cleanup_min_alloc

test_min_alloc 12 1500
test_min_alloc 9 512

log_pass "Forced ganging doesn't fail blocks too small to gang."
