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
# Copyright (c) 2026, iXsystems, Inc.
#

. $STF_SUITE/tests/functional/content_generation/content_generation.kshlib

#
# DESCRIPTION:
#	zfs rewrite -P keeps the logical birth of the blocks it writes, on the
#	claim that their data is unchanged.  The content generation must not
#	rely on that claim: a physical rewrite in the same txg as a change to
#	the block, before or after it, must still change the value.
#
# STRATEGY:
#	1. In a dataset without compression, so that zeros are written as
#	   data, write a one-block file and sync.
#	2. With txgs held, truncate the file to 0, extend it back and rewrite
#	   it with zfs rewrite -P: after a sync it holds zeros and its value
#	   has changed.
#	3. The same with the block punched instead of truncated.
#	4. With txgs held, rewrite the file with zfs rewrite -P and then write
#	   part of the block: after a sync the value has changed.
#

verify_runnable "global"

typeset fs=$TESTPOOL/cgen_rewrite
typeset zeros=$TEST_BASE_DIR/cgen_rewrite.zeros

function cleanup
{
	cgen_release_txgs
	datasetexists $fs && destroy_dataset $fs -r
	rm -f $zeros
}
log_onexit cleanup

#
# Note whether a physical rewrite kept the logical birth of a block whose
# content it replaced: births are "B=logical/physical".  Only then does the
# step test the value's own rule; an upstream fix of zfs rewrite would make
# the block a hole or give it a new logical birth instead.
#
function note_mechanism # file what
{
	typeset b=$(cgen_births $fs $1)

	if [[ $b == B=+([0-9])/+([0-9]) ]] && \
	    [[ ${b#B=} != ${b#B=*/}/${b#B=*/} ]]; then
		log_note "$2: the rewrite kept the logical birth ($b)"
	else
		log_note "$2: the rewrite did not keep a logical birth ($b)"
	fi
}

#
# Write a new one-block file, sync, and set CGEN to its value.
#
function one_block # file
{
	log_must dd if=/dev/urandom of=$1 bs=128k count=1 status=none
	cgen_synced $1
}

log_assert "A physical rewrite does not keep the value of changed content"

log_must zfs create -o compression=off -o atime=off -o recordsize=128k $fs
typeset f=$(get_prop mountpoint $fs)/file
log_must dd if=/dev/zero of=$zeros bs=128k count=1 status=none

# 2. A truncation and an extension, then a physical rewrite.
one_block $f
typeset v0=$CGEN
cgen_hold_txgs $TESTPOOL
log_must truncate -s 0 $f
log_must truncate -s 131072 $f
log_must zfs rewrite -P $f
cgen_release_txgs
cgen_synced $f
log_must cmp -s $f $zeros
note_mechanism $f "truncation"
[[ $CGEN != $v0 ]] || \
    log_fail "zeros rewritten after a truncation kept the value"

# 3. A punched block, then a physical rewrite.
one_block $f
v0=$CGEN
cgen_hold_txgs $TESTPOOL
log_must cgen_punch $f 0 131072
log_must zfs rewrite -P $f
cgen_release_txgs
cgen_synced $f
log_must cmp -s $f $zeros
note_mechanism $f "punch"
[[ $CGEN != $v0 ]] || log_fail "a punched block rewritten kept the value"

# 4. A physical rewrite, then a write into the block, which clears the
# rewrite.
one_block $f
v0=$CGEN
cgen_hold_txgs $TESTPOOL
log_must zfs rewrite -P $f
log_must dd if=/dev/urandom of=$f bs=4k count=1 seek=7 conv=notrunc \
    status=none
cgen_release_txgs
cgen_synced $f
[[ $CGEN != $v0 ]] || log_fail "a write after a rewrite kept the value"

log_pass "A physical rewrite does not keep the value of changed content"
