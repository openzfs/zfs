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
#	A pool suspends if its only disk fails every write but still answers
#	probes, so that nothing faults the disk.  The pool resumes when the
#	disk works again.
#
# STRATEGY:
#	Lower the time after which a failing write suspends the pool.  Then,
#	for failmode=wait and failmode=continue:
#	1. Create a pool on a file vdev, write a file and sync it.
#	2. Make every write to the vdev fail, except the writes of probes.
#	3. Write another file.  The pool must suspend.
#	4. Run "zpool clear" while the writes still fail.  The pool must
#	   suspend again.
#	5. Let the writes succeed and run "zpool clear".  The pool must
#	   resume and sync, and both files must be intact after an export
#	   and import.
#

verify_runnable "global"

VDEV=$TEST_BASE_DIR/write_errors_suspend_vdev
SRC=$TEST_BASE_DIR/write_errors_suspend_src

#
# If the pool is wedged, this hangs, and so does the test.
#
function cleanup
{
	restore_tunable ZIO_REEXECUTE_MAX_MS
	zinject -c all
	if poolexists $TESTPOOL; then
		zpool clear $TESTPOOL
		destroy_pool $TESTPOOL
	fi
	rm -f $VDEV $SRC
}

function resumed_since # count
{
	(($(kstat_pool $TESTPOOL misc.pool_resumed) > $1))
}

function verify_files
{
	log_must cmp $SRC /$TESTPOOL/before
	log_must cmp $SRC /$TESTPOOL/after
}

log_assert "A pool whose disk fails writes but answers probes suspends"
log_onexit cleanup

log_must save_tunable ZIO_REEXECUTE_MAX_MS
log_must set_tunable32 ZIO_REEXECUTE_MAX_MS 3000
log_must dd if=/dev/urandom of=$SRC bs=128k count=8

for mode in wait continue; do
	log_note "failmode=$mode"
	log_must truncate -s $MINVDEVSIZE $VDEV
	log_must zpool create -f -o failmode=$mode $TESTPOOL $VDEV
	log_must cp $SRC /$TESTPOOL/before
	log_must zpool sync $TESTPOOL

	log_must zinject -d $VDEV -e io -T write $TESTPOOL
	log_must cp $SRC /$TESTPOOL/after
	wait_for 60 is_pool_suspended $TESTPOOL || \
	    log_fail "pool did not suspend"

	#
	# The writes still fail, so the pool must resume and suspend again.
	# "zpool clear" can't log its command in the pool history until the
	# pool stays resumed, so run it in the background.
	#
	typeset -i resumed=$(kstat_pool $TESTPOOL misc.pool_resumed)
	zpool clear $TESTPOOL &
	typeset pid=$!
	wait_for 60 resumed_since $resumed || log_fail "pool did not resume"
	wait_for 60 is_pool_suspended $TESTPOOL || \
	    log_fail "pool did not suspend again"

	log_must zinject -c all
	log_must zpool clear $TESTPOOL
	wait $pid || log_fail "first zpool clear failed"
	log_must zpool sync $TESTPOOL
	is_pool_suspended $TESTPOOL && log_fail "pool did not resume"
	verify_files

	log_must zpool export $TESTPOOL
	log_must zpool import -d $TEST_BASE_DIR $TESTPOOL
	verify_files
	log_must destroy_pool $TESTPOOL
	log_must rm -f $VDEV
done

log_pass "A pool whose disk fails writes but answers probes suspends"
