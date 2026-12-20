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
# Copyright (c) 2026, John White.
#

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
#	'zpool status' and 'zpool get' do not crash on a pool whose reload
#	failed before its MOS was opened.  An unloaded pool keeps its config
#	(with the top-level vdev ZAPs) and its feature cache, so the config
#	that the failed load generates asked for rebuild and checkpoint
#	stats from a MOS that was not there.
#
# STRATEGY:
#	1. Create a mirror pool of two files (device_rebuild is enabled).
#	2. Unload the pool with zinject -u, and move both files away.
#	3. Run 'zpool status' and 'zpool get all'.  They may fail, but the
#	   system must not crash.
#	4. Move the files back, and verify that the pool opens and is good.
#

verify_runnable "global"

typeset vdev_a=$TESTDIR/vdev_a
typeset vdev_b=$TESTDIR/vdev_b
typeset hidden=$TESTDIR/hidden

function cleanup
{
	[[ -e $hidden/vdev_a ]] && mv $hidden/vdev_a $vdev_a
	[[ -e $hidden/vdev_b ]] && mv $hidden/vdev_b $vdev_b
	poolexists $TESTPOOL2 && destroy_pool $TESTPOOL2
	rm -rf $hidden
	rm -f $vdev_a $vdev_b
}

log_assert "'zpool status' does not crash on a pool whose reload failed"
log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $vdev_a $vdev_b
log_must zpool create -f -O canmount=off $TESTPOOL2 mirror $vdev_a $vdev_b
log_must test "$(get_pool_prop feature@device_rebuild $TESTPOOL2)" != \
    "disabled"

log_must zinject -u $TESTPOOL2
log_must mkdir -p $hidden
log_must mv $vdev_a $vdev_b $hidden

zpool status $TESTPOOL2
zpool get all $TESTPOOL2 > /dev/null
zpool status -v $TESTPOOL2

log_must mv $hidden/vdev_a $vdev_a
log_must mv $hidden/vdev_b $vdev_b
log_must zpool clear $TESTPOOL2
log_must zpool status $TESTPOOL2
log_must check_state $TESTPOOL2 "" "online"

log_pass "'zpool status' does not crash on a pool whose reload failed"
