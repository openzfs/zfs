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
# Verify the com.hpe:tinyzap pool feature transitions correctly:
# enabled -> before any TinyZAP directory exists
# active  -> after the first TinyZAP directory is created
# enabled -> after every TinyZAP has been promoted to a FatZAP
#
# STRATEGY:
# 1. Assert the feature is 'enabled' (no TinyZAP directories exist).
# 2. Create two TinyZAP directories; assert 'active'.
# 3. Promote the first to a FatZAP (250-char name); assert still 'active'.
# 4. Promote the second; assert 'enabled'.
# 5. Verify all entries survived and the state persists across export/import.
#

verify_runnable "global"
TDIR1="$TESTDIR/zap-tiny-feature-a"
TDIR2="$TESTDIR/zap-tiny-feature-b"
FEATURE="com.hpe:tinyzap"

function cleanup {
    poolexists $TESTPOOL || zpool import $TESTPOOL 2>/dev/null
    rm -rf "$TDIR1" "$TDIR2"
}
log_onexit cleanup

log_assert "$FEATURE feature: enabled -> active -> enabled once all TinyZAPs are promoted to FatZAP"

typeset -r NAME51=$(awk 'BEGIN { s=""; for(i=0;i<51;i++) s=s"t"; print s }')
typeset -r NAME250=$(awk 'BEGIN { s=""; for(i=0;i<250;i++) s=s"f"; print s }')
typeset state

# Step 1
log_must default_cleanup_noexit
log_must default_raidz_setup_noexit "$DISKS"
state=$(zpool get -H -o value "feature@tinyzap" $TESTPOOL)
[[ "$state" == "enabled" ]] || \
    log_fail "expected 'enabled' on a new pool, got '$state'"

# Step 2
log_must mkdir "$TDIR1" "$TDIR2"
log_must touch "$TDIR1/$NAME51" "$TDIR2/$NAME51"
zap_assert_type "$TDIR1" "tinyzap"
zap_assert_chunk "$TDIR1" "128"
zap_assert_type "$TDIR2" "tinyzap"
log_must zap_wait_feature $TESTPOOL active

# Step 3
log_must touch "$TDIR1/$NAME250"
zap_assert_type "$TDIR1" "fatzap"
zap_assert_type "$TDIR2" "tinyzap"
sync_pool $TESTPOOL
state=$(zpool get -H -o value "feature@tinyzap" $TESTPOOL)
[[ "$state" == "active" ]] || \
    log_fail "expected 'active' while a TinyZAP remains, got '$state'"

# Step 4
log_must touch "$TDIR2/$NAME250"
zap_assert_type "$TDIR2" "fatzap"
log_must zap_wait_feature $TESTPOOL enabled

# Step 5
zap_assert_entries "$TDIR1" "$NAME51" "$NAME250"
zap_assert_entries "$TDIR2" "$NAME51" "$NAME250"
log_must zpool export $TESTPOOL
log_must zpool import $TESTPOOL
state=$(zpool get -H -o value "feature@tinyzap" $TESTPOOL)
[[ "$state" == "enabled" ]] || \
    log_fail "expected 'enabled' after export/import, got '$state'"

log_pass "$FEATURE returns to enabled once all TinyZAPs are promoted"
