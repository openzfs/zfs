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
#	A block pointer names its block only once the txg that wrote it is on
#	disk: the next import numbers a lost txg again and may write other
#	data in it.  So the content generation is EAGAIN while any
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
#	6. Change the file again after the import, which numbers new txgs like
#	   the lost ones: once synced, its value is not the one from before the
#	   freeze.
#	7. Without a freeze, fail the uberblock writes of a second pool so that
#	   it suspends once a changed file's dnode is clean and before its txg
#	   counts as synced: the changed file is EAGAIN, an untouched one keeps
#	   its value, and after zpool clear the change has a new value.
#

verify_runnable "global"

typeset ds=$TESTPOOL/$TESTFS/cgen_durable
typeset frozen=""
typeset img=$TEST_BASE_DIR/cgen_durable_ub.img
typeset syncer=""

function cleanup
{
	poolexists $TESTPOOL || log_must zpool import $TESTPOOL
	# Only an export ends a freeze.
	if [[ -n $frozen ]]; then
		log_must zpool export $TESTPOOL
		log_must zpool import $TESTPOOL
	fi
	datasetexists $ds && destroy_dataset $ds
	zinject -c all >/dev/null 2>&1
	if poolexists $TESTPOOL1; then
		[[ $(kstat_pool $TESTPOOL1 state) == SUSPENDED ]] && \
		    log_must zpool clear $TESTPOOL1
		[[ -n $syncer ]] && wait $syncer
		destroy_pool $TESTPOOL1
	fi
	rm -f $img
	cgen_release_txgs
	rm -rf "${TESTDIR:?}"/*
}
log_onexit cleanup

log_assert "The content generation is EAGAIN until its blocks' txg is on disk"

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
	levels=$(cgen_levels $ds $f)
	((levels == 1)) || log_fail "$f has $levels levels, not 1"
done
typeset -A v0 d0
for f in $changed $untouched $single $clone; do
	cgen_synced $f
	v0[$f]=$CGEN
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
	cgen_expect EAGAIN $changed
	cgen_expect ${v0[$untouched]} $untouched
done

# 3. A new physical birth.
log_must zfs rewrite -P $single
log_must zpool sync $TESTPOOL
cgen_expect EAGAIN $single
[[ $(xxh128digest $single) == ${d0[$single]} ]] || \
    log_fail "zfs rewrite -P changed the content"

# 4. A new logical birth only.
log_must clonefile -c $src $clone
log_must zpool sync $TESTPOOL
cgen_expect EAGAIN $clone
[[ $(xxh128digest $clone) == $(xxh128digest $src) ]] || \
    log_fail "the clone does not hold the source's bytes"

# 5. The import finds the pool as it was at the freeze txg.
log_must zpool export $TESTPOOL
frozen=""
log_must zpool import $TESTPOOL
for f in $changed $untouched $single $clone; do
	cgen_expect ${v0[$f]} $f
	[[ $(xxh128digest $f) == ${d0[$f]} ]] || \
	    log_fail "$f: a change after the freeze survived the import"
done

# 6. A change in reused txgs.
log_must dd if=/dev/urandom of=$changed bs=128k count=4 conv=notrunc \
    status=none
cgen_synced $changed
[[ $CGEN != ${v0[$changed]} ]] || log_fail "a change in reused txgs kept it"

# 7. The bound at the last synced txg, without a freeze.
log_must truncate -s $MINVDEVSIZE $img
log_must zpool create -O atime=off -O compression=off $TESTPOOL1 $img
typeset uc=/$TESTPOOL1/changed uu=/$TESTPOOL1/untouched
log_must dd if=/dev/urandom of=$uc bs=128k count=1 status=none
log_must dd if=/dev/urandom of=$uu bs=128k count=1 status=none
cgen_synced $uu $TESTPOOL1
typeset vuu=$CGEN
cgen_synced $uc $TESTPOOL1
typeset vuc=$CGEN
cgen_hold_txgs $TESTPOOL1
log_must dd if=/dev/urandom of=$uc bs=128k count=1 conv=notrunc status=none
log_must zinject -d $img -e io -T write -L uber $TESTPOOL1
zpool sync $TESTPOOL1 &
syncer=$!
typeset -i i=0
until [[ $(kstat_pool $TESTPOOL1 state) == SUSPENDED ]]; do
	((i++ < 300)) || log_fail "$TESTPOOL1 did not suspend"
	sleep 0.1
done
cgen_expect EAGAIN $uc
cgen_expect $vuu $uu
log_must zinject -c all
log_must zpool clear $TESTPOOL1
wait $syncer || log_fail "zpool sync $TESTPOOL1 failed"
syncer=""
cgen_release_txgs
cgen_synced $uc $TESTPOOL1
[[ $CGEN != $vuc ]] || log_fail "the change kept the value"

log_pass "The content generation is EAGAIN until its blocks' txg is on disk"
