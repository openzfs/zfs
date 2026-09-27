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
#	Not a publication: a named file is created and written, overwritten
#	by a clone of all of a synced file in the same TXG and synced, then an
#	unrelated file is synced, with zfs_immediate_write_sz=0 (indirect
#	write logging).  The file must be absent or as after the clone (at
#	ACK, as after the clone), never a mixture, and replay must reach the
#	unrelated file: the writes' records must not make the clone's record
#	fail.
#
# STRATEGY:
#	1. Create a pool on a dm-log-writes device.
#	2. Run the "namedclone" scenario of tmpfile_crash, marking the log at
#	   its START barrier and after it acknowledges.
#	3. Replay the log to each recorded FLUSH/FUA between the marks and
#	   to the ACK mark; import a copy of each state and verify it.
#

verify_runnable "global"

log_assert "Clone over a new named file, crash states: namedclone_indirect"
log_onexit tmpfile_dmlog_cleanup

# A named file is not published: its log must hold no TX_TMPFILE.
DMLOG_FORBID_RECORD=TX_TMPFILE
tmpfile_dmlog namedclone sa 0

log_pass "Clone over a new named file, crash states: namedclone_indirect"
