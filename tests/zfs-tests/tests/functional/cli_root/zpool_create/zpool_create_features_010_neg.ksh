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

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zpool_create/zpool_create.shlib

#
# DESCRIPTION:
#	Verify zpool create rejects unsafe and malformed compatibility files
#	and sanitizes non-printable bytes in error messages.
#
# STRATEGY:
#	1. Verify FIFOs fail promptly without hanging and directories fail.
#	2. Verify files with embedded NUL bytes, 0-byte files, files without a
#	   trailing newline, and files > 16 KiB are rejected.
#	3. Verify relative paths with ".." traversal are rejected.
#	4. Verify empty comma-separated entries are rejected.
#	5. Verify non-ASCII/escape bytes in bad tokens and bad filenames are
#	   sanitized in error output and multiple bad files are space-separated.
#

verify_runnable "global"

function cleanup
{
	datasetexists $TESTPOOL && log_must zpool destroy -f $TESTPOOL
	rm -rf "$COMPAT_DIR"
}

COMPAT_DIR="$TEST_BASE_DIR/compat_neg.$$"

log_onexit cleanup

log_assert "verify invalid and unsafe compatibility files are rejected"

log_must mkdir -p "$COMPAT_DIR"
printf 'async_destroy\n' > "$COMPAT_DIR/valid"

# 1. FIFO must fail promptly (not hang) and directory must be rejected.
log_must mkfifo "$COMPAT_DIR/fifo"
timeout 10 zpool create -f -o compatibility="$COMPAT_DIR/fifo" \
    $TESTPOOL $DISKS >/dev/null 2>&1
rc=$?
if [[ $rc -eq 0 || $rc -eq 124 ]]; then
	log_fail "FIFO compat file returned $rc (expected non-zero, no hang)"
fi

log_mustnot zpool create -f -o compatibility="$COMPAT_DIR" $TESTPOOL $DISKS

# 2. Embedded NULs, empty file, missing trailing newline, and > 16 KiB file.
printf 'async_destroy\n\000garbage\n' > "$COMPAT_DIR/nul_mid"
log_mustnot zpool create -f -o compatibility="$COMPAT_DIR/nul_mid" \
    $TESTPOOL $DISKS

printf '\000\n' > "$COMPAT_DIR/nul_only"
log_mustnot zpool create -f -o compatibility="$COMPAT_DIR/nul_only" \
    $TESTPOOL $DISKS

: > "$COMPAT_DIR/empty"
log_mustnot zpool create -f -o compatibility="$COMPAT_DIR/empty" \
    $TESTPOOL $DISKS

printf 'async_destroy' > "$COMPAT_DIR/no_nl"
log_mustnot zpool create -f -o compatibility="$COMPAT_DIR/no_nl" \
    $TESTPOOL $DISKS

awk 'BEGIN {
	printf "async_destroy #"
	for (i = 0; i < 16369; i++)
		printf "a"
	printf "\n"
}' > "$COMPAT_DIR/over_max"
log_mustnot zpool create -f -o compatibility="$COMPAT_DIR/over_max" \
    $TESTPOOL $DISKS

# 3. Relative path traversal with ".." must be rejected.
log_mustnot zpool create -f -o compatibility="../valid" $TESTPOOL $DISKS
log_mustnot zpool create -f \
    -o compatibility="../../../../../../..$COMPAT_DIR/valid" \
    $TESTPOOL $DISKS

# 4. Empty comma-separated entries must be rejected.
log_mustnot zpool create -f -o compatibility="," $TESTPOOL $DISKS
log_mustnot zpool create -f -o compatibility=",,," $TESTPOOL $DISKS
log_mustnot zpool create -f -o compatibility="$COMPAT_DIR/valid," \
    $TESTPOOL $DISKS
log_mustnot zpool create -f -o compatibility=",$COMPAT_DIR/valid" \
    $TESTPOOL $DISKS
log_mustnot zpool create -f \
    -o compatibility="$COMPAT_DIR/valid,,$COMPAT_DIR/valid" \
    $TESTPOOL $DISKS

# 5. Error sanitization and multi-file error formatting.
printf 'async_destroy \200\377\033[31mbad\n' > "$COMPAT_DIR/nonascii"
err=$(zpool create -f -o compatibility="$COMPAT_DIR/nonascii" \
    $TESTPOOL $DISKS 2>&1)
rc=$?
[[ $rc -ne 0 ]] || log_fail "expected failure on non-ASCII bad token"
esc=$(printf '\033')
[[ "$err" != *"$esc"* ]] || log_fail "raw ESC leaked in bad-token error: $err"
[[ "$err" == *"???[31mbad"* ]] || \
    log_fail "unexpected sanitized token output: $err"

badname=$(printf 'bad\033[31mfile')
err=$(zpool create -f -o compatibility="$badname" $TESTPOOL $DISKS 2>&1)
rc=$?
[[ $rc -ne 0 ]] || log_fail "expected failure on bad filename with ESC"
[[ "$err" != *"$esc"* ]] || log_fail "raw ESC leaked in bad-file error: $err"
[[ "$err" == *"bad?[31mfile"* ]] || \
    log_fail "unexpected sanitized filename output: $err"

err=$(zpool create -f \
    -o compatibility="$COMPAT_DIR/missing1,$COMPAT_DIR/missing2" \
    $TESTPOOL $DISKS 2>&1)
rc=$?
[[ $rc -ne 0 ]] || log_fail "expected failure on multiple missing files"
[[ "$err" == *"$COMPAT_DIR/missing1 $COMPAT_DIR/missing2"* ]] || \
    log_fail "expected space-separated bad filenames in error: $err"

log_pass "invalid and unsafe compatibility files are rejected"
