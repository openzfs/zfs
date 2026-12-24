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
. $STF_SUITE/tests/functional/cli_root/zpool_initialize/zpool_initialize.kshlib
. $STF_SUITE/tests/functional/cli_root/zpool_trim/zpool_trim.kshlib

#
# DESCRIPTION:
#	A raidz expansion stops the initializing and TRIM of the children
#	of the raidz vdev, but leaves them active, so that they resume once
#	the expansion completes.  The restart must not race with the reopen
#	of the vdev at the end of the expansion, which makes the children
#	look unwritable for a moment, or they never resume.
#
# STRATEGY:
#	1. Create a raidz1 pool and write some data, so that the reflow
#	   has something to copy.
#	2. Start initializing one child, kept active by delayed writes,
#	   and a rate limited TRIM of the other two.
#	3. Attach a disk and remove the delay.
#	4. Wait for the expansion to complete.
#	5. Verify that the initializing and the TRIM of the original
#	   children complete.
#

typeset -r devs=4
typeset -r dev_size_mb=512

typeset -a disks

function cleanup
{
	zinject -c all
	poolexists "$TESTPOOL" && log_must_busy zpool destroy "$TESTPOOL"

	for i in {1..$devs}; do
		log_must rm -f "$TEST_BASE_DIR/dev-$i"
	done
}

#
# Wait for a line of 'zpool status' for each of the given disks to match
# the given pattern.
#
function wait_status # flag pattern disk...
{
	typeset flag=$1
	typeset pattern=$2
	shift 2

	typeset -i waited=0
	while ((waited < 300)); do
		typeset disk
		typeset -i done=0
		for disk in "$@"; do
			zpool status $flag $TESTPOOL | grep "$disk " | \
			    grep -q "$pattern" && ((done += 1))
		done
		((done == $#)) && return 0
		sleep 1
		((waited += 1))
	done
	zpool status $flag $TESTPOOL
	return 1
}

log_onexit cleanup

for i in {1..$devs}; do
	device=$TEST_BASE_DIR/dev-$i
	log_must truncate -s ${dev_size_mb}M $device
	disks[$i]=$device
done

log_must zpool create -f -o cachefile=none $TESTPOOL raidz1 ${disks[1..3]}
log_must file_write -o create -f /$TESTPOOL/file -b 1048576 -c 128 -d R
log_must zpool sync $TESTPOOL

log_must zinject -D 100:16 -d ${disks[1]} -T write $TESTPOOL
log_must zpool initialize $TESTPOOL ${disks[1]}
log_must zpool trim -r 32M $TESTPOOL ${disks[2..3]}

#
# Neither can complete in the meantime, unless the system is very slow.
# That would not fail the test, only make it check less.
#
[[ -z "$(initialize_progress $TESTPOOL ${disks[1]})" ]] && \
    log_fail "Initializing did not start"
[[ -z "$(trim_progress $TESTPOOL ${disks[2]})" ]] && \
    log_fail "Trimming did not start"
initialize_prog_line $TESTPOOL ${disks[1]} | grep -q completed && \
    log_note "Initializing completed before the attach"
trim_prog_line $TESTPOOL ${disks[2]} | grep -q completed && \
    log_note "Trimming completed before the attach"

log_must zpool attach $TESTPOOL raidz1-0 ${disks[4]}
log_must zinject -c all
log_must zpool wait -t raidz_expand $TESTPOOL

wait_status -i "initialized, completed" ${disks[1]} || \
    log_fail "Initializing did not resume after the expansion"
wait_status -t "trimmed, completed" ${disks[2..3]} || \
    log_fail "Trimming did not resume after the expansion"

is_pool_scrubbing $TESTPOOL && wait_scrubbed $TESTPOOL
verify_pool $TESTPOOL

log_pass "Initializing and trimming resume after a raidz expansion."
