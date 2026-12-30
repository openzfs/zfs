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
# Copyright (c) 2018 by Delphix. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zpool_wait/zpool_wait.kshlib

#
# DESCRIPTION:
# 'zpool wait' works when device removal is canceled.
#
# STRATEGY:
# 1. Create a pool with two disks and some data.
# 2. Hold the removal before its first copy with 'zinject -A pause'.
# 3. Start removing one of the disks.
# 4. Start 'zpool wait'.
# 5. Sleep for a few seconds and check that the process is actually waiting.
# 6. Cancel the removal of the device.
# 7. Check that the wait process returns reasonably promptly.
#

function cleanup
{
	kill_if_running $pid
	[[ -n $id ]] && zinject -c $id
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
}

log_onexit cleanup

verify_inject_points

typeset pid id

log_must zpool create -f $TESTPOOL $DISK1 $DISK2

log_must dd if=/dev/urandom of="/$TESTPOOL/testfile" bs=1k count=16k

# Start removal, but don't allow it to make any progress
id=$(zinject -q -n vdev_removal:copy -A pause $TESTPOOL)
log_must test -n "$id"
log_must zpool remove $TESTPOOL $DISK1
log_must wait_inject_point $id

log_bkgrnd zpool wait -t remove $TESTPOOL
pid=$!

log_must sleep 3
proc_must_exist $pid

log_must zpool remove -s $TESTPOOL
bkgrnd_proc_succeeded $pid

log_pass "'zpool wait -t remove' works when removal is canceled."
