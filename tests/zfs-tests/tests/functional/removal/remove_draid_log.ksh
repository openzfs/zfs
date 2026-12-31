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

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
#	Removing a draid log vdev removes its distributed spares, and only
#	those.
#
# STRATEGY:
#	1. Create a pool with a draid vdev with one distributed spare.
#	2. Add a draid log vdev with two distributed spares (zpool(8) can't
#	   add a draid log, so use draid_log_add), write sync data, and remove
#	   the log vdev.
#	3. Verify that both of the log's spares are gone and the data draid's
#	   spare remains, both before and after an export and import.
#	4. Replace a data disk with the remaining distributed spare to verify
#	   it is still usable.
#	5. While that spare is actively in use, add and remove another draid
#	   log vdev, verifying the new log's spare is removed without
#	   disturbing the active spare (before and after export/import).
#	6. Create a pool with no other spares, add and remove a draid log vdev
#	   with two distributed spares, and verify the pool cleanly returns to
#	   having no spares before and after export/import.
#

verify_runnable "global"

function cleanup
{
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	rm -f $TEST_BASE_DIR/draid_log_vdev.*
}

function check_spares_case1
{
	typeset when=$1

	log_must check_hotspare_state $TESTPOOL draid1-0-0 "AVAIL"
	log_mustnot eval "zpool status $TESTPOOL | grep -qw draid1-1-0"
	log_mustnot eval "zpool status $TESTPOOL | grep -qw draid1-1-1"
	log_note "spares are correct $when"
}

function check_spares_case2
{
	typeset when=$1

	log_must check_vdev_state $TESTPOOL draid1-0-0 "ONLINE"
	log_must check_hotspare_state $TESTPOOL draid1-0-0 "INUSE"
	log_mustnot eval "zpool status $TESTPOOL | grep -qw draid1-2-0"
	log_note "active spare preserved and log spare removed $when"
}

function check_no_spares
{
	typeset when=$1

	log_mustnot eval "zpool status $TESTPOOL | grep -qw spares"
	log_mustnot eval "zpool status $TESTPOOL | grep -qw draid1-1-0"
	log_mustnot eval "zpool status $TESTPOOL | grep -qw draid1-1-1"
	log_note "no spares remain $when"
}

log_assert "Removing a draid log vdev removes its distributed spares"
log_onexit cleanup

typeset -a vdevs
typeset -i i=0
while ((i < 9)); do
	vdevs[$i]=$TEST_BASE_DIR/draid_log_vdev.$i
	log_must truncate -s $MINVDEVSIZE ${vdevs[$i]}
	((i += 1))
done

# Case 1: draid data vdev + draid log vdev with multiple distributed spares.
log_must zpool create -f $TESTPOOL draid1:2d:1s \
    ${vdevs[0]} ${vdevs[1]} ${vdevs[2]} ${vdevs[3]}
log_must draid_log_add $TESTPOOL 1 2 2 \
    ${vdevs[4]} ${vdevs[5]} ${vdevs[6]} ${vdevs[7]} ${vdevs[8]}
log_must check_hotspare_state $TESTPOOL draid1-0-0 "AVAIL"
log_must check_hotspare_state $TESTPOOL draid1-1-0 "AVAIL"
log_must check_hotspare_state $TESTPOOL draid1-1-1 "AVAIL"

# Put some log blocks on the log vdev before removing it.
log_must zfs create -o sync=always $TESTPOOL/$TESTFS
log_must dd if=/dev/urandom of=/$TESTPOOL/$TESTFS/file bs=128k count=16 \
    conv=fdatasync,fsync

log_must zpool remove $TESTPOOL draid1:2d:5c:2s-1
log_must zpool wait -t remove $TESTPOOL
log_mustnot eval "zpool status $TESTPOOL | grep -q 'draid1:2d:5c:2s-1'"
check_spares_case1 "after the removal"

log_must zpool export $TESTPOOL
log_must zpool import -d $TEST_BASE_DIR $TESTPOOL
check_spares_case1 "after an import"

log_must zpool replace -w $TESTPOOL ${vdevs[0]} draid1-0-0
log_must check_vdev_state $TESTPOOL draid1-0-0 "ONLINE"
log_must check_hotspare_state $TESTPOOL draid1-0-0 "INUSE"

# Case 2: add and remove another draid log while draid1-0-0 is actively INUSE.
log_must draid_log_add $TESTPOOL 1 2 1 \
    ${vdevs[4]} ${vdevs[5]} ${vdevs[6]} ${vdevs[7]}
log_must check_hotspare_state $TESTPOOL draid1-2-0 "AVAIL"
log_must dd if=/dev/urandom of=/$TESTPOOL/$TESTFS/file2 bs=128k count=16 \
    conv=fdatasync,fsync

log_must zpool remove $TESTPOOL draid1:2d:4c:1s-2
log_must zpool wait -t remove $TESTPOOL
log_mustnot eval "zpool status $TESTPOOL | grep -q 'draid1:2d:4c:1s-2'"
check_spares_case2 "after the second removal"

log_must zpool export $TESTPOOL
log_must zpool import -d $TEST_BASE_DIR $TESTPOOL
check_spares_case2 "after the second import"

log_must zpool scrub -w $TESTPOOL
log_must check_pool_status $TESTPOOL "errors" "No known data errors"

# Case 3: pool with no other spares transitions cleanly back to zero spares.
destroy_pool $TESTPOOL
log_must zpool create -f $TESTPOOL ${vdevs[0]}
log_must draid_log_add $TESTPOOL 1 2 2 \
    ${vdevs[4]} ${vdevs[5]} ${vdevs[6]} ${vdevs[7]} ${vdevs[8]}
log_must check_hotspare_state $TESTPOOL draid1-1-0 "AVAIL"
log_must check_hotspare_state $TESTPOOL draid1-1-1 "AVAIL"

log_must zfs create -o sync=always $TESTPOOL/$TESTFS
log_must dd if=/dev/urandom of=/$TESTPOOL/$TESTFS/file bs=128k count=16 \
    conv=fdatasync,fsync

log_must zpool remove $TESTPOOL draid1:2d:5c:2s-1
log_must zpool wait -t remove $TESTPOOL
log_mustnot eval "zpool status $TESTPOOL | grep -q 'draid1:2d:5c:2s-1'"
check_no_spares "after removing the only spares"

log_must zpool export $TESTPOOL
log_must zpool import -d $TEST_BASE_DIR $TESTPOOL
check_no_spares "after importing with no spares"

log_must zpool scrub -w $TESTPOOL
log_must check_pool_status $TESTPOOL "errors" "No known data errors"

log_pass "Removing a draid log vdev removes its distributed spares"
