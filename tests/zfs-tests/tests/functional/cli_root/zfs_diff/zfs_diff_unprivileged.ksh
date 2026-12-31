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

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
# 'zfs diff' delegated with 'zfs allow' works for a user who cannot look
# up paths below the mountpoint of the dataset.
#
# STRATEGY:
# 1. Create a dataset with two snapshots, a file added in between.
# 2. Allow an unprivileged user the 'diff' permission on it.
# 3. With the mountpoint mode 0755 and then 0700, verify that the user's
#    'zfs diff' succeeds and reports the new file.
#

verify_runnable "global"

DATASET="$TESTPOOL/$TESTFS/fs"
TESTSNAP1="$DATASET@snap1"
TESTSNAP2="$DATASET@snap2"
DIFF_USER="zdiffuser"
DIFF_GROUP="zdiffgroup"

function cleanup
{
	datasetexists $DATASET && destroy_dataset $DATASET -r
	del_user $DIFF_USER
	del_group $DIFF_GROUP
}

log_assert "'zfs diff' works for a delegated user who cannot search the" \
    "mountpoint"
log_onexit cleanup

log_must add_group $DIFF_GROUP
log_must add_user $DIFF_GROUP $DIFF_USER

log_must zfs create $DATASET
MNTPNT="$(get_prop mountpoint $DATASET)"
log_must zfs snapshot $TESTSNAP1
log_must touch $MNTPNT/newfile
log_must zfs snapshot $TESTSNAP2
log_must zfs allow -u $DIFF_USER diff $DATASET

for mode in 0755 0700; do
	log_must chmod $mode $MNTPNT
	log_must user_run $DIFF_USER zfs diff -H $TESTSNAP1 $TESTSNAP2
	log_must grep -qxF "+	$MNTPNT/newfile" $TEST_BASE_DIR/out
done

log_pass "'zfs diff' works for a delegated user who cannot search the" \
    "mountpoint"
