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
# Copyright 2026 Oxide Computer Company
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zpool_trim/zpool_trim.kshlib

#
# DESCRIPTION:
# A vdev can be detached while the TRIM that resumed on it when it came
# online is starting.  The TRIM thread waits for a txg to sync before it
# loads its progress, and the vdev may have been detached by then.
#
# STRATEGY:
# 1. Create a pool on a file, and a mirrored pool on two files stored in
#    the first pool.
# 2. Start a slow TRIM of one side of the mirror, and take it offline.
# 3. Delay the first pool's I/O, so that the mirrored pool's txgs take
#    a long time to sync.
# 4. Bring the trimmed side online, which resumes its TRIM, and detach it
#    while "zpool online" is still waiting for its txg to sync.
# 5. Verify that the mirrored pool is healthy without the detached side.
#

verify_runnable "global"

function cleanup
{
	zinject -c all
	poolexists $TESTPOOL1 && destroy_pool $TESTPOOL1
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	rm -rf "$TESTDIR"
	log_must set_tunable64 TRIM_EXTENT_BYTES_MAX $trim_extent_bytes_max
}
log_onexit cleanup

# Split each metaslab's TRIM into small extents so that the rate limit keeps
# the TRIM running long enough to take the vdev offline.
typeset trim_extent_bytes_max=$(get_tunable TRIM_EXTENT_BYTES_MAX)
log_must set_tunable64 TRIM_EXTENT_BYTES_MAX $((1024 * 1024))

OUTER="$TESTDIR/outer"
VDEV1="/$TESTPOOL/vdev1"
VDEV2="/$TESTPOOL/vdev2"

log_must mkdir -p "$TESTDIR"
log_must truncate -s 1G "$OUTER"
log_must zpool create -f $TESTPOOL "$OUTER"
log_must truncate -s $MINVDEVSIZE "$VDEV1" "$VDEV2"
log_must zpool create -f $TESTPOOL1 mirror "$VDEV1" "$VDEV2"

log_must zpool trim -r 1M $TESTPOOL1 "$VDEV2"
log_must eval "trim_prog_line $TESTPOOL1 $VDEV2 | grep -q started"
log_must zpool offline $TESTPOOL1 "$VDEV2"

# The TRIM thread exits on its own after the vdev goes offline, once a few
# txgs have synced.  Let it, so that bringing the vdev online starts a new one.
for i in 1 2 3; do
	log_must zpool sync $TESTPOOL1
done

log_must zinject -d "$OUTER" -D 250:1 $TESTPOOL
zpool online $TESTPOOL1 "$VDEV2" &
online_pid=$!
online=false
for i in {1..100}; do
	if zpool status $TESTPOOL1 | grep -qE "$VDEV2 +ONLINE"; then
		online=true
		break
	fi
	sleep 0.1
done
$online || log_fail "$VDEV2 did not come online"

# "zpool online" waits for a txg at least as late as the one the new TRIM
# thread waits for, so if it is still running, so is the race.
kill -0 $online_pid || log_fail "zpool online finished before the detach"
log_must zpool detach $TESTPOOL1 "$VDEV2"
wait $online_pid
log_must zinject -c all

log_must check_pool_status $TESTPOOL1 state ONLINE
log_mustnot eval "zpool status $TESTPOOL1 | grep -q $VDEV2"

log_pass "A vdev can be detached while its TRIM resumes"
