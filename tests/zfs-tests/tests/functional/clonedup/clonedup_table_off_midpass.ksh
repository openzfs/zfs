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
#	clonedup_table=off set while a run writes the table stops the
#	run's table work at once.  The run still completes, the table
#	and every object it held are freed, and zdb finds no leak.
#	While the run is in TABLE, its record on disk says INDEX, the
#	phase a restart begins at.
#
# STRATEGY:
#	1. Write a file and a byte copy, and run, which creates the
#	   table.
#	2. Write a second pair, hold the next run's TABLE phase with
#	   zfs_clonedup_table_delay_ms, and start the run.
#	3. In the TABLE phase, the record on disk says INDEX.  Set
#	   clonedup_table=off.  The run must complete within seconds.
#	4. Wait for the pool directory to drop the table, check the
#	   clones and zdb -b.
#

verify_runnable "global"

function cleanup
{
	log_must restore_tunable CLONEDUP_TABLE_DELAY_MS
	clonedup_cleanup
}

log_assert "clonedup_table=off during the TABLE phase leaves no table"
log_onexit cleanup
log_must save_tunable CLONEDUP_TABLE_DELAY_MS

clonedup_pool_create -o clonedup_table=on
clonedup_write /$TESTPOOL/a
clonedup_dup /$TESTPOOL/a /$TESTPOOL/b
clonedup_sync
clonedup_run
clonedup_table_is shared_entries $CD_BLOCKS

clonedup_write /$TESTPOOL/c
clonedup_dup /$TESTPOOL/c /$TESTPOOL/d
clonedup_sync
log_must set_tunable32 CLONEDUP_TABLE_DELAY_MS 600000
log_must zpool clonedup $TESTPOOL
clonedup_wait_phase TABLE
# POOL_CLONEDUP_INDEX, not POOL_CLONEDUP_TABLE
clonedup_record_is phase 1
log_must zpool set clonedup_table=off $TESTPOOL
clonedup_timed 30 zpool wait -t clonedup $TESTPOOL
log_must set_tunable32 CLONEDUP_TABLE_DELAY_MS 0
clonedup_jstat_is state FINISHED
clonedup_jstat_is clonedup_applied $CD_BLOCKS

typeset -i i
for ((i = 0; i < 60; i++)); do
	clonedup_table_exists || break
	sleep 1
done
clonedup_table_exists && log_fail "the table is still there"

log_must cmp /$TESTPOOL/a /$TESTPOOL/b
log_must cmp /$TESTPOOL/c /$TESTPOOL/d
clonedup_check_shared $TESTPOOL c $TESTPOOL d "$(clonedup_all_blocks)"
clonedup_leakcheck

log_pass "clonedup_table=off during the TABLE phase leaves no table"
