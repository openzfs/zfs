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
#	zfs receive -K of a replication stream clones what a later
#	snapshot brings from what an earlier snapshot of the same
#	stream added to the table.  Each snapshot's receive adds its
#	entries once dmu_recv_end() has taken the snapshot, so the
#	next snapshot's pass finds them.  In scope dups snapshot 1's
#	entries are its groups.  In scope all they are every block it
#	wrote, so snapshot 2 clones a block that snapshot 1 held only
#	once.
#
# STRATEGY:
#	1. Scope dups.  src@1 holds a file and a byte copy, and src@2
#	   adds two more byte copies.  zfs receive -K of zfs send -R
#	   src@2 clones every block of both new copies from the
#	   table, and the data matches.
#	2. Scope all.  src@1 holds a file alone, and src@2 adds two
#	   byte copies.  The same receive clones every block of both
#	   copies from the table.
#	3. Without the table neither second pass would clone a block:
#	   its own stream has only the copies, and -k alone clones
#	   them onto each other, not onto the snapshot.
#

verify_runnable "global"

typeset stream=$TEST_BASE_DIR/cd_rstream.$$

function cleanup
{
	rm -f $stream
	clonedup_cleanup
}

# Receive -R src@2 into dst and check what the second pass cloned.
function rstream_check # table pair
{
	typeset -i t0
	typeset blocks

	clonedup_pool_create -o clonedup_table=$1
	log_must zfs create $TESTPOOL/src
	clonedup_write /$TESTPOOL/src/a
	if [[ $2 == pair ]]; then
		clonedup_dup /$TESTPOOL/src/a /$TESTPOOL/src/a2
	fi
	clonedup_sync
	log_must zfs snapshot $TESTPOOL/src@1
	clonedup_dup /$TESTPOOL/src/a /$TESTPOOL/src/a3
	clonedup_dup /$TESTPOOL/src/a /$TESTPOOL/src/a4
	clonedup_sync
	log_must zfs snapshot $TESTPOOL/src@2
	log_must eval "zfs send -R $TESTPOOL/src@2 > $stream"

	t0=$(clonedup_kstat recv_table_clones)
	log_must eval "zfs recv -K $TESTPOOL/dst < $stream"
	clonedup_sync
	clonedup_kstat_is recv_table_clones $((t0 + 2 * CD_BLOCKS))
	blocks="$(clonedup_all_blocks)"
	clonedup_check_shared $TESTPOOL/dst a $TESTPOOL/dst a3 \
	    "$blocks"
	clonedup_check_shared $TESTPOOL/dst a $TESTPOOL/dst a4 \
	    "$blocks"
	log_must cmp /$TESTPOOL/src/a3 /$TESTPOOL/dst/a3
	log_must cmp /$TESTPOOL/src/a4 /$TESTPOOL/dst/a4
	clonedup_leakcheck
	log_must destroy_pool $TESTPOOL
}

log_assert "zfs receive -K of an -R stream clones from earlier" \
    "snapshots"
log_onexit cleanup

rstream_check on pair
rstream_check all single

log_pass "zfs receive -K of an -R stream clones from earlier" \
    "snapshots"
