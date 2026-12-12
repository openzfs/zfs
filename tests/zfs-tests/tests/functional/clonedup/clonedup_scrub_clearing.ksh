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
#	A sorted scrub canceled while it issues its queued reads
#	leaves the scan's in-memory clearing flag set.  The next scan
#	must not inherit it.  A legacy scrub and a clonedup run do not
#	sort, and each must finish after such a cancel.
#
# STRATEGY:
#	1. Write a pair of duplicate files and enough other blocks to
#	   keep a scrub's queue busy for minutes.
#	2. Allow one scrub read in flight per vdev and delay every
#	   read, so each txg issues a few reads and the queue does not
#	   empty.
#	3. Start a scrub and wait for its walk to end.  From then on
#	   each txg checkpoints and sets the flag.  Cancel the scrub,
#	   then drop the delay and the limit.
#	4. Start a legacy scrub.  It must finish within a deadline; on
#	   a timeout stop it and record the failure.
#	5. Repeat step 3, then start a clonedup run.  It must finish
#	   within a deadline; on a timeout stop it and record the
#	   failure.  The pair shares its blocks.
#

verify_runnable "global"

typeset failed=""

function cleanup
{
	zinject -c all >/dev/null 2>&1
	log_must restore_tunable SCAN_VDEV_LIMIT
	log_must restore_tunable SCAN_LEGACY
	clonedup_cleanup
}

# Cancel a sorted scrub after its walk, while its queue still holds
# reads to issue.
function cancel_issuing_scrub
{
	typeset pat="scan complete for $TESTPOOL txg"
	typeset n=$(clonedup_dbgmsg_mark)
	typeset d

	log_must set_tunable64 SCAN_VDEV_LIMIT 1
	for d in $(clonedup_disks); do
		log_must zinject -d $d -D 200:1 -T read $TESTPOOL
	done
	log_must zpool scrub $TESTPOOL
	clonedup_wait_dbgmsg "$pat" $n 120
	log_must zpool scrub -s $TESTPOOL
	log_must is_pool_scrub_stopped $TESTPOOL
	log_must zinject -c all
	log_must set_tunable64 SCAN_VDEV_LIMIT $vdev_limit
}

# Wait up to secs for the scan on record to end.  One still scanning
# then is stopped with the given command and recorded as a failure,
# and so is one that ends in any state but FINISHED.
function wait_scan_end # secs what cmd...
{
	typeset -i i secs=$1
	typeset what=$2 state

	shift 2
	for ((i = 0; i < secs * 10; i++)); do
		state=$(scan_func_state)
		[[ $state == *SCANNING ]] || break
		sleep 0.1
	done
	log_note "$what after a canceled sorted scrub: $state"
	if [[ $state == *SCANNING ]]; then
		log_must "$@"
		failed="$failed; $what ran past $secs seconds"
	elif [[ $state != *FINISHED ]]; then
		failed="$failed; $what ended $state"
	fi
}

log_assert "a scan that does not sort finishes after a canceled" \
    "sorted scrub"
log_onexit cleanup
log_must save_tunable SCAN_VDEV_LIMIT
log_must save_tunable SCAN_LEGACY
typeset vdev_limit=$(get_tunable SCAN_VDEV_LIMIT)
typeset legacy=$(get_tunable SCAN_LEGACY)

clonedup_pool_create
clonedup_write /$TESTPOOL/a
clonedup_dup /$TESTPOOL/a /$TESTPOOL/b
clonedup_write /$TESTPOOL/fill 256
clonedup_sync

cancel_issuing_scrub
log_must set_tunable32 SCAN_LEGACY 1
log_must zpool scrub $TESTPOOL
wait_scan_end 120 "a legacy scrub" zpool scrub -s $TESTPOOL
log_must set_tunable32 SCAN_LEGACY $legacy

cancel_issuing_scrub
log_must zpool clonedup $TESTPOOL
wait_scan_end 120 "a clonedup run" zpool clonedup -s $TESTPOOL

[[ -z $failed ]] ||
    log_fail "a scan stalled after a canceled sorted scrub$failed"

clonedup_check_shared $TESTPOOL a $TESTPOOL b "$(clonedup_all_blocks)"
clonedup_leakcheck

log_pass "a scan that does not sort finishes after a canceled" \
    "sorted scrub"
