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

. $STF_SUITE/tests/functional/rsend/rsend.kshlib

#
# Description:
# Verify that zfs recv and zstream reject DRR_OBJECT records that set a
# checksum or compression function on an object that is not a legacy one.
#
# Why this test exists:
# Only the legacy functions, below ZIO_CHECKSUM_LEGACY_FUNCTIONS and
# ZIO_COMPRESS_LEGACY_FUNCTIONS, can be set on an individual object, and
# a sender only puts the inherit values in a DRR_OBJECT record.
# recv_check_drr_object() once checked only that they were below
# ZIO_CHECKSUM_FUNCTIONS and ZIO_COMPRESS_FUNCTIONS.  An object received
# with blake3, sha512, skein, edonr or zstd activates the matching
# feature with its first block, which fails a VERIFY if the receiving
# pool has that feature disabled.
#
# Strategy:
# 1. For each prebuilt stream, made from the genuine zfs send -e stream
#    behind embedded-compress-*.zsend.bz2 (one 4096-byte lz4 file) by
#    changing only the DRR_OBJECT record of that file, object 2, to the
#    checksum SHA512 (11) or ZILOG2 (9), or to the compression ZSTD (16)
#    or LZ4 (15):
#    a. Confirm zstream dump rejects it with the expected message.
#    b. Confirm zfs recv fails with the same message.
#    c. Confirm no dataset is left behind.
# 2. Confirm a genuine stream can still be received under the same name.
#

verify_runnable "both"

typeset dir=$STF_SUITE/tests/functional/rsend
typeset bad=$BACKDIR/object-legacy.zsend
typeset err=$BACKDIR/object-legacy.err
typeset good=$BACKDIR/object-legacy-good.zsend
typeset badrecv=$POOL/badrecv
typeset objsrc=$POOL/objsrc

function cleanup
{
	datasetexists $badrecv && destroy_dataset $badrecv -r
	datasetexists $objsrc && destroy_dataset $objsrc -r
	rm -f $bad $err $good
}
log_onexit cleanup

# check_rejected NAME MESSAGE
function check_rejected
{
	typeset name=$1
	typeset msg=$2

	log_must eval "bzcat <$dir/$name.zsend.bz2 >$bad"

	log_mustnot eval "zstream dump $bad >$err 2>&1"
	log_must grep -q "$msg" $err
	log_note "$name: zstream dump rejected: $(grep DRR_ $err | head -1)"

	datasetexists $badrecv && log_must zfs destroy -r $badrecv
	log_mustnot eval "zfs recv $badrecv <$bad >$err 2>&1"
	log_must grep -q "$msg" $err
	log_note "$name: zfs recv rejected: $(head -1 $err)"
	log_mustnot datasetexists $badrecv
}

log_assert "DRR_OBJECT records with a non-legacy checksum or compression" \
    "are rejected"

log_must mkdir -p $BACKDIR

check_rejected object-checksum-sha512 \
    "DRR_OBJECT has invalid checksum type 11"
check_rejected object-checksum-zilog2 \
    "DRR_OBJECT has invalid checksum type 9"
check_rejected object-compress-zstd \
    "DRR_OBJECT has invalid compression type 16"
check_rejected object-compress-lz4 \
    "DRR_OBJECT has invalid compression type 15"

# A genuine stream still receives under that name.
log_must zfs create $objsrc
typeset mntpnt=$(get_prop mountpoint $objsrc)
log_must eval "printf '%.0sobject data....\\n' {1..256} >$mntpnt/file"
log_must zfs snapshot $objsrc@s
log_must eval "zfs send $objsrc@s >$good"
log_must eval "zstream dump $good >/dev/null"
log_must eval "zfs recv $badrecv <$good"
log_must cmp $mntpnt/file $(get_prop mountpoint $badrecv)/file

log_pass "DRR_OBJECT records with a non-legacy checksum or compression" \
    "are rejected"
