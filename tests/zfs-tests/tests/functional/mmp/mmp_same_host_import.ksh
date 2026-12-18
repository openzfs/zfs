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
# Copyright (c) 2026 by The Lustre Collective.
#

# DESCRIPTION:
#	A pool which was not cleanly exported by the host that last imported
#	it is imported again by the same host without waiting for the
#	fail_intervals recorded in the uberblock.  Another host still waits
#	for them.
#
# STRATEGY:
#	1. Set a long fail_intervals and a short import_intervals
#	2. Create a zpool with multihost=on
#	3. Export it without marking it exported, import it with the same
#	   hostid, and verify the short activity check
#	4. Export it without marking it exported, import it with another
#	   hostid, and verify the long activity check
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/mmp/mmp.cfg
. $STF_SUITE/tests/functional/mmp/mmp.kshlib

verify_runnable "both"

# Activity check written to the uberblock: 30 * 1s * 2 = 60s
typeset -i FAIL_INTERVALS=30
typeset -i REMOTE_SECS=$((FAIL_INTERVALS * MMP_INTERVAL_DEFAULT * 2 / 1000))
# Same host activity check: 2 * (1s + mmp_delay of about 1s), plus up
# to 25%, then a 10 * 1s claim.  Allow twice that for slow systems.
typeset -i IMPORT_INTERVALS=2
typeset -i LOCAL_MAX_SECS=$(( (IMPORT_INTERVALS * 2 * 5 / 4 + 10) * 2 ))
typeset -i saved_import_intervals=$(get_tunable MULTIHOST_IMPORT_INTERVALS)
typeset -i saved_fail_intervals=$(get_tunable MULTIHOST_FAIL_INTERVALS)

function cleanup
{
	mmp_pool_destroy $MMP_POOL $MMP_DIR
	log_must mmp_clear_hostid
	log_must set_tunable64 MULTIHOST_INTERVAL $MMP_INTERVAL_DEFAULT
	log_must set_tunable64 MULTIHOST_FAIL_INTERVALS $saved_fail_intervals
	log_must set_tunable64 MULTIHOST_IMPORT_INTERVALS \
	    $saved_import_intervals
}

log_assert "same host import of an unexported pool uses the local duration"
log_onexit cleanup

# 1. Set a long fail_intervals and a short import_intervals
log_must set_tunable64 MULTIHOST_INTERVAL $MMP_INTERVAL_DEFAULT
log_must set_tunable64 MULTIHOST_FAIL_INTERVALS $FAIL_INTERVALS
log_must set_tunable64 MULTIHOST_IMPORT_INTERVALS $IMPORT_INTERVALS

# 2. Create a zpool with multihost=on
mmp_pool_create_simple $MMP_POOL $MMP_DIR
log_must sync_pool $MMP_POOL

# 3. Same hostid: short activity check
log_note "Verify the same hostid imports after the local duration"
log_must zpool export -F $MMP_POOL
SECONDS=0
log_must import_activity_check $MMP_POOL "-d $MMP_DIR"
typeset -i elapsed=$SECONDS
log_note "same hostid import took $elapsed seconds"
if ((elapsed >= LOCAL_MAX_SECS)); then
	log_fail "same hostid import took $elapsed >= $LOCAL_MAX_SECS seconds"
fi

# 4. Other hostid: full activity check
log_note "Verify another hostid waits for the recorded fail_intervals"
log_must sync_pool $MMP_POOL
log_must zpool export -F $MMP_POOL
log_must mmp_clear_hostid
log_must mmp_set_hostid $HOSTID2
SECONDS=0
log_must import_activity_check $MMP_POOL "-d $MMP_DIR -f"
elapsed=$SECONDS
log_note "other hostid import took $elapsed seconds"
if ((elapsed < REMOTE_SECS)); then
	log_fail "other hostid import took $elapsed < $REMOTE_SECS seconds"
fi

log_pass "same host import of an unexported pool uses the local duration"
