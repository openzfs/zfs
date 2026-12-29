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
# Copyright (c) 2026, Eva Winterschon
#

. $STF_SUITE/include/libtest.shlib

################################################################################
#
# 'zfs holds -r <dataset>' should list the holds on all snapshots of
# the dataset and its descendants.  'zfs holds -r <snapshot>' should
# keep listing only holds on descendant snapshots with the same name,
# and 'zfs holds <dataset>' without -r should still fail.
#
# 1. Create a child dataset, snapshots on both datasets, and holds
#    with distinct tags.
# 2. Verify 'zfs holds -r' on the dataset lists every hold.
# 3. Verify 'zfs holds -r' on a snapshot lists only same-named
#    descendant snapshots.
# 4. Verify 'zfs holds' on a dataset without -r fails.
#
################################################################################

verify_runnable "both"

typeset child=$TESTPOOL/$TESTFS/child

function cleanup
{
	log_must zfs release tag1 $TESTPOOL/$TESTFS@snap1
	log_must zfs release tag1 $child@snap1
	log_must zfs release tag2 $child@snap2
	log_must zfs destroy -r $child
	log_must zfs destroy $TESTPOOL/$TESTFS@snap1
}

log_assert "'zfs holds -r <dataset>' lists holds on all snapshots"
log_onexit cleanup

log_must zfs create $child
log_must zfs snapshot $TESTPOOL/$TESTFS@snap1
log_must zfs snapshot $child@snap1
log_must zfs snapshot $child@snap2
log_must zfs hold tag1 $TESTPOOL/$TESTFS@snap1
log_must zfs hold tag1 $child@snap1
log_must zfs hold tag2 $child@snap2

# Recursive listing from a dataset: every hold below it.
log_must eval "zfs holds -rHp $TESTPOOL/$TESTFS | " \
    "grep -q '^$TESTPOOL/$TESTFS@snap1[[:space:]]tag1'"
log_must eval "zfs holds -rHp $TESTPOOL/$TESTFS | " \
    "grep -q '^$child@snap1[[:space:]]tag1'"
log_must eval "zfs holds -rHp $TESTPOOL/$TESTFS | " \
    "grep -q '^$child@snap2[[:space:]]tag2'"

# Recursive listing from a snapshot: same-named descendants only.
log_must eval "zfs holds -rHp $TESTPOOL/$TESTFS@snap1 | " \
    "grep -q '^$child@snap1[[:space:]]tag1'"
log_mustnot eval "zfs holds -rHp $TESTPOOL/$TESTFS@snap1 | grep -q snap2"

# A dataset without -r is still not a snapshot.
log_mustnot zfs holds $TESTPOOL/$TESTFS

log_pass "'zfs holds -r <dataset>' lists holds on all snapshots"
