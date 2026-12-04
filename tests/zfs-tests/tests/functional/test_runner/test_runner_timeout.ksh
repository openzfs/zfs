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

. "$STF_SUITE/include/libtest.shlib"

#
# DESCRIPTION:
# A test that exceeds its timeout is killed and reported as KILLED.
#
# STRATEGY:
# 1. Run the test runner on a test that sleeps far past a short timeout.
# 2. Check that the runner returns promptly, under a bounded wait.
# 3. Check that the test is reported as KILLED, and that the runner
#    failed.
#

verify_runnable "both"

typeset work
work=$(mktemp -d "$TEST_BASE_DIR/test-runner-timeout.XXXXXX")
typeset runner="$STF_TOOLS/bin/test-runner.py"

function cleanup
{
	log_must rm -rf "$work"
}
log_onexit cleanup

log_assert "A test exceeding its timeout is killed and reported KILLED."
log_must test -d "$work"
log_must mkdir -p "$work/tests/cases"

cat > "$work/tests/cases/sleeper" <<EOF2
#!/bin/sh
exec sleep 300
EOF2
log_must chmod 755 "$work/tests/cases/sleeper"

cat > "$work/tests.run" <<EOF2
[tests/cases]
tests = ['sleeper']
timeout = 3
EOF2

# The runner must not outlive the test by much; bound the wait so that a
# runner that fails to kill the test is reported rather than hanging.
typeset start=$SECONDS
timeout -k 5 60 "$runner" -c "$work/tests.run" -i "$work" \
    -o "$work/out" > "$work/runner.log" 2>&1
typeset status=$?
typeset elapsed=$((SECONDS - start))

log_must sed 's/^/nested-runner: /' "$work/runner.log"
log_note "Runner exited with status $status after ${elapsed}s."

log_must test "$status" -eq 1
log_must test "$elapsed" -lt 30
log_must grep -q '\[KILLED\]' "$work/runner.log"

log_pass "A test exceeding its timeout is killed and reported KILLED."
