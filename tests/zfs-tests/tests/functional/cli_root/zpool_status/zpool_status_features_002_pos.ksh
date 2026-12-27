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
#	Verify zpool status and zpool upgrade handle corrupted, FIFO, and
#	CRLF-updated compatibility files safely at runtime.
#
# STRATEGY:
#	1. Create a pool with a custom compatibility file.
#	2. Replace the file with an embedded-NUL file and verify zpool status
#	   reports a compatibility error and zpool upgrade fails closed.
#	3. Replace the file with a FIFO and verify neither zpool status nor
#	   zpool upgrade hangs.
#	4. Replace the file with a CRLF file adding a feature and verify
#	   zpool status notices it and zpool upgrade enables it.
#

verify_runnable "global"

function cleanup
{
	datasetexists $TESTPOOL1 && log_must zpool destroy -f $TESTPOOL1
	rm -f "$FILEDEV" "$COMPAT_FILE"
}

FILEDEV="$TEST_BASE_DIR/filedev.$$"
COMPAT_FILE="$TEST_BASE_DIR/compat_status.$$"

log_onexit cleanup

log_assert "verify zpool status and upgrade handle unsafe compat files safely"

log_must truncate -s $MINVDEVSIZE "$FILEDEV"
printf 'async_destroy\nlz4_compress\n' > "$COMPAT_FILE"

log_must zpool create -f -o compatibility="$COMPAT_FILE" $TESTPOOL1 "$FILEDEV"
log_mustnot check_pool_status $TESTPOOL1 "status" \
    "compatibility list specified"

# 1. Corrupted file with embedded NUL must report an error and block upgrade.
printf 'async_destroy\n\000corrupt\n' > "$COMPAT_FILE"
log_must check_pool_status $TESTPOOL1 "status" "compatibility list specified"
log_mustnot zpool upgrade $TESTPOOL1
state=$(get_pool_prop feature@spacemap_histogram $TESTPOOL1)
[[ "$state" == "disabled" ]] || \
    log_fail "zpool upgrade enabled feature despite corrupted compat file"

# 2. FIFO must not hang zpool status or zpool upgrade.
log_must rm -f "$COMPAT_FILE"
log_must mkfifo "$COMPAT_FILE"

out=$(timeout 10 zpool status $TESTPOOL1 2>&1)
rc=$?
[[ $rc -eq 0 ]] || log_fail "zpool status on FIFO compat file exited $rc"
[[ "$out" == *"compatibility list specified"* ]] || \
    log_fail "zpool status did not report compat error on FIFO: $out"

timeout 10 zpool upgrade $TESTPOOL1 >/dev/null 2>&1
rc=$?
if [[ $rc -eq 0 || $rc -eq 124 ]]; then
	log_fail "zpool upgrade on FIFO compat file exited $rc"
fi

# 3. Valid CRLF file adding a feature must be parsed cleanly and upgradeable.
log_must rm -f "$COMPAT_FILE"
printf 'async_destroy\015\012lz4_compress\015\012spacemap_histogram\015\012' \
    > "$COMPAT_FILE"
log_mustnot check_pool_status $TESTPOOL1 "status" \
    "compatibility list specified"
log_must check_pool_status $TESTPOOL1 "status" "features are not enabled"

log_must zpool upgrade $TESTPOOL1
state=$(get_pool_prop feature@spacemap_histogram $TESTPOOL1)
[[ "$state" == "enabled" || "$state" == "active" ]] || \
    log_fail "expected feature@spacemap_histogram enabled/active, got '$state'"
log_mustnot check_pool_status $TESTPOOL1 "status" "features are not enabled"

log_pass "zpool status and upgrade handle unsafe compat files safely"
