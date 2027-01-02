#! /bin/ksh -p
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

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/fault/fault.cfg
. $STF_SUITE/tests/functional/removal/removal.kshlib

#
# DESCRIPTION:
#	A disk that dropped off the bus and that ZED brings back online while
#	its mirror is being removed isn't copied from.
#
# STRATEGY:
#	1. Create a mirror of a scsi_debug disk and a file, and write a file.
#	2. Add a vdev, take the disk off the bus and write another file.
#	3. Start removing the degraded mirror, and hold the copy.
#	4. Put the disk back and wait for ZED to bring it online, with its
#	   resilver held.
#	5. Let the removal finish.
#	6. Check the files, scrub, and check the pool with zdb.
#

verify_runnable "both"
verify_inject_points

function cleanup
{
	stale_child_cleanup
	unload_scsi_debug
}

function wait_for_state # disk state
{
	typeset -i i

	for ((i = 0; i < 60; i++)); do
		check_vdev_state $TESTPOOL $1 "$2" && return 0
		sleep 1
	done
	zpool status $TESTPOOL
	log_fail "$1 is not $2 after a minute"
}

log_assert "A disk that ZED brings back during a removal isn't copied from"
log_onexit cleanup

load_scsi_debug $SDSIZE $SDHOSTS $SDTGTS $SDLUNS '512b'
SDDEVICE=$(get_debug_device)
SDDEVICE_ID=$(get_persistent_disk_name $SDDEVICE)
host=$(get_scsi_host $SDDEVICE)

log_must mkdir -p $STALE_DIR
log_must truncate -s 512M $STALE_DIR/b $STALE_DIR/c
log_must zpool create -f -O compression=off $TESTPOOL \
    mirror $SDDEVICE_ID $STALE_DIR/b
STALE_VDEV=mirror-0
STALE_FILE=$(get_prop mountpoint $TESTPOOL)
log_must dd if=/dev/urandom of=$STALE_FILE/old bs=1M count=32
sync_pool $TESTPOOL
STALE_OLD=$(xxh128digest $STALE_FILE/old)
stale_child_add mirror

remove_disk $SDDEVICE
wait_for_state $SDDEVICE_ID "REMOVED"
stale_child_write

stale_child_remove
insert_disk $SDDEVICE $host
wait_for_state $SDDEVICE_ID "ONLINE"
log_must is_pool_removing $TESTPOOL

stale_child_finish_removal
stale_child_check mirror

log_pass "A disk that ZED brings back during a removal isn't copied from"
