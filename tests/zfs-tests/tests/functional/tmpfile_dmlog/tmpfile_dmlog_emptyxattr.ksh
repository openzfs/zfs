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
#	O_TMPFILE publication is recoverable at each recorded flush point
#	when the unnamed file has an xattr with an empty value: the
#	publication is logged (TX_TMPFILE and TX_SETSAXATTR at ACK), the
#	empty value with the record form that sets one, and both xattrs and
#	an ordinary file synced after the publication must survive.
#
# STRATEGY:
#	1. Create a pool on a dm-log-writes device.
#	2. Run the "emptyxattr" scenario of tmpfile_crash, marking the log at
#	   its START barrier and after it acknowledges.
#	3. Replay the log to each recorded FLUSH/FUA between the marks and
#	   to the ACK mark; import a copy of each state and verify it, and
#	   check the records the publication was logged with.
#

verify_runnable "global"

log_assert "O_TMPFILE publication crash states: emptyxattr"
log_onexit tmpfile_dmlog_cleanup

# A TX_SETSAXATTR record of size zero is a removal unless it has the
# empty-value form; replaying a removal on the new file would lose the
# xattr (or, on a replay that does not tolerate it, the rest of the log).
DMLOG_EXPECT_RECORD="TX_TMPFILE TX_SETSAXATTR"
tmpfile_dmlog emptyxattr

log_pass "O_TMPFILE publication crash states: emptyxattr"
