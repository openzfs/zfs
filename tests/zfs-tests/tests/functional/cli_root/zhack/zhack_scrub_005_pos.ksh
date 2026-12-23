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
# zhack scrub -C scrubs only what was written since the last scrub, and
# zhack scrub -e scrubs the blocks in the error log and clears it.
#
# Strategy:
#
# 1. Create a pool, write a file and scrub it in the kernel.  Write a small
#    file and export the pool.  zhack scrub -C examines far less than a
#    full zhack scrub does.
# 2. Import the pool and log read errors on the file with zinject.  Export
#    the pool.  zhack scrub -e examines the logged blocks, which read
#    correctly now, and after import zpool status shows no data errors.
#

. "$STF_SUITE"/tests/functional/cli_root/zhack/zhack_scrub.kshlib

verify_runnable "global"

function cleanup
{
	zinject -c all > /dev/null 2>&1
	zs_cleanup
}

log_onexit cleanup

log_assert "zhack scrub -C and -e scrub only what they select"

zs_create single
log_must zpool scrub -w "$TESTPOOL"
log_must file_write -o create -f "$ZS_FILE.new" -b 131072 -c 1 -d R
log_must sync_pool "$TESTPOOL"
zs_export

log_must zs_zhack_scrub -C
typeset recent=$(zs_bytes examined)
log_must zs_zhack_scrub
typeset full=$(zs_bytes examined)
(( recent > 0 && recent * 10 < full )) || \
    log_fail "-C examined $recent bytes of $full"

zs_import
log_must zinject -t data -e checksum -f 100 -am "$ZS_FILE"
dd if="$ZS_FILE" of=/dev/null bs=1M count=4 > /dev/null 2>&1
log_must sync_pool "$TESTPOOL"
log_must zinject -c all
log_mustnot check_pool_status "$TESTPOOL" "errors" "No known data errors"
zs_export

log_must zs_zhack_scrub -e
[[ $ZS_OUT == "error scrub finished: "* ]] || \
    log_fail "unexpected zhack scrub -e result: $ZS_OUT"
[[ $ZS_OUT != *": 0 blocks examined"* ]] || \
    log_fail "no blocks examined: $ZS_OUT"
zs_import
log_must check_pool_status "$TESTPOOL" "errors" "No known data errors"

log_pass "zhack scrub -C and -e scrub only what they select"
