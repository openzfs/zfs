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
# Copyright (c) 2026 Tigerblue77
#

. $STF_SUITE/tests/functional/cli_root/zpool_import/zpool_import.kshlib

#
# DESCRIPTION:
#	A device holding a copy of a removed vdev's label at another slot
#	than the one it was written at, so that its checksum is bad, is not
#	taken for a member of the pool by the import scan.
#
# STRATEGY:
#	1. Create a pool with three disks and write some data
#	2. Save the first label of the first disk
#	3. Remove the first disk from the pool, then export the pool
#	4. Copy the saved label into the second label slot of a fourth disk
#	5. Verify that zdb reports a bad label checksum on the fourth disk
#	6. Verify that the pool imports, healthy, without the fourth disk
#

verify_runnable "global"

typeset saved_label=$TEST_BASE_DIR/misplaced_label.$$

function cleanup_misplaced
{
	rm -f $saved_label
	cleanup
}

log_onexit cleanup_misplaced

log_must zpool create $TESTPOOL1 $VDEV0 $VDEV1 $VDEV2
log_must dd if=/dev/urandom of=/$TESTPOOL1/file bs=1M count=8
log_must zpool sync $TESTPOOL1

log_must dd if=$VDEV0 of=$saved_label bs=256k count=1

log_must zpool remove -w $TESTPOOL1 $VDEV0
log_must zpool export $TESTPOOL1

log_must dd if=/dev/zero of=$VDEV3 bs=1M count=1 conv=notrunc
log_must dd if=$saved_label of=$VDEV3 bs=256k seek=1 count=1 conv=notrunc
log_must eval "zdb -l $VDEV3 | grep -q 'Bad label cksum'"

log_must zpool import -d $DEVICE_DIR $TESTPOOL1
log_must check_pool_healthy $TESTPOOL1
log_mustnot eval "zpool status $TESTPOOL1 | grep -q '$VDEV3'"

log_must zpool destroy $TESTPOOL1
log_must dd if=/dev/zero of=$VDEV3 bs=1M count=1 conv=notrunc

log_pass "A misplaced vdev label is not taken for a pool member."
