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
# zhack scrub -t, -S and -E select the scrub they name, and errors that
# zhack scrub cannot repair are reported after import.
#
# Strategy:
#
# 1. Create a pool and write a file.  zhack scrub -t leaves a finished
#    thorough scrub.
# 2. zhack scrub -S with an old date examines the file; -E with an old date
#    does not.
# 3. Corrupt the only copy of the data of a second file and scrub the pool
#    with zhack.  It counts errors, and after import zpool status -v names
#    the file.
#

. "$STF_SUITE"/tests/functional/cli_root/zhack/zhack_scrub.kshlib
. "$STF_SUITE"/include/blkdev.shlib

verify_runnable "global"

log_onexit zs_cleanup

log_assert "zhack scrub -t, -S and -E work, and errors are kept"

zs_create single
zs_export

log_must zs_zhack_scrub -t
zs_import
log_must is_pool_scrubbed "$TESTPOOL" true
log_must check_pool_status "$TESTPOOL" "scan" "thorough"
zs_export

log_must zs_zhack_scrub -S 2000-01-01
typeset since=$(zs_bytes examined)
log_must zs_zhack_scrub -E 2000-01-01
typeset until=$(zs_bytes examined)
(( until * 10 < since )) || \
    log_fail "-E examined $until bytes, -S $since bytes"

zs_import
log_must file_write -o create -f "$ZS_FILE.bad" -b 131072 -c 8 -d R
log_must corrupt_blocks_at_level "$ZS_FILE.bad" 0
zs_export
log_must zs_zhack_scrub
[[ $ZS_OUT == *"scrub finished:"* && $ZS_OUT != *", 0 errors"* ]] || \
    log_fail "no errors found: $ZS_OUT"
zs_import
log_must eval "zpool status -v '$TESTPOOL' | grep -q '$ZS_FILE.bad'"

log_pass "zhack scrub -t, -S and -E work, and errors are kept"
