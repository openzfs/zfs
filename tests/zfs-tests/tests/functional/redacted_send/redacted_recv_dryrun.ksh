#!/bin/ksh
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
# Copyright (c) 2026 by ConnectWise. All rights reserved.
#

. $STF_SUITE/tests/functional/redacted_send/redacted.kshlib

#
# Description:
# Verify that zfs recv -n reads a redacted send stream, which contains
# DRR_REDACT records, to the end.
#
# Strategy:
# 1. Redact a snapshot with respect to a clone that removed a file, and
#    send it with --redact.
# 2. Confirm the stream contains DRR_REDACT records.
# 3. Confirm zfs recv -n accepts the stream, reports what it would
#    receive, and creates nothing.
#

typeset ds_name="dryrun"
typeset sendfs="$POOL/$ds_name"
typeset clone="$POOL/${ds_name}_clone"
typeset recvfs="$POOL2/$ds_name"
typeset tmpdir="$(get_prop mountpoint $POOL)/tmp"
typeset stream=$(mktemp $tmpdir/stream.XXXX)
typeset out=$(mktemp $tmpdir/out.XXXX)

log_onexit redacted_cleanup $sendfs

log_assert "zfs recv -n accepts a redacted send stream"

setup_dataset $ds_name ''
typeset clone_mnt="$(get_prop mountpoint $clone)"
log_must rm $clone_mnt/f2
log_must zfs snapshot $clone@snap1
log_must zfs redact $sendfs@snap book1 $clone@snap1
log_must eval "zfs send --redact book1 $sendfs@snap >$stream"

log_must eval "zstream dump $stream >$out"
log_must grep -Eq "Total DRR_REDACT records = [1-9]" $out

log_must eval "zfs recv -n -v $recvfs <$stream >$out 2>&1"
log_must grep -q "would receive full stream of $sendfs@snap into $recvfs@snap" \
    $out
log_mustnot grep -q "cannot receive" $out
log_mustnot datasetexists $recvfs

log_pass "zfs recv -n accepts a redacted send stream"
