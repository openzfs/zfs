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
# Copyright 2026 Oxide Computer Company
#

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
# A ZIL commit whose cache flush fails must not be reported as done: the
# log block may be only in the disk's volatile write cache.  The commit
# falls back to waiting for the txg, as it does when the log write fails.
# A disk that was already offline doesn't need a flush, so a degraded pool
# commits without falling back.
#
# STRATEGY:
# For a single disk, a mirror, a raidz, and a mirrored log device:
# 1. Create the pool on file vdevs (they always flush, with fsync) and a
#    file system with sync=always.
# 2. Write without injection, and check that no commit fell back.
# 3. Make the flushes of one disk fail, write again, and check that every
#    commit fell back to a txg sync.
# 4. If the vdev is redundant, offline another disk and repeat 2 and 3.
#

verify_runnable "global"

typeset vdev="$TEST_BASE_DIR/flush_error.$$"
typeset -i nwrites=4

function cleanup
{
	zinject -c all >/dev/null 2>&1
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	rm -f $vdev.*
}

# fallbacks: how many ZIL commits have fallen back to a txg sync
function fallbacks
{
	kstat zil.zil_commit_error_count
}

# write_sync: write nwrites blocks, each committed on its own
function write_sync
{
	log_must dd if=/dev/urandom of=/$TESTPOOL/$TESTFS/file bs=8k \
	    count=$nwrites conv=notrunc
}

# check_commits: check fallbacks without, then with, flush errors on a disk
function check_commits # disk what
{
	typeset disk=$1 what=$2 id
	typeset -i before n injected

	log_must zpool sync $TESTPOOL
	before=$(fallbacks)
	write_sync
	n=$(( $(fallbacks) - before ))
	log_note "$what: fallbacks without injection: $n"
	(( n == 0 )) || \
	    log_fail "$what: ZIL fell back with no error injected ($n)"

	id=$(zinject -d $disk -e io -T flush $TESTPOOL | \
	    awk '/Added handler/ { print $3 }')
	[[ -n $id ]] || log_fail "couldn't inject flush errors"
	before=$(fallbacks)
	write_sync
	n=$(( $(fallbacks) - before ))
	injected=$(zinject | awk -v id=$id '$1 == id { print $NF }')
	log_must zinject -c all
	log_note "$what: flushes failed: $injected, fallbacks: $n"
	(( injected > 0 )) || log_fail "$what: no flush failed"
	(( n >= nwrites )) || \
	    log_fail "$what: ZIL reported commits as done ($n)"
}

# check_pool: the first disk gets the flush errors, the second goes offline
function check_pool # what disk offline-disk vdevs...
{
	typeset what=$1 disk=$2 offline=$3
	shift 3

	log_must zpool create -f -o failmode=wait $TESTPOOL "$@"
	log_must zfs create -o sync=always $TESTPOOL/$TESTFS
	write_sync
	check_commits $disk "$what"
	if [[ $offline != none ]]; then
		log_must zpool offline $TESTPOOL $offline
		check_commits $disk "degraded $what"
	fi
	destroy_pool $TESTPOOL
}

log_assert "A ZIL commit whose cache flush fails falls back to a txg sync"
log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $vdev.0 $vdev.1 $vdev.2

check_pool disk $vdev.0 none $vdev.0
check_pool mirror $vdev.0 $vdev.1 mirror $vdev.0 $vdev.1
check_pool raidz $vdev.0 $vdev.1 raidz $vdev.0 $vdev.1 $vdev.2
check_pool "log mirror" $vdev.1 $vdev.2 \
    $vdev.0 log mirror $vdev.1 $vdev.2

log_pass "A ZIL commit whose cache flush fails falls back to a txg sync"
