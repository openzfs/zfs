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
# zhack scrub refuses bad options and pools with active read-write features
# it doesn't support, without scrubbing.
#
# Strategy:
#
# 1. Create a pool and export it.
# 2. Check that bad option combinations, a bad date and a missing or extra
#    pool name fail with usage.
# 3. Activate an unknown read-write feature with zhack feature enable and
#    feature ref, and check that zhack scrub refuses the pool while
#    zhack feature stat, which doesn't check features, still opens it.
#

. "$STF_SUITE"/tests/functional/cli_root/zhack/zhack_scrub.kshlib

verify_runnable "global"

function cleanup
{
	# The unknown feature keeps the pool from being imported again.
	rm -rf "$ZS_DIR"
	log_must restore_tunable SCAN_SUSPEND_PROGRESS
}

log_onexit cleanup

log_assert "zhack scrub refuses bad options and unsupported features"

zs_create single
zs_export

for opts in "-p -s" "-e -p" "-e -s" "-e -t" "-e -C" "-p -t" "-p -C" \
    "-C -p" "-s -t" "-s -C" "-C -S 2026-01-01" "-e -S 2026-01-01" \
    "-S 2026-02-01 -E 2026-01-01" "-S 2026-13-45" "-E yesterday" "-x"; do
	log_mustnot zs_zhack_scrub $opts
	[[ $ZS_OUT == *"Usage: zhack"* ]] || \
	    log_fail "no usage for '$opts': $ZS_OUT"
done
log_mustnot eval "zhack -d '$ZS_DIR' scrub"
log_mustnot eval "zhack -d '$ZS_DIR' scrub '$TESTPOOL' extra"

FEATURE="com.example:zhack_scrub_test"
log_must zhack -d "$ZS_DIR" feature enable "$TESTPOOL" "$FEATURE"
log_must zhack -d "$ZS_DIR" feature ref "$TESTPOOL" "$FEATURE"
log_mustnot zs_zhack_scrub
[[ $ZS_OUT == *"can't import"* ]] || log_fail "unexpected error: $ZS_OUT"
log_must eval "zhack -d '$ZS_DIR' feature stat '$TESTPOOL' > /dev/null"

log_pass "zhack scrub refuses bad options and unsupported features"
