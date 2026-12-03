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
# Copyright (c) 2020 by Lawrence Livermore National Security, LLC.
# Copyright (c) 2026 by Wasabi Technologies, Inc.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/redundancy/redundancy.kshlib

#
# DESCRIPTION:
# Verify non-target disk clear during dRAID rebuild, it should not
# detach its draid spare after the rebuild is complete. Else, if
# more than N disks are cleared in draidN, we may lose data.
#
# STRATEGY:
# 1. Create a draid1 pool with 3 draid spares and fill it with data.
# 2. Fail 1st vdev, rebuild it to the 1st spare and write some data to
#    populate its DTL.
# 3. Fail 2nd vdev, and while rebuilding it to the 2nd spare, clear the
#    1st vdev. Make sure 1st spare is not detached after rebuild is done.
# 4. Write some data so that vdev2's DTL is populated.
# 5. Fail 3rd vdev, and while rebuilding it to the 3rd spare, clear the
#    2nd vdev. Make sure no spare is detached after rebuild is done.
# 6. Refill the filesystem with new data.
# 7. Clear the pool to online previous faulted devices and resilver.
# 8. Verify the pool and its contents.
#

log_assert "Verify disk clear during rebuild on multiple dRAID spares"

log_must set_tunable32 REBUILD_SCRUB_ENABLED 0

function cleanup_tunable
{
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
	log_must set_tunable32 REBUILD_SCRUB_ENABLED 1
	cleanup
}

log_onexit cleanup_tunable

parity=1
spares=3
data=$(random_int_between 2 4)
children=$((parity + data + spares))
draid="draid${parity}:${data}d:${children}c:${spares}s"

setup_test_env $TESTPOOL $draid $children

# Replace vdev3 -> draid1-0-0
log_must zpool offline -f $TESTPOOL $BASEDIR/vdev3
log_must zpool replace -sw $TESTPOOL $BASEDIR/vdev3 draid1-0-0

# Writes that vdev3 must miss so its DTL is non-empty when cleared.
log_must dd if=/dev/urandom of=$TESTDIR/missed_by_vdev3 bs=1M count=16
log_must zpool sync $TESTPOOL

# Replace vdev4 -> draid1-0-1, clearing vdev3 while the rebuild is held
log_must zpool offline -f $TESTPOOL $BASEDIR/vdev4
log_must set_tunable32 SCAN_SUSPEND_PROGRESS 1
log_must zpool replace -s $TESTPOOL $BASEDIR/vdev4 draid1-0-1
log_must zpool clear $TESTPOOL $BASEDIR/vdev3
log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
log_must zpool wait -t resilver $TESTPOOL
log_must check_hotspare_state $TESTPOOL draid1-0-0 "INUSE"

# Writes that vdev4 must miss so its DTLs is non-empty when cleared.
log_must dd if=/dev/urandom of=$TESTDIR/missed_by_vdev4 bs=1M count=16
log_must zpool sync $TESTPOOL

# Replace vdev5 -> draid1-0-2, clearing vdev4 while the rebuild is held
log_must zpool offline -f $TESTPOOL $BASEDIR/vdev5
log_must set_tunable32 SCAN_SUSPEND_PROGRESS 1
log_must zpool replace -s $TESTPOOL $BASEDIR/vdev5 draid1-0-2
log_must zpool clear $TESTPOOL $BASEDIR/vdev4
log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
log_must zpool wait -t resilver $TESTPOOL
log_must check_hotspare_state $TESTPOOL draid1-0-0 "INUSE"
log_must check_hotspare_state $TESTPOOL draid1-0-1 "INUSE"

# Verify, refill and verify the pool contents.
log_must verify_pool $TESTPOOL
log_must check_pool_status $TESTPOOL "scan" "with 0 errors"
refill_test_env $TESTPOOL
log_must verify_pool $TESTPOOL
log_must check_pool_status $TESTPOOL "scan" "repaired 0B"
log_must check_pool_status $TESTPOOL "scan" "with 0 errors"

# Bring everything back online and check for errors.
log_must zpool clear $TESTPOOL
log_must zpool wait -t resilver $TESTPOOL

log_must wait_hotspare_state $TESTPOOL draid1-0-0 "AVAIL"
log_must wait_hotspare_state $TESTPOOL draid1-0-1 "AVAIL"
log_must wait_hotspare_state $TESTPOOL draid1-0-2 "AVAIL"

log_must is_data_valid $TESTPOOL
log_must check_pool_status $TESTPOOL "scan" "repaired 0B"
log_must check_pool_status $TESTPOOL "scan" "with 0 errors"

log_pass "Verify disk clear during rebuild on multiple dRAID spares"
