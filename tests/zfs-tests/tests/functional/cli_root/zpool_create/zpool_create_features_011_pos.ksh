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
. $STF_SUITE/tests/functional/cli_root/zpool_create/zpool_create.shlib

#
# DESCRIPTION:
#	Verify zpool create handles CRLF/whitespace, boundary sizes, and
#	absolute distribution paths in compatibility files.
#
# STRATEGY:
#	1. Create a pool using a compatibility file with CRLF line endings,
#	   vertical tab/formfeed whitespace, and inline comments.
#	2. Create a pool using a compatibility file of exactly 16 KiB.
#	3. Create a pool using a 1-byte newline-only compatibility file.
#	4. Create a pool using an explicit absolute path under
#	   $ZPOOL_COMPAT_DIR.
#

verify_runnable "global"

function cleanup
{
	datasetexists $TESTPOOL && log_must zpool destroy -f $TESTPOOL
	rm -rf "$COMPAT_DIR"
}

function check_feat
{
	typeset pool=$1
	typeset feat=$2
	typeset want=$3
	typeset got

	got=$(get_pool_prop "feature@$feat" "$pool")
	if [[ "$want" == "enabled" ]]; then
		[[ "$got" == "enabled" || "$got" == "active" ]] || \
		    log_fail "expected feature@$feat enabled/active, got '$got'"
	else
		[[ "$got" == "$want" ]] || \
		    log_fail "expected feature@$feat $want, got '$got'"
	fi
}

COMPAT_DIR="$TEST_BASE_DIR/compat_pos.$$"

log_onexit cleanup

log_assert "verify CRLF, boundary sizes, and absolute compat paths"

log_must mkdir -p "$COMPAT_DIR"

# 1. CRLF, vertical tab, formfeed, commas, and comments.
printf '# CRLF comment\015\012async_destroy, lz4_compress\015\012' \
    > "$COMPAT_DIR/crlf"
printf 'spacemap_histogram\013\014# inline\015\012' >> "$COMPAT_DIR/crlf"

log_must zpool create -f -o compatibility="$COMPAT_DIR/crlf" $TESTPOOL $DISKS
check_feat $TESTPOOL async_destroy enabled
check_feat $TESTPOOL lz4_compress enabled
check_feat $TESTPOOL spacemap_histogram enabled
check_feat $TESTPOOL bookmarks disabled
log_must zpool destroy -f $TESTPOOL

# 2. Exact maximum file size (16384 bytes).
awk 'BEGIN {
	printf "async_destroy #"
	for (i = 0; i < 16368; i++)
		printf "a"
	printf "\n"
}' > "$COMPAT_DIR/exact_max"

log_must zpool create -f -o compatibility="$COMPAT_DIR/exact_max" \
    $TESTPOOL $DISKS
check_feat $TESTPOOL async_destroy enabled
check_feat $TESTPOOL lz4_compress disabled
log_must zpool destroy -f $TESTPOOL

# 3. Minimum valid file size (1-byte newline => no features enabled).
printf '\n' > "$COMPAT_DIR/empty_nl"

log_must zpool create -f -o compatibility="$COMPAT_DIR/empty_nl" \
    $TESTPOOL $DISKS
check_feat $TESTPOOL async_destroy disabled
check_feat $TESTPOOL lz4_compress disabled
log_must zpool destroy -f $TESTPOOL

# 4. Explicit absolute path under $ZPOOL_COMPAT_DIR.
log_must zpool create -f -o compatibility="$ZPOOL_COMPAT_DIR/compat-2018" \
    $TESTPOOL $DISKS
check_feature_set $TESTPOOL compat-2018
log_must zpool destroy -f $TESTPOOL

log_pass "CRLF, boundary sizes, and absolute compat paths handled properly"
