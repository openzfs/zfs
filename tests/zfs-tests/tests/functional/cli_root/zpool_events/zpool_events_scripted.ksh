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

#
# Copyright (c) 2026 by zhaoxi <oracleloyal@gmail.com>. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zpool_events/zpool_events.kshlib

#
# DESCRIPTION:
# 'zpool events -vH' should print each payload member as a name/value
# pair separated by a single tab, without indentation or quoting.
#
# STRATEGY:
# 1. Clear all ZFS events.
# 2. Generate some ZFS events on $TESTPOOL.
# 3. Verify 'zpool events -vH' output is fully scripted.
# 4. Verify 'zpool events -v' retains the non-scripted format.
# 5. Set a user property whose value contains a backslash, a newline and
#    a tab, and verify that 'zpool events -vH' escapes them in the
#    history event.
#

verify_runnable "both"

typeset short_out="$TEST_BASE_DIR/zpool_events_scripted.short.$$"
typeset verbose_out="$TEST_BASE_DIR/zpool_events_scripted.verbose.$$"
typeset plain_out="$TEST_BASE_DIR/zpool_events_scripted.plain.$$"
typeset escape_out="$TEST_BASE_DIR/zpool_events_scripted.escape.$$"
typeset prop="com.example:zpool_events_scripted"
typeset value expected
typeset -i short_count
typeset -i event_count

function cleanup
{
	zfs inherit "$prop" "$TESTPOOL" >/dev/null 2>&1
	rm -f "$short_out" "$verbose_out" "$plain_out" "$escape_out"
}

log_assert "'zpool events -vH' should print scripted payload fields."
log_onexit cleanup

# 1. Clear all ZFS events
log_must zpool events -c

# 2. Generate some ZFS events on $TESTPOOL
for i in {1..$EVENTS_NUM}; do
	log_must zpool clear "$TESTPOOL"
done
# wait a bit to allow the kernel module to process new events
zpool_events_settle

# 3. Verify 'zpool events -vH' output is fully scripted
log_must eval "zpool events -vH > \"$verbose_out\""
log_must eval "zpool events -H > \"$short_out\""

if grep -q '^TIME[[:blank:]]' "$verbose_out"; then
	log_fail "zpool events -vH printed a header line"
fi

if grep -q '^[[:blank:]]' "$verbose_out"; then
	log_fail "zpool events -vH printed an indented line"
fi

if ! awk '
	BEGIN { FS = "\t"; bad = 0 }
	$0 != "" {
		tabs = gsub("\t", "&")
		if (tabs != 1) {
			print "bad tab count on line", NR > "/dev/stderr"
			bad = 1
		}
	}
	END { exit bad }
' "$verbose_out"; then
	log_fail "zpool events -vH lines must contain exactly one tab"
fi

if ! awk -v pool="$TESTPOOL" '
	BEGIN {
		FS = "\t"
		bad = 0
		class_seen = 0
		pool_seen = 0
	}
	$0 != "" && $1 == "class" {
		class_seen = 1
		if ($2 == "" || $2 ~ /"/) {
			print "invalid class line:", $0 > "/dev/stderr"
			bad = 1
		}
	}
	$0 != "" && $1 == "pool" && $2 == pool {
		pool_seen = 1
	}
	END {
		if (!class_seen) {
			print "missing class line" > "/dev/stderr"
			bad = 1
		}
		if (!pool_seen) {
			print "missing pool line for", pool > "/dev/stderr"
			bad = 1
		}
		exit bad
	}
' "$verbose_out"; then
	log_fail "zpool events -vH payload is missing expected fields"
fi

short_count=$(awk 'END { print NR }' "$short_out")
if (( short_count < 1 )); then
	log_fail "zpool events -H did not report any events"
fi

# Each verbose event begins with the same short event line as -H.
event_count=$(awk '
	NR == FNR { short_lines[$0] = 1; next }
	$0 != "" && ($0 in short_lines) { count++ }
	END { print count + 0 }
' "$short_out" "$verbose_out")
if (( event_count < 1 )); then
	log_fail "zpool events -vH did not print any event lines"
fi

# 4. Verify 'zpool events -v' retains the non-scripted format
log_must eval "zpool events -v > \"$plain_out\""

if ! grep -Fq "pool = \"$TESTPOOL\"" "$plain_out"; then
	log_fail "zpool events -v did not print the quoted pool name"
fi

if ! grep -Eq '^[[:blank:]]+[A-Za-z0-9_.]+ = ' "$plain_out"; then
	log_fail "zpool events -v did not print 'name = value' lines"
fi

# 5. Verify that 'zpool events -vH' escapes backslashes, newlines and tabs
log_must zpool events -c
value=$(printf 'a\\b\nc\td')
log_must zfs set "$prop=$value" "$TESTPOOL"
zpool_events_settle
log_must eval "zpool events -vH > \"$escape_out\""

if ! awk '
	BEGIN { bad = 0 }
	$0 != "" {
		tabs = gsub("\t", "&")
		if (tabs != 1) {
			print "bad tab count on line", NR > "/dev/stderr"
			bad = 1
		}
	}
	END { exit bad }
' "$escape_out"; then
	log_fail "zpool events -vH lines must contain exactly one tab"
fi

expected=$(printf 'history_internal_str\t%s=a\\\\b\\nc\\td' "$prop")
if ! grep -Fqx -- "$expected" "$escape_out"; then
	log_note "expected: $expected"
	log_note "got: $(grep -F history_internal_str "$escape_out")"
	log_fail "zpool events -vH did not escape the property value"
fi

log_pass "'zpool events -vH' prints scripted payload fields."
