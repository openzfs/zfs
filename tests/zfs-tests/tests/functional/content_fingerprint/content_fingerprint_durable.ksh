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

. $STF_SUITE/tests/functional/content_fingerprint/content_fingerprint.kshlib

#
# DESCRIPTION:
#	A block pointer names its block only once the txg that wrote it is on
#	disk: the next import numbers a lost txg again and may put other data
#	at the same address.  So the content fingerprint is EAGAIN while any
#	top-level block pointer of the file was born, logically or
#	physically, above the last txg on disk.  A frozen pool keeps syncing
#	txgs in memory but writes no uberblock past its freeze txg, so a file
#	changed after the freeze stays EAGAIN once it is clean, and an export
#	and import bring back the content and values from before the freeze.
#
# STRATEGY:
#	1. In a dataset with sync=disabled, so that the intent log holds no
#	   change for the import to replay, create a file to change, a file
#	   to leave alone, and one-block files, whose data block pointer is
#	   their top-level one.
#	2. Freeze the pool and overwrite the first file: after each of several
#	   syncs it is EAGAIN, and the untouched file keeps its value.
#	3. Rewrite a one-block file with zfs rewrite -P, which gives its block
#	   a new physical birth and keeps the logical one: EAGAIN after a sync.
#	4. Clone a one-block file over another: the clone keeps the source
#	   block's physical birth, from before the freeze, and takes a new
#	   logical one: EAGAIN after a sync.
#	5. Export and import, which ends the freeze: every file has its content
#	   and value from before the freeze, without a sync.
#	6. Change the file again, in txgs numbered like the lost ones: once
#	   synced, it has a new value.
#

verify_runnable "global"

typeset ds=$TESTPOOL/$TESTFS/cfp_durable
typeset frozen=""

function cleanup
{
	poolexists $TESTPOOL || log_must zpool import $TESTPOOL
	# Only an export ends a freeze.
	if [[ -n $frozen ]]; then
		log_must zpool export $TESTPOOL
		log_must zpool import $TESTPOOL
	fi
	datasetexists $ds && destroy_dataset $ds
	rm -rf "${TESTDIR:?}"/*
}
log_onexit cleanup

log_assert "The content fingerprint is EAGAIN until its blocks' txg is on disk"

# 1. Without dedup or a nopwrite checksum a rewrite allocates a new block,
# and 64K in 128K records is one block.
log_must zfs create -o sync=disabled -o checksum=fletcher4 -o dedup=off \
    -o recordsize=128k $ds
typeset dir=$(get_prop mountpoint $ds)
typeset changed=$dir/changed
typeset untouched=$dir/untouched
typeset single=$dir/single
typeset src=$dir/src
typeset clone=$dir/clone
log_must dd if=/dev/urandom of=$changed bs=128k count=4 status=none
log_must dd if=/dev/urandom of=$untouched bs=128k count=4 status=none
log_must dd if=/dev/urandom of=$single bs=64k count=1 status=none
log_must dd if=/dev/urandom of=$src bs=64k count=1 status=none
log_must dd if=/dev/urandom of=$clone bs=64k count=1 status=none
log_must zpool sync $TESTPOOL
typeset f
typeset -i levels
for f in $single $clone; do
	levels=$(zdb -dddd $ds $(stat -c %i $f) | \
	    awk '$1 == "Object" { getline; print $2; exit }')
	((levels == 1)) || log_fail "$f has $levels levels, not 1"
done
typeset -A v0 d0
for f in $changed $untouched $single $clone; do
	cfp_synced $f
	v0[$f]=$CFP
	d0[$f]=$(xxh128digest $f)
done

# 2. zpool freeze returns once its freeze txg is synced, so the overwrite
# goes to a later txg, which each sync completes in memory only.
log_must zpool freeze $TESTPOOL
frozen=1
log_must dd if=/dev/urandom of=$changed bs=128k count=4 conv=notrunc \
    status=none
for i in 1 2 3; do
	log_must zpool sync $TESTPOOL
	cfp_expect EAGAIN $changed
	cfp_expect ${v0[$untouched]} $untouched
done

# 3. A new physical birth.
log_must zfs rewrite -P $single
log_must zpool sync $TESTPOOL
cfp_expect EAGAIN $single
[[ $(xxh128digest $single) == ${d0[$single]} ]] || \
    log_fail "zfs rewrite -P changed the content"

# 4. A new logical birth only.
log_must clonefile -c $src $clone
log_must zpool sync $TESTPOOL
cfp_expect EAGAIN $clone
[[ $(xxh128digest $clone) == $(xxh128digest $src) ]] || \
    log_fail "the clone does not hold the source's bytes"

# 5. The import finds the pool as it was at the freeze txg.
log_must zpool export $TESTPOOL
frozen=""
log_must zpool import $TESTPOOL
for f in $changed $untouched $single $clone; do
	cfp_expect ${v0[$f]} $f
	[[ $(xxh128digest $f) == ${d0[$f]} ]] || \
	    log_fail "$f: a change after the freeze survived the import"
done

# 6. A change in reused txgs.
log_must dd if=/dev/urandom of=$changed bs=128k count=4 conv=notrunc \
    status=none
cfp_synced $changed
[[ $CFP != ${v0[$changed]} ]] || log_fail "a change in reused txgs kept it"

log_pass "The content fingerprint is EAGAIN until its blocks' txg is on disk"
