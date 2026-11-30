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
# Copyright 2026 by Lawrence Livermore National Security, LLC
#

#
# DESCRIPTION:
#	Leave state behind for the leak check (zfs_hygiene) to report and
#	undo.  This tests the leak check, not ZFS: run it with hygiene.run
#	and check the "Leaked state:" lines.
#
# STRATEGY:
#	1. Change a tunable.
#	2. Leave pools on a file and on a disk imported, and others exported.
#	3. Add swap on a zvol.
#	4. Change properties of $TESTPOOL, its vdev and its file system, and
#	   create a dataset.
#	5. Leave a zinject handler.
#

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"

read -r DISK0 DISK1 DISK2 _ <<<"$DISKS"
[[ -n $DISK2 ]] || log_unsupported "Needs three disks"

log_must set_tunable32 READ_SIT_OUT_SECS 6

log_must truncate -s $MINVDEVSIZE $TEST_BASE_DIR/vdev_file.0
log_must zpool create testpool1 $TEST_BASE_DIR/vdev_file.0

log_must truncate -s $MINVDEVSIZE $TEST_BASE_DIR/non-standard-vdev-file-name
log_must zpool create testpool2 $TEST_BASE_DIR/non-standard-vdev-file-name
log_must zpool export testpool2

log_must zpool create testpool3 $DISK1
log_must zpool export testpool3

log_must zpool create testpool4 $DISK2
log_must zfs create -V 64M testpool4/vol
block_device_wait $ZVOL_DEVDIR/testpool4/vol
swap_setup $ZVOL_DEVDIR/testpool4/vol

log_must zpool set autoreplace=on $TESTPOOL
log_must zpool set org.openzfs:hygiene=leaked $TESTPOOL
log_must zpool set slow_io_n=42 $TESTPOOL $DISK0
log_must zfs set copies=3 $TESTPOOL
log_must zfs set quota=1G $TESTPOOL/$TESTFS
log_must zfs inherit mountpoint $TESTPOOL/$TESTFS
log_must zfs create $TESTPOOL/ds1

log_must zinject -d $DISK0 -f 0.0001 -T write $TESTPOOL

log_pass "Left state for the leak check"
