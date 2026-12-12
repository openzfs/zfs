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
#	A run that leaves a lineage out as clonedup=off sets its
#	index_from to the lower of the old value and the run's window,
#	so two such runs in a row keep the first one's.  Once the
#	lineage is on again, the next run indexes it from there and
#	finds the duplicates written while it was off.
#
# STRATEGY:
#	1. Create dataset x with clonedup=off and write a file and a
#	   byte copy in it.
#	2. Run, which seeds the table from txg 0 and leaves x out.
#	   x's lineage gets index_from 0.
#	3. Run again.  x's index_from stays 0, where the run's own
#	   window starts at the first run's txg.
#	4. Set clonedup=on and run.  The pair is cloned, and x's
#	   lineage has no index_from left.
#

verify_runnable "global"

function cleanup
{
	clonedup_cleanup
}

log_assert "two skipped runs keep the earlier index_from"
log_onexit cleanup

clonedup_pool_create -o clonedup_table=on
log_must zfs create -o clonedup=off $TESTPOOL/x
clonedup_write /$TESTPOOL/x/a
clonedup_dup /$TESTPOOL/x/a /$TESTPOOL/x/b
clonedup_sync

clonedup_run
clonedup_table_is seeded 1
clonedup_jstat_is clonedup_min_txg 0
log_must [ "$(clonedup_table_lineage $TESTPOOL/x)" = "0 2" ]

clonedup_run
typeset min=$(clonedup_jstat clonedup_min_txg)
clonedup_assert_counts "$min"
log_must [ $min -gt 0 ]
log_must [ "$(clonedup_table_lineage $TESTPOOL/x)" = "0 2" ]
clonedup_check_shared $TESTPOOL/x a $TESTPOOL/x b ""

log_must zfs set clonedup=on $TESTPOOL/x
clonedup_run
clonedup_jstat_is clonedup_applied $CD_BLOCKS
clonedup_check_shared $TESTPOOL/x a $TESTPOOL/x b \
    "$(clonedup_all_blocks)"
log_must [ "$(clonedup_table_lineage $TESTPOOL/x)" = "0 0" ]

log_must cmp /$TESTPOOL/x/a /$TESTPOOL/x/b
clonedup_leakcheck

log_pass "two skipped runs keep the earlier index_from"
