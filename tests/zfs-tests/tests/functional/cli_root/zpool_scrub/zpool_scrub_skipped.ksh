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
# Verify that skipped blocks cannot make the issued byte count wrap on
# import. Based on Nick Price's reproducer and fix in OpenZFS PR #18928
# (5bd7d4466).
#

verify_runnable "global"

function cleanup
{
	log_must set_tunable32 NO_SCRUB_IO $no_scrub_io
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS $suspend_progress
}

log_assert "A scrub that skipped all I/O reports zero issued after import"

no_scrub_io=$(get_tunable NO_SCRUB_IO)
suspend_progress=$(get_tunable SCAN_SUSPEND_PROGRESS)
log_onexit cleanup

# Defer traversal until the scrub's starting txg has synced. Blocks born
# in that txg are outside the scrub range. Skip all other I/O as well so
# that even a single unaccounted skip would underflow the issued count.
log_must set_tunable32 NO_SCRUB_IO 1
log_must set_tunable32 SCAN_SUSPEND_PROGRESS 1
log_must zpool scrub $TESTPOOL
log_must zpool sync $TESTPOOL
log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
log_must zpool wait -t scrub $TESTPOOL

# Import reconstructs issued from the saved counters for completed scans
# too, so there is no need to race an in-progress scrub.
read -r disk1 disk2 <<< "$(get_disklist_fullpath $TESTPOOL)"
log_must zpool export $TESTPOOL
log_must zpool import -d "$disk1" -d "$disk2" $TESTPOOL

stats=$(zpool status -jp $TESTPOOL | jq -e '.pools[].scan_stats') ||
    log_fail "Cannot read scrub statistics"
log_note "$stats"
log_must jq -e '.state == "FINISHED" and .examined != "0" and
    .examined == .skipped and .issued == "0"' <<< "$stats"

log_pass "Skipped bytes were examined but not issued"
