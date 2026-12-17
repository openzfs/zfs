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
# Copyright (c) 2026, Patrick Domack. All rights reserved.
#

. $STF_SUITE/tests/functional/clonedup/clonedup.kshlib

#
# DESCRIPTION:
#	The scrub that a RAIDZ expansion starts when it completes
#	cancels a clonedup run, as a scrub request does.
#	canceled_runs counts the run, last_clonedup_txg does not
#	move, the scrub runs to the end, and the next run finishes
#	the work.
#
# STRATEGY:
#	1. Create a raidz1 pool of three file vdevs, and write a file
#	   and a byte copy of it.
#	2. Hold scans with zfs_scan_suspend_progress, start a run and
#	   pause it.
#	3. Attach a fourth file vdev to the raidz vdev and wait for
#	   the expansion.  The scrub must take the scan record within
#	   a minute, and canceled_runs must count the run.
#	4. Release the scans.  The scrub must finish, and a new run
#	   must share every block.
#

verify_runnable "global"

typeset dir=$TEST_BASE_DIR/clonedup_raidz_expand
typeset -a vdevs=($dir.0 $dir.1 $dir.2)
typeset extra=$dir.3

function cleanup
{
	clonedup_cleanup
	rm -f ${vdevs[@]} $extra
	log_must restore_tunable SCRUB_AFTER_EXPAND
}

# zpool wait returns once the expansion ends, and the sync task that
# ends it sets up the scrub after it wakes the waiters.  Wait up to a
# minute for the scrub to take the scan record.
function wait_scrub
{
	typeset state
	typeset -i i

	for ((i = 0; i < 600; i++)); do
		state=$(scan_func_state)
		[[ $state == "SCRUB SCANNING" ]] && return 0
		sleep 0.1
	done
	log_fail "no scrub replaced the run: $state"
}

log_assert "the scrub after a RAIDZ expansion cancels a clonedup run"
log_onexit cleanup
log_must save_tunable SCRUB_AFTER_EXPAND
log_must set_tunable32 SCRUB_AFTER_EXPAND 1

typeset v
for v in ${vdevs[@]} $extra; do
	log_must truncate -s $MINVDEVSIZE $v
done
log_must zpool create -f -o feature@clonedup=enabled \
    -o clonedup_table=$CD_TABLE -O recordsize=128k \
    -O compression=off $TESTPOOL raidz1 ${vdevs[@]}
clonedup_write /$TESTPOOL/a
clonedup_dup /$TESTPOOL/a /$TESTPOOL/b
clonedup_sync

clonedup_hold
log_must zpool clonedup $TESTPOOL
clonedup_wait_running
log_must zpool clonedup -p $TESTPOOL
log_must clonedup_is_paused

log_must zpool attach $TESTPOOL raidz1-0 $extra
log_must zpool wait -t raidz_expand $TESTPOOL
wait_scrub
clonedup_kstat_is canceled_runs 1
log_must [ $(clonedup_last_txg) -eq 0 ]

clonedup_release
log_must zpool wait -t scrub $TESTPOOL
log_must [ "$(scan_func_state)" = "SCRUB FINISHED" ]

clonedup_run
clonedup_check_shared $TESTPOOL a $TESTPOOL b "$(clonedup_all_blocks)"
clonedup_leakcheck

log_pass "the scrub after a RAIDZ expansion cancels a clonedup run"
