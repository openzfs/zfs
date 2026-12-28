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

. $STF_SUITE/tests/functional/slog/slog.kshlib

#
# DESCRIPTION:
#	Adjacent deferred writes share a log record and replay byte for byte.
#
# STRATEGY:
#	1. Use a slog so the writes are logged with their data.
#	2. Freeze the pool and fsync a sequence of odd-sized writes.
#	3. Check that fewer records than writes were logged.  Replay and
#	   compare the contents, including the last partial log block.
#

verify_runnable "global"

log_assert "Consecutive small writes share log records and replay intact."
log_onexit cleanup
log_must setup

log_must zpool create $TESTPOOL $VDEV log mirror $LDEV
log_must zfs create -o compression=off -o recordsize=128k $TESTPOOL/$TESTFS
log_must mkdir -p $TESTDIR
log_must dd if=/dev/urandom of=$TESTDIR/src bs=511 count=512

# Create the ZIL header before freezing.  The short writes each need a
# padding byte on their own, but there is no padding between file offsets.
log_must dd if=/dev/zero of=/$TESTPOOL/$TESTFS/sync bs=1 count=1 conv=fsync
log_must zpool freeze $TESTPOOL
log_must dd if=$TESTDIR/src of=/$TESTPOOL/$TESTFS/file bs=511 conv=fsync
log_must zfs unmount $TESTPOOL/$TESTFS
log_must eval "zdb -ivvvvv $TESTPOOL/$TESTFS >$TESTDIR/log"
typeset -i writes=$(grep -acE "TX_WRITE +len" $TESTDIR/log)
log_note "$writes log records for 512 writes"
log_must test $writes -gt 0 -a $writes -lt 512

log_must zpool export $TESTPOOL
log_must zpool import -f -d $VDIR $TESTPOOL
log_must cmp $TESTDIR/src /$TESTPOOL/$TESTFS/file

log_pass "Consecutive small writes shared log records and replayed intact."
