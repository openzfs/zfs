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
. $STF_SUITE/tests/functional/block_cloning/block_cloning.kshlib

#
# DESCRIPTION:
# zfs recv refuses a stream that carries the clones feature flag and
# the raw flag together, as an invalid stream, and creates nothing.
#
# STRATEGY:
# 1. Send an encrypted filesystem raw.  The stream has no clones
#    flag.
# 2. Prove the checksum rewrite on this host: noflag over the raw
#    stream changes nothing.
# 3. Set the clones flag in the BEGIN record and recompute the
#    stream checksums with send_clone_refs_rewrite.py.
# 4. zfs recv of the copy fails as an invalid stream and creates no
#    dataset.  The original still receives.
#

verify_runnable "both"

function cleanup
{
	destroy_dataset $POOL/crf -r
	destroy_dataset $POOL2/crf -r
	destroy_dataset $POOL2/crf2 -r
	rm -f $BACKDIR/crf-*
}

log_assert "zfs recv refuses a stream with the clones and raw flags"
log_onexit cleanup

typeset src=$POOL/crf
typeset passphrase="password"
typeset out

log_must eval "echo $passphrase | zfs create -o encryption=on" \
    "-o keyformat=passphrase -o recordsize=128k $src"
typeset mnt=$(get_prop mountpoint $src)
log_must file_write -o create -f $mnt/file1 -b 131072 -c 4 -d R
log_must sync_pool $POOL
log_must zfs snapshot $src@s

log_must eval "zfs send -w $src@s > $BACKDIR/crf-raw"
log_mustnot stream_has_features $BACKDIR/crf-raw clones

log_must stream_rewrite noflag $BACKDIR/crf-raw $BACKDIR/crf-same
log_must cmp $BACKDIR/crf-raw $BACKDIR/crf-same

log_must stream_rewrite clones $BACKDIR/crf-raw $BACKDIR/crf-both
log_must stream_has_features $BACKDIR/crf-both clones
log_must eval "zstream dump $BACKDIR/crf-both > /dev/null"

out=$(zfs recv $POOL2/crf < $BACKDIR/crf-both 2>&1) &&
    log_fail "the receive succeeded: $out"
log_note "zfs recv: $out"
[[ $out == *"invalid backup stream"* ]] ||
    log_fail "the receive did not fail as an invalid stream"
log_mustnot datasetexists $POOL2/crf

log_must eval "zfs recv $POOL2/crf2 < $BACKDIR/crf-raw"
log_must datasetexists $POOL2/crf2

log_pass "zfs recv refuses a stream with the clones and raw flags"
