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
# Copyright (c) 2026, Hewlett Packard Enterprise Development LP.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/zap/zap_common.kshlib

#
# DESCRIPTION:
# The com.hpe:tinyzap feature stays active for as long as a dataset or a
# snapshot may hold a TinyZAP, wherever that TinyZAP came from.
#
# STRATEGY:
# 1. Assert the feature is 'enabled' on a new pool.
# 2. Create a TinyZAP directory in a file system; assert 'active'.
# 3. Snapshot it, then promote the directory to a FatZAP: only the snapshot
#    still has a TinyZAP; assert still 'active'.
# 4. Receive the snapshot into another file system and destroy the first one:
#    only the received TinyZAP is left; assert still 'active'.
# 5. Destroy the received file system; assert 'enabled'.
#

verify_runnable "global"

SRC=$TESTPOOL/$TESTFS1
DST=$TESTPOOL/$TESTFS2

function cleanup
{
	datasetexists $SRC && destroy_dataset $SRC -r
	datasetexists $DST && destroy_dataset $DST -r
}

log_assert "feature@tinyzap is active while a dataset may hold a TinyZAP"
log_onexit cleanup

typeset -r NAME51=$(printf 't%.0s' {1..51})
typeset -r NAME250=$(printf 'f%.0s' {1..250})

# Step 1
log_must default_cleanup_noexit
log_must default_raidz_setup_noexit "$DISKS"
zap_assert_feature $TESTPOOL enabled

# Step 2
log_must zfs create $SRC
typeset dir=$(get_prop mountpoint $SRC)/dir
log_must mkdir $dir
log_must touch $dir/$NAME51
zap_assert_feature $TESTPOOL active

# Step 3
log_must zfs snapshot $SRC@$TESTSNAP
log_must touch $dir/$NAME250
zap_assert_feature $TESTPOOL active

# Step 4
log_must eval "zfs send $SRC@$TESTSNAP | zfs receive $DST"
log_must zfs destroy -r $SRC
zap_assert_feature $TESTPOOL active
log_must test -f $(get_prop mountpoint $DST)/dir/$NAME51

# Step 5
log_must zfs destroy -r $DST
zap_assert_feature $TESTPOOL enabled

log_pass "feature@tinyzap is active while a dataset may hold a TinyZAP"
