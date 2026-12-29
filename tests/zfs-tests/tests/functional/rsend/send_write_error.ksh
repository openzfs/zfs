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
. $STF_SUITE/tests/functional/rsend/rsend.kshlib

#
# Description:
# When the kernel's write of a send stream fails part way through,
# zfs send reports the error the write failed with, not EINTR ("signal
# received").
#
# Strategy:
# 1. Create a filesystem of random data, larger than the quota below,
#    with a snapshot.
# 2. Send it, full and with -R, into a named pipe whose reader copies it
#    into a file on a new dataset with a 1 MB quota.  The reader fails
#    with EDQUOT and exits, so the kernel's next write to the pipe fails
#    with EPIPE (SIGPIPE is ignored).  Check that the reader did fail,
#    and that zfs send exits 1 with the write's error (EPIPE, or EIO for
#    a short write), not "signal received".
# 3. On FreeBSD, where the kernel writes to a regular file itself, also
#    send straight into a file on a new 1 MB quota dataset, and check
#    that zfs send exits 1 and reports the quota.
#
# The record dumpers return EINTR when the output function fails, and
# dmu_send_impl() mapped that back to the write's error only for the
# final pending record.  A failure in the main loop came back as EINTR.
#
# The send goes to a named pipe, not a "|" pipeline, because on Linux
# libzfs_core only lets the kernel write to stdout directly when it is
# a FIFO; any other stdout (a regular file, or the socketpair ksh93
# builds pipelines from) goes through the send relay in userland, which
# reports write errors on its own path.  A named pipe reaches the
# kernel's write path on Linux and FreeBSD alike.  On Linux the kernel's
# write to a pipe with no reader also raises SIGPIPE, which kills zfs
# send as it does any writer, so the send runs with SIGPIPE ignored, as
# a caller that wants the error does; the write then fails with EPIPE.
#

verify_runnable "both"

typeset fs=$POOL/write_error
typeset outfs=$POOL/write_error_out
typeset dir fifo err cerr small
typeset -i rc

function cleanup
{
	destroy_dataset $fs -R
	destroy_dataset $outfs -r
	[[ -n $dir ]] && rm -f $fifo $err $cerr
}

#
# new_small NAME: a new dataset with a 1 MB quota and an empty file "out"
# in it, in $small.  Each case gets its own: space freed by removing a
# file is not available again at once, so reusing one dataset could fail
# the shell's own redirection with EDQUOT.
#
function new_small
{
	log_must zfs create -o quota=1m $outfs/$1
	small=$(get_prop mountpoint $outfs/$1)
	log_must touch $small/out
}

#
# check_error CASE PATTERN: zfs send exited $rc with stderr in $err; it
# must have exited 1 with an error matching PATTERN and no EINTR.
#
function check_error
{
	typeset name=$1 pattern=$2

	log_note "$name: zfs send exited $rc: $(cat $err)"
	(( rc == 1 )) || log_fail "$name: zfs send exited $rc, not 1"
	grep -qi "signal received" $err && \
	    log_fail "$name: zfs send reported EINTR, not the write's error"
	grep -Eqi "$pattern" $err || \
	    log_fail "$name: zfs send did not report \"$pattern\""
}

#
# send_to_failing_reader CASE SENDARGS...
#
function send_to_failing_reader
{
	typeset name=$1
	shift
	typeset -i crc

	new_small $name
	cat $fifo >$small/out 2>$cerr &
	typeset pid=$!
	trap '' PIPE
	zfs send "$@" >$fifo 2>$err
	rc=$?
	trap - PIPE
	wait $pid
	crc=$?
	log_note "$name: reader exited $crc: $(cat $cerr)"
	(( crc != 0 )) || log_fail "$name: the reader did not fail"
	# glibc and FreeBSD say "Input/output error", musl "I/O error"
	check_error "$name" "broken pipe|input/output error|i/o error"
}

#
# send_to_file CASE SENDARGS...: straight into a file over quota.
#
function send_to_file
{
	typeset name=$1
	shift

	new_small $name
	zfs send "$@" >$small/out 2>$err
	rc=$?
	check_error "$name" "quota"
}

log_assert "zfs send reports a failed write's error, not EINTR"
log_onexit cleanup

dir=$TEST_BASE_DIR
fifo=$dir/send_write_error.fifo
err=$dir/send_write_error.err
cerr=$dir/send_write_error.cerr

log_must zfs create $fs
log_must dd if=/dev/urandom of=/$fs/file1 bs=1024k count=8
log_must zfs snapshot $fs@a
log_must zfs create $outfs
log_must rm -f $fifo
log_must mkfifo $fifo

send_to_failing_reader pipe_full $fs@a
send_to_failing_reader pipe_replication -R $fs@a

if is_freebsd; then
	send_to_file file_full $fs@a
	send_to_file file_replication -R $fs@a
fi

log_pass "zfs send reports a failed write's error, not EINTR"
