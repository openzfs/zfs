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

. $STF_SUITE/tests/functional/tmpfile_dmlog/tmpfile_dmlog.kshlib

#
# DESCRIPTION:
#	O_TMPFILE publication is recoverable at each recorded flush point when
#	a block of the published file is overwritten at once and only an
#	unrelated file is then synced, with zfs_immediate_write_sz=0 (indirect write logging).  The publication's
#	records take their data when a commit writes them, and the
#	commit made for the other file does not include the overwrite's
#	record, so the overwrite must commit the publication first.  Every
#	state has no file (before ACK) or the file with the block as
#	published or as rewritten.
#
# STRATEGY:
#	1. Create a pool on a dm-log-writes device.
#	2. Run the "overmark" scenario of tmpfile_crash: write and publish
#	   without a sync, overwrite a block, fsync only a marker file.
#	   Mark the log at its START barrier and after it acknowledges.
#	3. Replay the log to each recorded FLUSH/FUA between the marks and
#	   to the ACK mark; import a copy of each state and verify it.
#	4. Require that no TXG synced between START and the overwrite, and
#	   that the overwrite committed the log.
#

verify_runnable "global"

log_assert "O_TMPFILE publication crash states: overmark_indirect"
log_onexit tmpfile_dmlog_cleanup

DMLOG_EXPECT_RECORD="TX_TMPFILE"
DMLOG_REQUIRE=PUNCHED
tmpfile_dmlog overmark sa 0

typeset start punched commits
start=$(sed -n 's/^START txg=\([0-9]*\).*/\1/p' $DMLOG_DIR/run.out)
punched=$(sed -n 's/^PUNCHED txg=\([0-9]*\).*/\1/p' $DMLOG_DIR/run.out)
commits=$(sed -n 's/^PUNCHED .*zil_commits=\([0-9]*\).*/\1/p' $DMLOG_DIR/run.out)
[[ -n "$start" && "$start" == "$punched" ]] || \
    log_fail "TXG $start at START, $punched at the overwrite: not unsynced"
[[ -n "$commits" ]] && ((commits >= 1)) || \
    log_fail "the overwrite did not commit the publication ($commits)"

log_pass "O_TMPFILE publication crash states: overmark_indirect"
