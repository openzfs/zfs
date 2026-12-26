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
# Copyright (c) 2026 by Will Rouesnel. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
#	The holder of a lease on a file is told before "zfs rollback" or
#	"zfs receive -F" replaces the contents.
#
# STRATEGY:
#	For a rollback and for a forced receive:
#	1. A process has a read lease and gives it up 2 seconds after it was
#	   told.  Until then the file has its old contents, afterwards the new
#	   ones.
#	2. New leases can be taken again.
#	3. A process keeps its lease.  The operation waits for it, and can be
#	   ended with a signal.  Nothing has changed, new leases can be taken,
#	   and a receive leaves nothing behind.
#	4. A process keeps its lease.  The operation goes on after the kernel's
#	   lease break time.
#

verify_runnable "global"

SRC=$TESTPOOL/lease.src
DST=$TESTPOOL/lease.dst
STATE=$TEST_BASE_DIR/lease_recall.$$
STREAM=$TEST_BASE_DIR/lease_recall.stream.$$
BREAK=/proc/sys/fs/lease-break-time
HOLD="python3 $STF_SUITE/tests/functional/lease/lease_hold.py"
oldbreak=$(<$BREAK)

function cleanup
{
	stop_holder
	echo $oldbreak > $BREAK
	datasetexists $SRC && destroy_dataset $SRC -r
	datasetexists $DST && destroy_dataset $DST -r
	rm -rf $STATE $STREAM
}

function stop_holder
{
	[[ -d $STATE ]] && touch $STATE/stop
	[[ -n $holder ]] && wait $holder
	holder=
}

# Wait up to $2 seconds for file $1.
function wait_file
{
	typeset -i i
	for ((i = 0; i < $2 * 10; i++)); do
		[[ -e $1 ]] && return 0
		sleep 0.1
	done
	return 1
}

# File $FS/file has "new", and an operation will replace that with "old".
function prepare # rollback|receive
{
	datasetexists $SRC && log_must destroy_dataset $SRC -r
	datasetexists $DST && log_must destroy_dataset $DST -r
	log_must zfs create $SRC
	log_must eval "echo old > /$SRC/file"
	log_must zfs snapshot $SRC@1
	if [[ $1 == rollback ]]; then
		FS=$SRC
	else
		FS=$DST
		log_must eval "zfs send $SRC@1 | zfs receive $DST"
		log_must zfs snapshot $SRC@2
		log_must eval "zfs send -i @1 $SRC@2 > $STREAM"
	fi
	log_must eval "echo new > /$FS/file"
}

function replace # rollback|receive
{
	if [[ $1 == rollback ]]; then
		exec zfs rollback $FS@1
	else
		exec zfs receive -F $FS < $STREAM
	fi
}

function hold # release|keep
{
	rm -rf $STATE
	log_must mkdir $STATE
	$HOLD /$FS/file $STATE $1 &
	holder=$!
	wait_file $STATE/ready 10 || log_fail "no lease"
}

function has # file contents
{
	[[ $(<$1) == $2 ]] || log_fail "$1 has '$(<$1)', not '$2'"
}

log_assert "Leases are recalled before a rollback or a receive"
log_onexit cleanup

for op in rollback receive; do
	log_note "$op: the lease is given up"
	prepare $op
	hold release
	log_must eval "(replace $op)"
	[[ -e $STATE/told ]] || log_fail "$op: the holder wasn't told"
	has $STATE/told new
	has $STATE/later new
	has /$FS/file old
	stop_holder
	log_must setlease /$FS/other

	log_note "$op: interrupted"
	prepare $op
	hold keep
	(replace $op) &
	pid=$!
	wait_file $STATE/told 10 || log_fail "$op: the holder wasn't told"
	sleep 2
	log_must kill -0 $pid
	has /$FS/file new
	log_must kill -TERM $pid
	SECONDS=0
	wait $pid && log_fail "$op: not interrupted"
	((SECONDS < 10)) || log_fail "$op: ended only after $SECONDS s"
	has /$FS/file new
	log_must setlease /$FS/other
	log_mustnot zfs list $FS/%recv
	stop_holder
	log_must eval "(replace $op)"
	has /$FS/file old

	log_note "$op: the lease isn't given up"
	prepare $op
	log_must eval "echo 3 > $BREAK"
	hold keep
	SECONDS=0
	log_must eval "(replace $op)"
	log_note "$op took $SECONDS s"
	((SECONDS >= 2 && SECONDS < 30)) || log_fail "$op took $SECONDS s"
	has $STATE/told new
	has /$FS/file old
	stop_holder
	log_must setlease /$FS/other
	log_must eval "echo $oldbreak > $BREAK"
done

log_pass "Leases are recalled before a rollback or a receive"
