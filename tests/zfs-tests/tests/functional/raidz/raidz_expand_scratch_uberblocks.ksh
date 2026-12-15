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

verify_runnable "global"

log_assert "A RAID-Z expansion writes both scratch uberblocks"

limit=$(get_tunable RAIDZ_EXPAND_MAX_REFLOW_BYTES) ||
    log_fail "Cannot read raidz_expand_max_reflow_bytes"
dir=$(mktemp -d "$TEST_BASE_DIR/scratch-uberblocks.XXXXXX") ||
    log_fail "Cannot create vdev directory"
pool_created=0

function cleanup
{
	log_must set_tunable64 RAIDZ_EXPAND_MAX_REFLOW_BYTES "$limit"
	(( pool_created )) && destroy_pool "$TESTPOOL"
	log_must rm -rf "$dir"
}

log_onexit cleanup

log_must truncate -s 128M "$dir"/disk{1,2,3,4}
log_must zpool create -o ashift=9 -o cachefile=none -m "$dir/mnt" \
    "$TESTPOOL" raidz1 "$dir"/disk{1,2,3}
pool_created=1
log_must dd if=/dev/urandom of="$dir/mnt/data" bs=1M count=32
log_must zpool sync "$TESTPOOL"
log_must set_tunable64 RAIDZ_EXPAND_MAX_REFLOW_BYTES 1
log_must zpool attach "$TESTPOOL" raidz1-0 "$dir/disk4"
wait_raidz_expand_paused "$TESTPOOL"

# The scratch phase writes two uberblocks for the same txg in adjacent
# slots, first with the scratch copy valid, then with the new layout synced.
zdb -lu "$dir/disk1" > "$dir/labels" || log_fail "Cannot read disk1 labels"
for state in 1 2; do
	log_must grep -E "raidz_reflow state=$state off=[1-9][0-9]*" \
	    "$dir/labels"
done

log_pass "Both scratch uberblocks were written"
