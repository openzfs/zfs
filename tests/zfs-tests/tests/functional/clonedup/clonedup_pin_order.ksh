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
#	The apply holds a pair's destination before it pins the
#	source filesystem.  It takes two mounted filesystems in
#	address order, as zfs_enter_two() does, so a source that
#	sorts below the destination returns EDEADLK.  The apply then
#	lets the destination go, pins the source first and tries the
#	pair again.  With pairs that cross between two mounted
#	filesystems in both directions, one direction takes that path
#	whatever the addresses are.  Every pair is cloned and none is
#	skipped.
#
# STRATEGY:
#	1. Create two filesystems.  Write a file in the first and,
#	   after a sync, a copy of it in the second.  Then write a
#	   file in the second and, after a sync, a copy in the first.
#	   The older copy is the source, so the pairs of the two
#	   files run in opposite directions.
#	2. Run clonedup with both filesystems mounted.
#	3. Check that each copy shares every block of its file, that
#	   nothing was skipped, and that the files are intact.
#

verify_runnable "global"

log_assert "pairs crossing two filesystems both ways all clone"
log_onexit clonedup_cleanup

clonedup_pool_create
log_must zfs create $TESTPOOL/one
log_must zfs create $TESTPOOL/two
clonedup_write /$TESTPOOL/one/x
clonedup_sync
clonedup_dup /$TESTPOOL/one/x /$TESTPOOL/two/x
clonedup_write /$TESTPOOL/two/y
clonedup_sync
clonedup_dup /$TESTPOOL/two/y /$TESTPOOL/one/y
clonedup_sync

clonedup_run
typeset all="$(clonedup_all_blocks)"
clonedup_check_shared $TESTPOOL/one x $TESTPOOL/two x "$all"
clonedup_check_shared $TESTPOOL/two y $TESTPOOL/one y "$all"
clonedup_jstat_is clonedup_applied $((2 * CD_BLOCKS))
clonedup_check_skips 0 0 0 0 0 0
log_must cmp /$TESTPOOL/one/x /$TESTPOOL/two/x
log_must cmp /$TESTPOOL/two/y /$TESTPOOL/one/y
clonedup_leakcheck

log_pass "pairs crossing two filesystems both ways all clone"
