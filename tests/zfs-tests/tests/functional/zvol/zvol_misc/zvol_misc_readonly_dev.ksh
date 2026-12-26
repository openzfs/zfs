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

#
# DESCRIPTION:
#	A volume's data can't be changed through a file descriptor that was
#	opened read-only, or while the volume is read-only.
#
# STRATEGY:
#	For volmode=geom and volmode=dev:
#	1. Open a volume for writing.  Check that a write and a trim
#	   (DIOCGDELETE) work.
#	2. Set readonly=on.  Check that a write and a trim through the same
#	   descriptor fail with EROFS, and that the data is unchanged.
#	3. Set readonly=off.  Check that a write works again.
#	4. Open the volume read-only.  Check that a trim fails with EPERM,
#	   and that the data is unchanged.
#	5. The same as 4. with the device of a snapshot.
#

verify_runnable "global"

typeset VOL=$TESTPOOL/readonly_dev
typeset DEV=$ZVOL_DEVDIR/$VOL
typeset DATA=$TEST_BASE_DIR/readonly_dev.data
typeset ZERO=$TEST_BASE_DIR/readonly_dev.zero

function cleanup
{
	exec 9<&-
	datasetexists $VOL && destroy_dataset $VOL -r
	rm -f $DATA $ZERO
}

# Write $DATA to, or trim, the first 64 KiB of the device that is open as file
# descriptor 9.  Prints "ok" or the name of the error.
function change # write | trim
{
	python3 -c '
import errno, fcntl, os, struct, sys
DIOCGDELETE = 0x80106488
try:
    if sys.argv[1] == "write":
        os.pwrite(0, open(sys.argv[2], "rb").read(), 0)
    else:
        fcntl.ioctl(0, DIOCGDELETE, struct.pack("qq", 0, 65536))
    print("ok")
except OSError as e:
    print(errno.errorcode[e.errno])
' $1 $DATA <&9
}

function check_change # write | trim, expected result, expected content
{
	typeset got=$(change $1)

	[[ $got == $2 ]] || log_fail "$DEV: $1: $got, expected $2"
	log_must eval "dd if=$DEV bs=64k count=1 | cmp - $3"
}

log_onexit cleanup

log_assert "Read-only volumes and file descriptors can't be written or trimmed"

log_must dd if=/dev/zero of=$ZERO bs=64k count=1

for mode in geom dev; do
	DEV=$ZVOL_DEVDIR/$VOL
	log_must zfs create -V 16M -o volmode=$mode $VOL
	block_device_wait $DEV
	log_must dd if=/dev/urandom of=$DATA bs=64k count=1

	exec 9<>$DEV
	check_change write ok $DATA
	check_change trim ok $ZERO
	check_change write ok $DATA

	log_must zfs set readonly=on $VOL
	check_change trim EROFS $DATA
	log_must cp $DATA $DATA.old
	log_must dd if=/dev/urandom of=$DATA bs=64k count=1
	check_change write EROFS $DATA.old

	log_must zfs set readonly=off $VOL
	check_change write ok $DATA
	exec 9<&-

	exec 9<$DEV
	check_change trim EPERM $DATA
	exec 9<&-

	log_must zfs set snapdev=visible $VOL
	log_must zfs snapshot $VOL@snap
	DEV=$DEV@snap
	block_device_wait $DEV
	exec 9<$DEV
	check_change trim EPERM $DATA
	exec 9<&-

	log_must_busy zfs destroy -r $VOL
	log_must rm $DATA.old
done

log_pass "Read-only volumes and file descriptors can't be written or trimmed"
