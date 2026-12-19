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
# 1. Generate a file with random data (small enough to fit in cache),
#    snapshot and clone its filesystem, and overwrite the file, so the
#    clone has a copy of it with the same object number in its own objset
# 2. zpool sync to remove dbufs from anon list in ARC
# 3. Read the clone's copy twice, ARC_MINTIME apart, so its dbufs are on
#    the mfu list
# 4. Ensure that all of the file's dbufs are on the mru list in the ARC
# 5. Wait for the mru buffers to age past ARC_MINTIME
# 6. cat the file
# 7. Ensure that at least some of its dbufs moved to the mfu list
#
# The dbufs kstat lists every pool and objset, and object numbers are
# only unique within an objset, so the file's dbufs are counted by pool,
# objset and object.  Counted by object number alone, they would include
# dbufs of other objsets, such as the clone's mfu dbufs here or the dbufs
# of a MOS object with the same number.
#

DBUFS_FILE=$(mktemp -t dbufs.out.XXXXXX)
FS=$TESTPOOL/$TESTFS/dbufs
CLONE=$TESTPOOL/$TESTFS/dbufs_clone

function cleanup
{
	datasetexists $CLONE && destroy_dataset $CLONE
	datasetexists $FS && destroy_dataset $FS -r
	log_must rm -f $DBUFS_FILE
}

function dbufs_count # filter
{
	dbufstat -bxn -i "$DBUFS_FILE" -F "$1" | wc -l
}

function count_dbufs # objsetid objid
{
	typeset filter="pool=$TESTPOOL,objset=$1,object=$2"

	log_must eval "kstat dbufs > $DBUFS_FILE"
	dbuf=$(dbufs_count "$filter")
	mru=$(dbufs_count "$filter,list=1")
	mfu=$(dbufs_count "$filter,list=3")
	log_note "objset $1 object $2: dbuf count is $dbuf," \
	    "mru count is $mru, mfu count is $mfu"
}

verify_runnable "both"

log_assert "dbufs move from mru to mfu list"

log_onexit cleanup

log_must zfs create $FS
dir=$(get_prop mountpoint $FS)
log_must file_write -o create -f "$dir/file" -b 1048576 -c 1 -d R
sync_all_pools
log_must zfs snapshot $FS@snap
log_must zfs clone $FS@snap $CLONE
clonedir=$(get_prop mountpoint $CLONE)
log_must file_write -o overwrite -f "$dir/file" -b 1048576 -c 1 -d R
sync_all_pools

objid=$(get_objnum "$dir/file")
log_note "Object ID for $dir/file is $objid"
verify_eq "$objid" "$(get_objnum "$clonedir/file")" "clone's object ID"
objset=$(get_prop objsetid $FS)
clone_objset=$(get_prop objsetid $CLONE)

log_must eval "cat $clonedir/file > /dev/null"
log_must sleep 1
log_must eval "cat $clonedir/file > /dev/null"
count_dbufs $clone_objset $objid
verify_ne "0" "$mfu" "clone's mfu count"

count_dbufs $objset $objid
verify_ne "0" "$mru" "mru count"
verify_eq "0" "$mfu" "mfu count"

log_must sleep 1
log_must eval "cat $dir/file > /dev/null"
count_dbufs $objset $objid
verify_ne "0" "$mfu" "mfu count"

log_pass "dbufs move from mru to mfu list passed"
