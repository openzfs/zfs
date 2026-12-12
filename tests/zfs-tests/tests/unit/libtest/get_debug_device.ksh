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

# DESCRIPTION:
# get_debug_device() returns the scsi_debug disk's name only once that disk
# is a block device, and never returns the placeholders lsscsi prints while
# the disk is still being registered.
#
# STRATEGY:
# 1. Replace lsscsi and sleep with shell functions, and point DEV_RDSKDIR at
#    a scratch directory, so that no scsi_debug device is needed.
# 2. Check the result for no scsi_debug disk, a disk that lsscsi shows as
#    "-" or "unexpected scan_for_first error", a disk with no block device,
#    and a disk whose block device exists.

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/include/blkdev.shlib

verify_runnable "global"

typeset WORKDIR=$(mktemp -d $TEST_BASE_DIR/get_debug_device.XXXXXX)
typeset LSSCSI_DEV

function cleanup
{
	unset -f lsscsi sleep
	[[ -d $WORKDIR ]] && rm -rf $WORKDIR
}

log_assert "get_debug_device returns a name only for a block device"
log_onexit cleanup

DEV_RDSKDIR=$WORKDIR

# One scsi_debug line in the format of lsscsi, or none for an empty
# $LSSCSI_DEV.
function lsscsi
{
	echo "[0:0:0:0]    disk    QEMU     QEMU HARDDISK    2.5+  /dev/sda"
	[[ -n $LSSCSI_DEV ]] && \
	    echo "[1:0:0:0]    disk    Linux    scsi_debug       0191  $LSSCSI_DEV"
	return 0
}

# Don't wait out get_debug_device's retries.
function sleep
{
	return 0
}

# check_result <lsscsi field> <expected name> <description>
function check_result
{
	typeset got

	LSSCSI_DEV=$1
	got=$(get_debug_device)
	[[ $got == "$2" ]] || \
	    log_fail "$3: got '$got', expected '$2'"
	log_note "$3: '$got'"
}

log_must mknod $WORKDIR/sdzz b 7 0

check_result "" "" "no scsi_debug disk"
check_result "-" "" "disk not registered yet"
check_result "unexpected scan_for_first error" "" "disk with empty block/"
check_result "/dev/sdyy" "" "disk without a block device"
check_result "/dev/sdzz" "sdzz" "disk with a block device"

log_pass "get_debug_device returns a name only for a block device"
