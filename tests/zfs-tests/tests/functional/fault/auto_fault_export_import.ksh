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
# Copyright (c) 2026 by the OpenZFS project.  All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/fault/fault.cfg

#
# DESCRIPTION:
#	The ZED doesn't fault a device of a pool's new import for I/O
#	errors from before the pool was exported.
#
# STRATEGY:
#	1. Create a mirrored pool and write a file to it
#	2. Inject read errors on one side until the ZED arms its timer to
#	   diagnose the device
#	3. Read more, stop the injection, then export and import the pool
#	   before the timer fires
#	4. Inject a few read errors on the new import, fewer than it takes to
#	   diagnose the device
#	5. Wait past the timer and check that the device is still online
#

verify_runnable "global"

typeset OTHER_FILE=$TEST_BASE_DIR/file-2
typeset TESTFILE=/$TESTPOOL/$TESTFS/testfile

function cleanup
{
	log_must zinject -c all
	destroy_pool $TESTPOOL
	rm -f $FAULT_FILE $OTHER_FILE
}

function zed_count # pattern
{
	grep -c "$1" $ZED_LOG
}

log_assert "The ZED doesn't fault a device for errors from before an import"
log_onexit cleanup

zed_events_drain

# 1. Create a mirrored pool and write a file to it
log_must truncate -s $MINVDEVSIZE $FAULT_FILE $OTHER_FILE
log_must zpool create -f $TESTPOOL mirror $FAULT_FILE $OTHER_FILE
log_must zfs create -o primarycache=none -o recordsize=16k \
    -o compression=off $TESTPOOL/$TESTFS
log_must file_write -o create -f $TESTFILE -b 1048576 -c 64 -d R
log_must zpool sync $TESTPOOL

# 2. Inject read errors until the ZED arms its timer
typeset -i timers solved
timers=$(zed_count "Diagnosis Engine: installing timer")
solved=$(zed_count "Diagnosis Engine: case solved")
log_must zinject -d $FAULT_FILE -e io -T read $TESTPOOL
typeset -i i=0
while (( $(zed_count "Diagnosis Engine: installing timer") <= timers )); do
	(( i < 94 )) || log_fail "ZED didn't arm its timer"
	if (( i < 64 )); then
		log_must dd if=$TESTFILE of=/dev/null bs=1M count=1 skip=$i
	else
		sleep 1
	fi
	(( i++ ))
done

# 3. Export and import the pool before the timer fires.  More read errors
# first keep the ZED busy, so that it is likely to get to the export's event
# after the import.
log_must dd if=$TESTFILE of=/dev/null bs=1M count=16 skip=$i
typeset -i purges resets closes
purges=$(zed_count "purging orphaned cases from pool_export")
resets=$(zed_count "resetting case")
closes=$(zed_count "closing case, last ereport")
log_must zinject -c all
log_must zpool export $TESTPOOL
log_must zpool import -d $TEST_BASE_DIR $TESTPOOL

# 4. Read errors on the new import mustn't add to those from before it.
# The ZED has handled every earlier ereport once it has handled the export.
i=0
while (( $(zed_count "purging orphaned cases from pool_export") == purges ))
do
	(( i++ < 30 )) || log_fail "ZED didn't handle the export"
	sleep 1
done
typeset -i ios j
ios=$(zed_count "error event 'ereport.fs.zfs.io'")
i=0
while (( $(zed_count "error event 'ereport.fs.zfs.io'") == ios )); do
	(( i < 32 )) || log_fail "no read errors on the new import"
	log_must zinject -d $FAULT_FILE -e io -T read $TESTPOOL
	log_must dd if=$TESTFILE of=/dev/null bs=16k count=1 skip=$i
	log_must zinject -c all
	(( i++ ))
	j=0
	while (( $(zed_count "error event 'ereport.fs.zfs.io'") == ios &&
	    j++ < 10 )); do
		sleep 0.5
	done
done
log_note "$(( $(zed_count "error event 'ereport.fs.zfs.io'") - ios ))" \
    "read errors on the new import"

# 5. Wait past the timer (15 s) and check the device
sleep 20
log_must check_vdev_state $TESTPOOL $FAULT_FILE "ONLINE"
log_must check_state $TESTPOOL "" "ONLINE"
(( $(zed_count "Diagnosis Engine: case solved") == solved )) || \
    log_fail "ZED diagnosed the device"
log_note "ZED reset $(( $(zed_count "resetting case") - resets )) and" \
    "closed $(( $(zed_count "closing case, last ereport") - closes ))" \
    "cases from before the import"

log_pass "The ZED doesn't fault a device for errors from before an import"
