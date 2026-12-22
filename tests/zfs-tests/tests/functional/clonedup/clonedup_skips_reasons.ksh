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
#	The scan line names each reason a run skipped candidates for,
#	with its count, in a fixed order and separated by commas, and
#	leaves out the reasons with none.  A filesystem whose intent
#	log is waiting to be replayed gives busy skips, and a
#	read-only one gives policy skips, so the line reads "skipped
#	8 busy, 8 policy".
#
# STRATEGY:
#	1. Write a file and a copy of it in each of two filesystems,
#	   and one more file with O_SYNC in the first so that it has a
#	   log.  Make the second read-only.
#	2. Freeze the pool, write to the first filesystem with O_SYNC
#	   so that only its log holds the write, and export the pool.
#	3. Import the pool without mounting anything.
#	4. Do a dry run and then a run, and check each one's skip
#	   counts and scan line.
#	5. Make the second filesystem writable, mount both, and check
#	   that a full run then clones both copies.
#

verify_runnable "global"

log_assert "the scan line lists each reason with skips, in order"
log_onexit clonedup_cleanup

clonedup_pool_create
log_must zfs create $TESTPOOL/fs
log_must zfs create $TESTPOOL/ro
clonedup_write /$TESTPOOL/fs/a
clonedup_dup /$TESTPOOL/fs/a /$TESTPOOL/fs/b
clonedup_write /$TESTPOOL/ro/a
clonedup_dup /$TESTPOOL/ro/a /$TESTPOOL/ro/b
# Without a log already in place, the write after the freeze would
# not reach one.
log_must dd if=/dev/urandom of=/$TESTPOOL/fs/s bs=512 count=1 \
    oflag=sync status=none
clonedup_sync
log_must zfs set readonly=on $TESTPOOL/ro

log_must zpool freeze $TESTPOOL
log_must dd if=/dev/urandom of=/$TESTPOOL/fs/z bs=512 count=1 \
    oflag=sync status=none
log_must zpool export $TESTPOOL
# A frozen pool's labels still say it is in use.
log_must zpool import -f -N $TESTPOOL

clonedup_run -n
clonedup_check_skips_line "$CD_BLOCKS busy, $CD_BLOCKS policy"
clonedup_check_skips $CD_BLOCKS 0 0 0 $CD_BLOCKS 0
clonedup_run
clonedup_check_skips_line "$CD_BLOCKS busy, $CD_BLOCKS policy"
clonedup_check_skips $CD_BLOCKS 0 0 0 $CD_BLOCKS 0
clonedup_jstat_is clonedup_applied 0

log_must zfs set readonly=off $TESTPOOL/ro
log_must zfs mount -a
log_must [ -f /$TESTPOOL/fs/z ]
clonedup_run -f
clonedup_check_skips 0 0 0 0 0 0
typeset all="$(clonedup_all_blocks)"
clonedup_check_shared $TESTPOOL/fs a $TESTPOOL/fs b "$all"
clonedup_check_shared $TESTPOOL/ro a $TESTPOOL/ro b "$all"
clonedup_leakcheck

log_pass "the scan line lists each reason with skips, in order"
