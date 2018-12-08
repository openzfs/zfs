#!/bin/ksh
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
#
# Verify zhack scrub works on an exported pool.
#
# Strategy:
#
# 1. Create a mirrored pool on two files and write some data to it.
# 2. Export the pool and scrub it with zhack scrub.
#

. "$STF_SUITE"/include/libtest.shlib

verify_runnable "global"

VDEV_DIR="$TEST_BASE_DIR/zhack_scrub"
VDEV1="$VDEV_DIR/vdev1"
VDEV2="$VDEV_DIR/vdev2"

function cleanup
{
	poolexists "$TESTPOOL" && destroy_pool "$TESTPOOL"
	rm -rf "$VDEV_DIR"
}

log_onexit cleanup

log_assert "Verify zhack scrub works"

log_must mkdir -p "$VDEV_DIR"
log_must truncate -s "$MINVDEVSIZE" "$VDEV1" "$VDEV2"
log_must zpool create -f "$TESTPOOL" mirror "$VDEV1" "$VDEV2"
log_must file_write -b 1048576 -c 100 -o create -d 0 \
    -f "$(get_prop mountpoint "$TESTPOOL")/bigfile"

log_must zpool export "$TESTPOOL"
log_must zhack -d "$VDEV_DIR" scrub -v "$TESTPOOL"
log_must zpool import -d "$VDEV_DIR" "$TESTPOOL"

log_pass "Verify zhack scrub works"
