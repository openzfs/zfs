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

# DESCRIPTION:
# The logapi functions that every test uses to run its commands report a
# command's success or failure correctly.
#
# STRATEGY:
# 1. Check the status of log_pos and log_neg for commands that succeed
#    and fail.
# 2. Check that log_pos fails a command that succeeds but reports an
#    internal error or an assertion failure.
# 3. Check that log_must_retry retries a command while it fails with the
#    retry keyword, and stops at a failure without it.

. $STF_SUITE/include/libtest.shlib

verify_runnable "both"

typeset WORKDIR=$(mktemp -d $TEST_BASE_DIR/logapi.XXXXXX)
typeset COUNT=$WORKDIR/count

function cleanup
{
	unset -f sleep
	[[ -d $WORKDIR ]] && rm -rf $WORKDIR
}

log_assert "logapi reports the status of the commands it runs"
log_onexit cleanup

# Don't wait out log_must_retry's back-off.
function sleep
{
	return 0
}

function expect_status # <expected status: 0 or 1> <command...>
{
	typeset want=$1
	typeset -i got

	shift
	"$@" >/dev/null 2>&1
	got=$?
	if (( (want == 0 && got != 0) || (want != 0 && got == 0) )); then
		log_fail "'$*' returned $got, expected $want"
	fi
}

# Fail with $2 on stderr on each of the first $1 calls, then succeed.
function fail_n_times # <failures> <message>
{
	typeset -i calls=$(<$COUNT)

	echo $((calls + 1)) > $COUNT
	if (( calls < $1 )); then
		echo "$2" >&2
		return 1
	fi
	return 0
}

function calls
{
	echo $(<$COUNT)
}

expect_status 0 log_pos true
expect_status 1 log_pos false
expect_status 0 log_neg false
expect_status 1 log_neg true

expect_status 1 log_pos eval 'echo "internal error: x" >&2'
expect_status 1 log_pos eval 'echo "assertion failed: x" >&2'

echo 0 > $COUNT
expect_status 0 log_must_retry "busy" 5 fail_n_times 2 "resource busy"
[[ $(calls) == 3 ]] || log_fail "busy command ran $(calls) times, expected 3"

echo 0 > $COUNT
expect_status 1 log_must_retry "busy" 5 fail_n_times 9 "resource busy"
[[ $(calls) == 5 ]] || log_fail "busy command ran $(calls) times, expected 5"

echo 0 > $COUNT
expect_status 1 log_must_retry "busy" 5 fail_n_times 2 "no such file"
[[ $(calls) == 1 ]] || log_fail "failed command ran $(calls) times, expected 1"

log_pass "logapi reports the status of the commands it runs"
