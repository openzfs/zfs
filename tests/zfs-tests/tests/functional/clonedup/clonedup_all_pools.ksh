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
#	zpool clonedup -a runs on every imported pool, and -p -a and
#	-s -a pause and stop the run of every pool.
#
# STRATEGY:
#	1. -a acts on every pool, so the test needs the system to have
#	   no other pool.  Create the test pool and a second pool on a
#	   file vdev, and write a file and a byte copy in each.
#	2. zpool clonedup -w -a.  Both pairs share every block, and
#	   both pools' last_clonedup_txg moves.
#	3. Hold the scans and start a -f run on both with -a.  -p -a
#	   pauses both runs, and -s -a cancels both.
#

verify_runnable "global"

typeset vdev=$TEST_BASE_DIR/clonedup_all_pools.v

function cleanup
{
	clonedup_cleanup
	poolexists $TESTPOOL1 && destroy_pool $TESTPOOL1
	rm -f $vdev
}

# Fail unless zpool status of both pools matches pattern.
function ap_status # pattern
{
	typeset p

	for p in $TESTPOOL $TESTPOOL1; do
		log_must eval "zpool status $p | grep -q '$1'"
	done
}

# Wait up to 60 seconds for a run to show in progress on both pools.
function ap_wait_running
{
	typeset p
	typeset -i i

	for p in $TESTPOOL $TESTPOOL1; do
		for ((i = 0; i < 600; i++)); do
			zpool status $p |
			    grep -q 'clonedup.* in progress' && break
			sleep 0.1
		done
	done
	ap_status 'clonedup.* in progress'
}

log_assert "zpool clonedup -a, -p -a and -s -a act on every pool"
log_onexit cleanup

typeset others=$(zpool list -Ho name)
[[ -z $others ]] ||
    log_unsupported "other pools are imported:" $others

typeset all="$(clonedup_all_blocks)"
typeset p

clonedup_pool_create
log_must truncate -s $MINVDEVSIZE $vdev
log_must zpool create -f -o feature@clonedup=enabled \
    -o clonedup_table=$CD_TABLE -O recordsize=128k \
    -O compression=off $TESTPOOL1 $vdev
for p in $TESTPOOL $TESTPOOL1; do
	clonedup_write /$p/a
	clonedup_dup /$p/a /$p/b
done
log_must sync
log_must zpool sync $TESTPOOL $TESTPOOL1

log_must zpool clonedup -w -a
for p in $TESTPOOL $TESTPOOL1; do
	clonedup_check_shared $p a $p b "$all"
	log_must cmp /$p/a /$p/b
	typeset txg=$(zpool get -Hpo value last_clonedup_txg $p)
	log_must [ $txg -gt 0 ]
done
ap_status 'clonedup completed'

clonedup_hold
log_must zpool clonedup -f -a
ap_wait_running
log_must zpool clonedup -p -a
ap_status 'clonedup paused'
log_must zpool clonedup -s -a
ap_status 'clonedup canceled'
clonedup_release

log_pass "zpool clonedup -a, -p -a and -s -a act on every pool"
