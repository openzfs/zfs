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
#	On a pool from which no device was removed, the content generation of
#	a clean file stays available while the block that holds its dnode is
#	being written out for another file.
#
# STRATEGY:
#	1. Create files until two have dnodes in the same block, and write and
#	   sync the first.
#	2. Delay writes to the pool's disk, write the other file and sync in
#	   the background, so that the shared block is written for seconds.
#	3. While the sync runs, every read of the first file's value returns
#	   its value.
#

verify_runnable "global"

typeset fs=$TESTPOOL/cgen_neighbour
typeset vdev=${DISKS%% *}
typeset syncer=""

function cleanup
{
	zinject -c all >/dev/null 2>&1
	[[ -n $syncer ]] && wait $syncer 2>/dev/null
	datasetexists $fs && destroy_dataset $fs -r
}
log_onexit cleanup

log_assert "A busy neighbour does not hide a clean file's content generation"

[[ $(get_pool_prop feature@device_removal $TESTPOOL) == active ]] && \
    log_unsupported "a device removal is active on $TESTPOOL"

# 1. Two files with dnodes in one block of 32 dnodes of 512 bytes.  Each
# CPU allocates object numbers from its own run of consecutive ones, so
# among many new files some two share a block.
log_must zfs create -o atime=off -o dnodesize=legacy $fs
typeset dir=$(get_prop mountpoint $fs)
typeset clean="" busy="" n
typeset -i block
typeset -A first
for n in {1..256}; do
	log_must touch $dir/f$n
	((block = $(stat -c %i $dir/f$n) / 32))
	if [[ -n ${first[$block]} ]]; then
		clean=${first[$block]}
		busy=$dir/f$n
		break
	fi
	first[$block]=$dir/f$n
done
[[ -n $busy ]] || log_unsupported "no two of 256 new files share a dnode block"
log_must dd if=/dev/urandom of=$clean bs=128k count=1 status=none
cgen_synced $clean
typeset v0=$CGEN

# 2. A slow write-out of the neighbour.
log_must zinject -d $vdev -D 300:1 -T write $TESTPOOL
log_must dd if=/dev/urandom of=$busy bs=128k count=16 status=none
zpool sync $TESTPOOL &
syncer=$!

# 3. The clean file's value throughout.
typeset -i reads=0
typeset v
while kill -0 $syncer 2>/dev/null; do
	v=$(cgen $clean)
	[[ $v == $v0 ]] || \
	    log_fail "the clean file's value was $v while its neighbour synced"
	((reads++))
	sleep 0.05
done
log_must zinject -c all
wait $syncer || log_fail "zpool sync failed"
syncer=""
((reads >= 10)) || log_fail "only $reads reads during the sync"
log_note "$reads reads during the sync"

log_pass "A busy neighbour does not hide a clean file's content generation"
