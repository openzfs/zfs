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
#	A sequential rebuild cancels a clonedup run, running or
#	paused, when it starts, as a resilver does.  canceled_runs
#	counts each run, last_clonedup_txg stays where it was, and the
#	next run finishes the work.
#
# STRATEGY:
#	1. Hold scans with zfs_scan_suspend_progress, which holds the
#	   rebuild too, and start a run.
#	2. Attach a disk with a sequential rebuild.  The run must end,
#	   canceled, within a deadline.
#	3. Release the rebuild, wait for it and run clonedup.
#	4. Repeat with a paused run on new data.
#

verify_runnable "global"

function cleanup
{
	log_must restore_tunable REBUILD_SCRUB_ENABLED
	clonedup_cleanup
}

# Wait up to a minute for the rebuild to cancel a run.
function wait_canceled # running|paused
{
	typeset state
	typeset -i i

	for ((i = 0; i < 600; i++)); do
		state=$(scan_func_state)
		[[ $state == "CLONEDUP CANCELED" ]] && return 0
		sleep 0.1
	done
	log_fail "a sequential rebuild left a $1 run: $state"
}

log_assert "a sequential rebuild cancels a clonedup run"
log_onexit cleanup
log_must save_tunable REBUILD_SCRUB_ENABLED
log_must set_tunable32 REBUILD_SCRUB_ENABLED 0

typeset -a disks=($(clonedup_disks))
(( ${#disks[@]} >= 2 )) || log_unsupported "needs two disks"

log_must zpool create -f -o clonedup_table=$CD_TABLE \
    -o feature@clonedup=enabled \
    -O compression=off $TESTPOOL ${disks[0]}

typeset -i n=0
typeset last state
for state in running paused; do
	clonedup_write /$TESTPOOL/$state
	clonedup_dup /$TESTPOOL/$state /$TESTPOOL/$state.dup
	clonedup_sync
	last=$(clonedup_last_txg)

	clonedup_hold
	log_must zpool clonedup $TESTPOOL
	clonedup_wait_running
	if [[ $state == paused ]]; then
		log_must zpool clonedup -p $TESTPOOL
		log_must clonedup_is_paused
	fi
	log_must zpool attach -s $TESTPOOL ${disks[0]} ${disks[1]}
	wait_canceled $state
	(( n += 1 ))
	clonedup_kstat_is canceled_runs $n
	log_must [ "$(clonedup_last_txg)" = "$last" ]

	clonedup_release
	log_must zpool wait -t resilver $TESTPOOL
	clonedup_run
	clonedup_check_shared $TESTPOOL $state $TESTPOOL $state.dup \
	    "$(clonedup_all_blocks)"
	log_must zpool detach $TESTPOOL ${disks[1]}
done
clonedup_leakcheck

log_pass "a sequential rebuild cancels a clonedup run"
