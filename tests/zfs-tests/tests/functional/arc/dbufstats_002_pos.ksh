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
# Copyright (c) 2017, Lawrence Livermore National Security, LLC.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/include/math.shlib

#
# DESCRIPTION:
# Ensure that dbufs move from mru to mfu as expected.
#
# STRATEGY:
# 1. Generate a file with random data (small enough to fit in cache)
# 2. zpool sync to remove dbufs from anon list in ARC
# 3. Obtain the object ID using linux stat command
# 4. Ensure that all dbufs are on the mru list in the ARC
# 5. Wait for the mru buffers to age past ARC_MINTIME
# 6. cat the first generated file
# 7. Ensure that at least some dbufs moved to the mfu list in the ARC
#

DBUFS_FILE=$(mktemp -t dbufs.out.XXXXXX)

function cleanup
{
	log_must rm -f $TESTDIR/file $TESTDIR/file2 $DBUFS_FILE
}

verify_runnable "both"

log_assert "dbufs move from mru to mfu list"

log_onexit cleanup

log_must file_write -o create -f "$TESTDIR/file" -b 1048576 -c 1 -d R
sync_all_pools

objid=$(get_objnum "$TESTDIR/file")
# The dbufs kstat spans all pools.  Another dataset can already have
# buffers on the MFU list for the same object number.
objset=$(get_prop objsetid $TESTPOOL/$TESTFS)
filter="pool=$TESTPOOL,objset=$objset,object=$objid"
log_note "$TESTDIR/file: $filter"

log_must eval "kstat dbufs > $DBUFS_FILE"
dbuf=$(dbufstat -bxn -i "$DBUFS_FILE" -F "$filter" | wc -l)
mru=$(dbufstat -bxn -i "$DBUFS_FILE" -F "$filter,list=1" | wc -l)
mfu=$(dbufstat -bxn -i "$DBUFS_FILE" -F "$filter,list=3" | wc -l)
log_note "dbuf count is $dbuf, mru count is $mru, mfu count is $mfu"
verify_ne "0" "$mru" "mru count"
verify_eq "0" "$mfu" "mfu count"

log_must sleep 1
log_must eval "cat $TESTDIR/file > /dev/null"
log_must eval "kstat dbufs > $DBUFS_FILE"
dbuf=$(dbufstat -bxn -i "$DBUFS_FILE" -F "$filter" | wc -l)
mru=$(dbufstat -bxn -i "$DBUFS_FILE" -F "$filter,list=1" | wc -l)
mfu=$(dbufstat -bxn -i "$DBUFS_FILE" -F "$filter,list=3" | wc -l)
log_note "dbuf count is $dbuf, mru count is $mru, mfu count is $mfu"
verify_ne "0" "$mfu" "mfu count"

log_pass "dbufs move from mru to mfu list passed"
