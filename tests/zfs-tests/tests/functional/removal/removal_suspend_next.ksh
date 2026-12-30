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
# Copyright (c) 2026 by Will Rouesnel. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/removal/removal.kshlib

#
# DESCRIPTION:
# A "zpool remove -s" that has found a removal can go on safely after that
# removal completes.
#
# STRATEGY:
# 1. Hold a removal before its first copy, and hold a "zpool remove -s" that
#    has found it.  Let the removal complete.
# 2. Let the "zpool remove -s" go on.  It must fail.
# 3. Repeat 1, but hold the next removal before its first copy too.  The
#    "zpool remove -s" must cancel that one.  Do this twice.
#
# If a removal's memory were freed when it completes, 2 would find the freed
# lock on FreeBSD, and 3 would miss the new removal on Linux.  The new one can
# by chance get the old one's memory, which hides that, so 3 is done twice.
#

verify_runnable "global"
verify_inject_points

typeset VDEV=$TEST_BASE_DIR/removal_suspend_next copy suspend pid=""

function cleanup
{
	zinject -c all
	# Without the fix, the pool can hang
	[[ -n $pid ]] && kill -0 $pid 2>/dev/null && return
	poolexists $TESTPOOL1 && destroy_pool $TESTPOOL1
	rm -f $VDEV.[12345]
}
log_onexit cleanup

function remove_and_hold # vdev
{
	copy=$(zinject -q -n vdev_removal:copy -A pause $TESTPOOL1)
	log_must zpool remove $TESTPOOL1 $1
	log_must wait_inject_point $copy
}

log_must truncate -s $MINVDEVSIZE $VDEV.1 $VDEV.2 $VDEV.3 $VDEV.4 $VDEV.5
log_must zpool create -f $TESTPOOL1 $VDEV.1 $VDEV.2 $VDEV.3 $VDEV.4 $VDEV.5
log_must dd if=/dev/urandom of=/$TESTPOOL1/file bs=1M count=4
sync_pool $TESTPOOL1

for i in 1 2 3; do
	remove_and_hold $VDEV.$i
	suspend=$(zinject -q -n vdev_removal:suspend -A pause $TESTPOOL1)
	zpool remove -s $TESTPOOL1 &
	pid=$!
	log_must wait_inject_point $suspend
	log_must zinject -c $copy
	log_must zpool wait -t remove $TESTPOOL1

	(( i > 1 )) && remove_and_hold $VDEV.$((i + 1))
	log_must zinject -c $suspend
	typeset -i n=0
	while kill -0 $pid 2>/dev/null; do
		(( n++ < 100 )) || log_fail "zpool remove -s hangs"
		sleep 0.1
	done
	if (( i == 1 )); then
		wait $pid && log_fail "zpool remove -s succeeded"
		continue
	fi
	wait $pid || log_fail "zpool remove -s failed"
	log_must check_pool_status $TESTPOOL1 "remove" "canceled"
	log_must zinject -c $copy
done

log_pass "A suspend can go on after the removal it found has completed"
