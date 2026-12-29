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

#
# DESCRIPTION:
# On a pool without the async_destroy feature, destroying a filesystem
# or volume, or rolling back a filesystem, frees its intent log, whether
# or not the log was claimed.
#
# STRATEGY:
# 1. Create a pool with feature@async_destroy disabled.
# 2. Create a filesystem and a volume with sync=always, and write to
#    each so that each has an intent log.
# 3. Destroy them, and check with zdb that no space leaked.
# 4. Do the same again, but export and import the pool before
#    destroying them.
# 5. Create a filesystem with sync=always, freeze the pool, then write
#    and clone a file, so that the log holds TX_WRITE and
#    TX_CLONE_RANGE records.
# 6. Export and import the pool without mounting, so that the log is
#    claimed but not replayed.
# 7. Destroy the filesystem, and check with zdb that no space leaked.
# 8. Snapshot a filesystem with sync=always, write to it, roll it back,
#    and check with zdb that no space leaked.
#

verify_runnable "global"

TESTVDEV=$TEST_BASE_DIR/async_destroy_disabled_zil.vdev
ZVOL=$ZVOL_DEVDIR/$TESTPOOL2/vol

function cleanup
{
	poolexists $TESTPOOL2 && destroy_pool $TESTPOOL2
	rm -f $TESTVDEV
	tunable_exists BCLONE_ENABLED && log_must restore_tunable BCLONE_ENABLED
}

function check_no_leaks
{
	log_must test "$(get_pool_prop feature@async_destroy $TESTPOOL2)" = \
	    "disabled"
	log_must_busy zpool export $TESTPOOL2
	log_must zdb -e -p $TEST_BASE_DIR -b $TESTPOOL2
	log_must zpool import -d $TEST_BASE_DIR $TESTPOOL2
}

# An import creates the volume's device asynchronously.
function wait_for_zvol
{
	typeset -i i

	for ((i = 0; i < 30; i++)); do
		block_device_wait $ZVOL
		is_disk_device $ZVOL && return
		sleep 1
	done
	log_fail "$ZVOL did not appear"
}

function create_and_write
{
	log_must zfs create -o sync=always $TESTPOOL2/fs
	log_must zfs create -V 16M -o sync=always $TESTPOOL2/vol
	wait_for_zvol
	log_must dd if=/dev/urandom of=/$TESTPOOL2/fs/file bs=128k count=8
	log_must dd if=/dev/urandom of=$ZVOL bs=128k count=8
}

log_onexit cleanup
log_assert "destroy frees the intent log on a pool without async_destroy"

if tunable_exists BCLONE_ENABLED ; then
	log_must save_tunable BCLONE_ENABLED
	log_must set_tunable32 BCLONE_ENABLED 1
fi

log_must truncate -s $MINVDEVSIZE $TESTVDEV
log_must zpool create -o feature@async_destroy=disabled \
    -o feature@block_cloning=enabled $TESTPOOL2 $TESTVDEV

create_and_write
log_must zfs destroy $TESTPOOL2/fs
destroy_dataset $TESTPOOL2/vol
check_no_leaks

create_and_write
log_must_busy zpool export $TESTPOOL2
log_must zpool import -d $TEST_BASE_DIR $TESTPOOL2
wait_for_zvol
log_must zfs destroy $TESTPOOL2/fs
destroy_dataset $TESTPOOL2/vol
check_no_leaks

log_must zfs create -o sync=always $TESTPOOL2/fs
log_must dd if=/dev/urandom of=/$TESTPOOL2/fs/file1 bs=128k count=8
sync_pool $TESTPOOL2
log_must zpool freeze $TESTPOOL2
log_must dd if=/dev/urandom of=/$TESTPOOL2/fs/file2 bs=128k count=8
log_must clonefile -f /$TESTPOOL2/fs/file1 /$TESTPOOL2/fs/clone1
log_must zfs unmount $TESTPOOL2/fs
log_must zpool export $TESTPOOL2
log_must eval "zdb -e -p $TEST_BASE_DIR -iv $TESTPOOL2/fs |
    grep -q 'TX_CLONE_RANGE *[1-9]'"
log_must zpool import -N -d $TEST_BASE_DIR $TESTPOOL2

log_must zfs destroy $TESTPOOL2/fs
check_no_leaks

log_must zfs create -o sync=always $TESTPOOL2/fs
log_must zfs snapshot $TESTPOOL2/fs@snap
log_must dd if=/dev/urandom of=/$TESTPOOL2/fs/file bs=128k count=8
log_must zfs rollback $TESTPOOL2/fs@snap
check_no_leaks

log_pass "destroy frees the intent log on a pool without async_destroy"
