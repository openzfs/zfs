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
#	The only copies of a stream's blocks on the pool are ones
#	earlier receives of it wrote.  In scope dups, receives with -K
#	clone nothing until a run has recorded the copies as a group.
#	Every copy is snapshot-held, so that run keeps one and
#	redirects the other head's blocks onto it, and the table
#	gains an entry per block.  The next receive with -K then
#	clones every block.
#	In scope all, the first receive records every block it wrote,
#	and the second one clones every block.
#
# STRATEGY:
#	1. Make a stream of a file with no copy in it, and destroy
#	   its source.
#	2. Scope dups.  Receive it with -K into r1 and r2: nothing
#	   is cloned.  Run: every copy is snapshot-held, so the run
#	   keeps one and redirects the other head's blocks onto it,
#	   and shared_entries is the block count.  Receive it with
#	   -K into r3: every block is cloned, bclonesaved grows by at
#	   least the file's size and the data matches.  bcloneused
#	   counts a block once, and the run's redirect already did.
#	3. Scope all.  Receive it with -K into r1: nothing is cloned.
#	   Receive it with -K into r2: every block is cloned.
#

verify_runnable "global"

typeset stream=$TEST_BASE_DIR/cd_only.$$

function cleanup
{
	rm -f $stream
	clonedup_cleanup
}

function only_stream
{
	log_must zfs create $TESTPOOL/src
	clonedup_write /$TESTPOOL/src/f
	clonedup_sync
	log_must zfs snapshot $TESTPOOL/src@1
	log_must eval "zfs send $TESTPOOL/src@1 > $stream"
	log_must zfs destroy -r $TESTPOOL/src
}

# Receive the stream with -K into ds, and check the blocks it cloned.
function only_recv # ds cloned
{
	typeset -i t0=$(clonedup_kstat recv_table_clones)

	log_must eval "zfs recv -K $TESTPOOL/$1 < $stream"
	clonedup_sync
	clonedup_kstat_is recv_table_clones $((t0 + $2))
	log_must cmp /$TESTPOOL/r1/f /$TESTPOOL/$1/f
}

function bclone_saved
{
	zpool get -Hpo value bclonesaved $TESTPOOL
}

log_assert "zfs receive -K clones from what earlier receives wrote"
log_onexit cleanup

# Scope dups: a run records the copies, then a receive uses them.
clonedup_pool_create -o clonedup_table=on
only_stream
only_recv r1 0
only_recv r2 0
# Every copy is snapshot-held, so the run keeps one and redirects
# the other head's blocks onto it.
clonedup_run
clonedup_jstat_is clonedup_applied $CD_BLOCKS
clonedup_table_is shared_entries $CD_BLOCKS
typeset -i u0=$(bclone_saved)
only_recv r3 $CD_BLOCKS
typeset -i u1=$(bclone_saved)
log_note "bclonesaved went from $u0 to $u1"
log_must [ $((u1 - u0)) -ge $((CD_BLOCKS * CD_BS)) ]
clonedup_leakcheck
log_must destroy_pool $TESTPOOL

# Scope all: the first receive records every block.
clonedup_pool_create -o clonedup_table=all
only_stream
only_recv r1 0
only_recv r2 $CD_BLOCKS
clonedup_leakcheck

log_pass "zfs receive -K clones from what earlier receives wrote"
