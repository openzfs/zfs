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

. $STF_SUITE/tests/functional/casenorm/casenorm.kshlib

verify_runnable "global"

# An unhashed dentry makes procfs append " (deleted)" to a live file.
function check_fd
{
	typeset target

	target=$(readlink /proc/$$/fd/3) || return 1
	[[ "$target" == "$1" ]] && return 0
	log_note "Expected '$1', got '$target'"
	return 1
}

log_assert "Open files on a formD filesystem retain their stored names"
log_onexit destroy_testfs
create_testfs "-o casesensitivity=sensitive -o normalization=formD"

dir=$(readlink -f "$TESTDIR") || log_fail "Cannot resolve $TESTDIR"
check_fd "$dir/probe" 3>"$dir/probe" || log_fail "Wrong path after create"
check_fd "$dir/$NAME_C_ORIG" 3>"$dir/$NAME_C_ORIG" ||
    log_fail "Wrong path after NFC create"
check_fd "$dir/$NAME_C_ORIG" 3<"$dir/$NAME_D_ORIG" ||
    log_fail "Wrong path after NFD lookup"

log_pass "Open files retain their stored names"
