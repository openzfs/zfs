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
# Copyright (c) 2026 by Nick Price.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/direct/dio.cfg
. $STF_SUITE/tests/functional/direct/dio.kshlib

#
# DESCRIPTION:
#	Verify page-aligned I/O from and to kernel buffers works with
#	direct=always.
#
# STRATEGY:
#	1. Set direct=always.
#	2. Create a pool with ashift=12 on a file in the dataset, so that the
#	   kernel reads and writes the file in page-aligned requests.
#	3. Write a file to the pool, export and import the pool, and verify
#	   the data.
#

verify_runnable "global"

function cleanup
{
	poolexists $TESTPOOL1 && destroy_pool $TESTPOOL1
	log_must rm -f $vdev $src
	log_must zfs inherit direct $TESTPOOL/$TESTFS
}

log_assert "Verify direct=always I/O from and to kernel buffers."

log_onexit cleanup

mntpnt=$(get_prop mountpoint $TESTPOOL/$TESTFS)
vdev=$mntpnt/kernel_buffer_vdev
src=$TEST_BASE_DIR/kernel_buffer_src

log_must zfs set direct=always $TESTPOOL/$TESTFS

log_must truncate -s $MINVDEVSIZE $vdev
log_must zpool create -o ashift=12 $TESTPOOL1 $vdev
dst=$(get_prop mountpoint $TESTPOOL1)/kernel_buffer_dst

log_must dd if=/dev/urandom of=$src bs=128k count=8
log_must cp $src $dst
log_must zpool export $TESTPOOL1
log_must zpool import -d $vdev $TESTPOOL1
log_must cmp $src $dst

log_pass "Verified direct=always I/O from and to kernel buffers."
