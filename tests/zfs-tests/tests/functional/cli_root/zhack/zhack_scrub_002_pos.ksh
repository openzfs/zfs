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
# zhack scrub repairs a damaged side of a mirror on an exported pool.
#
# Strategy:
#
# 1. Create a mirror, write a file and record its digest.
# 2. Export the pool and overwrite one side outside its labels.
# 3. Scrub with zhack and check that it reports repairs and no errors.
# 4. Import the pool: zpool status shows the scrub's repairs, there are no
#    data errors and the file is unchanged.
# 5. A second zhack scrub repairs nothing.
#

. "$STF_SUITE"/tests/functional/cli_root/zhack/zhack_scrub.kshlib

verify_runnable "global"

log_onexit zs_cleanup

log_assert "zhack scrub repairs a damaged mirror side"

zs_create mirror
typeset digest=$(xxh128digest "$ZS_FILE")
zs_export

# The labels are in the first 512 KiB and the last 1 MiB of each vdev.
log_must dd if=/dev/urandom of="$ZS_VDEV1" bs=1M seek=4 \
    count=$((ZS_SIZE_MB - 8)) conv=notrunc

log_must zs_zhack_scrub
[[ $ZS_OUT == *"scrub finished:"*", 0 errors"* ]] || \
    log_fail "unexpected zhack scrub result: $ZS_OUT"
(( $(zs_bytes repaired) > 0 )) || log_fail "nothing repaired: $ZS_OUT"

zs_import
log_must is_pool_scrubbed "$TESTPOOL" true
log_mustnot check_pool_status "$TESTPOOL" "scan" "repaired 0B"
log_must check_pool_status "$TESTPOOL" "scan" "with 0 errors"
log_must check_pool_status "$TESTPOOL" "errors" "No known data errors"
[[ $(xxh128digest "$ZS_FILE") == "$digest" ]] || \
    log_fail "file changed after the repair"
zs_export

log_must zs_zhack_scrub
(( $(zs_bytes repaired) == 0 )) || log_fail "second scrub repaired: $ZS_OUT"

log_pass "zhack scrub repairs a damaged mirror side"
