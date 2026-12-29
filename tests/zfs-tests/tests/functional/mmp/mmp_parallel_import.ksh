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
# Copyright (c) 2026 by The Lustre Collective. All rights reserved.
#

# DESCRIPTION:
#	The activity checks of multihost pools imported at the same time
#	run in parallel, and other pools can be used while they run.
#
# STRATEGY:
#	1. Create a pool with multihost=off and three with multihost=on
#	2. Export the multihost pools with -F and change the hostid, so
#	   each import must run an activity check and a claim
#	3. Import the three multihost pools at the same time
#	4. While they are checked, verify that 'zpool status' of the
#	   other pool returns at once, and that 'zpool list' does during
#	   the claim, when the pools are in the namespace
#	5. Verify every import ran the activity check and succeeded
#	6. Verify the imports took about one check, not three in a row
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/mmp/mmp.cfg
. $STF_SUITE/tests/functional/mmp/mmp.kshlib

verify_runnable "both"

typeset POOLS="${MMP_POOL}1 ${MMP_POOL}2 ${MMP_POOL}3"
typeset OTHER=${MMP_POOL}_other

function cleanup
{
	for pool in $POOLS $OTHER; do
		poolexists $pool && destroy_pool $pool
	done
	log_must rm -rf $MMP_DIR
	log_must set_tunable64 MULTIHOST_FAIL_INTERVALS \
	    $MMP_FAIL_INTERVALS_DEFAULT
	log_must mmp_clear_hostid
}

log_assert "multihost=on activity checks of several pools run in parallel"
log_onexit cleanup

#
# With zfs_multihost_fail_intervals=2 and the default 1s interval each
# import waits 4-5s for the activity check, then 10s for the claim.
#
log_must set_tunable64 MULTIHOST_FAIL_INTERVALS $MMP_FAIL_INTERVALS_MIN
log_must mmp_clear_hostid
log_must mmp_set_hostid $HOSTID1

# 1. Create a pool with multihost=off and three with multihost=on
log_must mkdir -p $MMP_DIR
log_must truncate -s $MINVDEVSIZE $MMP_DIR/other
log_must zpool create -f $OTHER $MMP_DIR/other
for pool in $POOLS; do
	log_must truncate -s $MINVDEVSIZE $MMP_DIR/$pool
	log_must zpool create -f -o multihost=on $pool $MMP_DIR/$pool
done

# 2. Export with -F and change the hostid, so each import must check
for pool in $POOLS; do
	log_must zpool export -F $pool
done
log_must mmp_clear_hostid
log_must mmp_set_hostid $HOSTID2

# 3. Import the three multihost pools at the same time
typeset -i start=$SECONDS
typeset pids=""
for pool in $POOLS; do
	ZFS_LOAD_INFO_DEBUG=1 zpool import -f -d $MMP_DIR $pool \
	    > $MMP_DIR/$pool.log 2>&1 &
	pids="$pids $!"
done

# 4. 'zpool status' and 'zpool list' must not wait for the checks
log_must sleep 2
typeset -i status_start=$SECONDS
log_must zpool status $OTHER
typeset -i status_time=$((SECONDS - status_start))
log_note "zpool status $OTHER took ${status_time}s during the imports"
if [[ $status_time -gt 3 ]]; then
	log_fail "zpool status $OTHER waited ${status_time}s for the imports"
fi

typeset -i wait_claim=$((8 - (SECONDS - start)))
[[ $wait_claim -gt 0 ]] && log_must sleep $wait_claim
typeset -i list_start=$SECONDS
log_must zpool list
typeset -i list_time=$((SECONDS - list_start))
log_note "zpool list took ${list_time}s during the claims"
if [[ $list_time -gt 3 ]]; then
	log_fail "zpool list waited ${list_time}s for the imports"
fi

# 5. Every import ran the activity check and succeeded
typeset -i failed=0
for pid in $pids; do
	wait $pid || failed=$((failed + 1))
done
typeset -i elapsed=$((SECONDS - start))
for pool in $POOLS; do
	cat $MMP_DIR/$pool.log
	log_must grep -q "mmp_result: 0" $MMP_DIR/$pool.log
	log_must poolexists $pool
done
[[ $failed -eq 0 ]] || log_fail "$failed imports failed"

# 6. Three checks in a row would take over 40s, one about 15s
log_note "importing the multihost pools took ${elapsed}s"
if [[ $elapsed -gt 30 ]]; then
	log_fail "imports took ${elapsed}s, the activity checks did not overlap"
fi

log_pass "multihost=on activity checks of several pools run in parallel"
