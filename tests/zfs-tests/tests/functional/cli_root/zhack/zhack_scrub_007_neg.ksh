#!/bin/ksh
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
# Description:
#
# zhack scrub refuses a pool that is imported, and leaves the cachefile
# alone.
#
# Strategy:
#
# 1. Create a pool on file vdevs, which nothing opens exclusively.
# 2. zhack scrub fails while the pool is imported, and no scrub is recorded.
# 3. Create a second pool, export the first and scrub it with zhack.  The
#    default cachefile still has the second pool, and not the first.
#

. "$STF_SUITE"/tests/functional/cli_root/zhack/zhack_scrub.kshlib

verify_runnable "global"

function cleanup
{
	poolexists "$TESTPOOL1" && destroy_pool "$TESTPOOL1"
	zs_cleanup
}

log_onexit cleanup

log_assert "zhack scrub refuses an imported pool, and keeps the cachefile"

zs_create single
log_mustnot zs_zhack_scrub
[[ $ZS_OUT == *"cannot import"* ]] || log_fail "unexpected error: $ZS_OUT"
log_must check_pool_status "$TESTPOOL" "errors" "No known data errors"
log_mustnot eval "zpool status '$TESTPOOL' | grep -q 'scan: scrub'"

log_must truncate -s $MINVDEVSIZE "$ZS_DIR/other"
log_must zpool create -f "$TESTPOOL1" "$ZS_DIR/other"
zs_export
typeset cache=/etc/zfs/zpool.cache
log_must grep -aq "$ZS_DIR/other" "$cache"
log_must zs_zhack_scrub
log_must grep -aq "$ZS_DIR/other" "$cache"
log_mustnot grep -aq "$ZS_VDEV1" "$cache"
log_must zpool list "$TESTPOOL1"

log_pass "zhack scrub refuses an imported pool, and keeps the cachefile"
