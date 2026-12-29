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
# Copyright (c) 2026, Will Rouesnel <wrouesnel@wrouesnel.com>
#

#
# DESCRIPTION:
#	After zil_commit() crashes a ZIL that already has a log chain and
#	the crashed ZIL frees its log blocks, the on-disk ZIL header must
#	not point at any of them, and a new log chain must not reuse them.
#
# STRATEGY:
#	1. Create a pool with failmode=continue and a file system with
#	   sync=always, write to a file and let the txgs sync, so that the
#	   on-disk ZIL header points at the chain's next log block.
#	2. Make writes and probes fail and write to the file. The log
#	   block write fails, zil_commit() waits for the txg, which writes
#	   the header with that block, fails and suspends the pool.
#	   zil_commit() gets ESHUTDOWN and crashes the ZIL.
#	3. Resume the pool and let a few txgs sync, so that the crashed ZIL
#	   frees its log blocks. Don't touch the file system.
#	4. Check the pool with zdb -b: no log block may be referenced by the
#	   on-disk header and free in the space maps.
#	5. Export and import the pool, so that the header is read back from
#	   disk, fill the freed space, start a new log chain and check the
#	   pool again.
#	6. Repeat with an encrypted file system, which needs its key to
#	   write the zeroed header, and with a volume.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/failmode/failmode.kshlib

verify_runnable "global"

typeset desc="the ZIL header outlives no log block after a zil_commit() crash"

log_assert $desc
log_onexit failmode_sync_cleanup

read -r DISK1 _ <<<"$DISKS"

typeset -r PASSPHRASE="password"
typeset failed=""

# Write 4K to $1. A volume is written directly, so that no copy in the
# page cache is written again later.
function write_4k # target
{
	typeset flags=""

	[[ $1 == /dev/* ]] && is_linux && flags="oflag=direct"
	dd if=/dev/urandom of=$1 bs=4k count=1 conv=notrunc $flags
}

function crash_zil_commit # description target zfs create options
{
	typeset what=$1
	typeset target=$2
	shift 2
	typeset -i i

	log_note "$what"
	log_must zpool create -f -o failmode=continue $TESTPOOL $DISK1
	log_must eval "echo $PASSPHRASE | zfs create -o sync=always $* \
	    $TESTPOOL/$TESTFS"
	[[ $target == /dev/* ]] && block_device_wait $target

	# start the ZIL chain, then let the header with its next block reach
	# disk
	log_must write_4k $target
	for i in {1..3}; do
		sync_pool $TESTPOOL
	done

	typeset -i crash_before=$(kstat zil.zil_commit_error_count)

	zinject -d $DISK1 -e io -T write $TESTPOOL
	zinject -d $DISK1 -e nxio -T probe $TESTPOOL

	# with failmode=continue the write fails once the pool suspends
	write_4k $target &
	typeset -i pid=$!

	log_note "waiting for pool to suspend"
	typeset -i tries=10
	until [[ $(kstat_pool $TESTPOOL state) == "SUSPENDED" ]] ; do
		if ((tries-- == 0)); then
			log_fail "pool didn't suspend"
		fi
		sleep 1
	done

	log_must zinject -c all
	log_must zpool clear $TESTPOOL
	wait $pid
	log_note "write returned $?"

	# the ZIL must have seen the error
	log_must test $(kstat zil.zil_commit_error_count) -gt $crash_before

	# let the crashed ZIL free its blocks and restart
	for i in {1..6}; do
		sync_pool $TESTPOOL
	done

	if ! zdb -b $TESTPOOL; then
		log_note "$what: zdb -b found errors"
		failed="$failed${failed:+, }$what"
		log_must zpool destroy $TESTPOOL
		return
	fi

	# read the header back from disk, reuse the freed space and start a
	# new log chain from the header
	log_must zpool export $TESTPOOL
	log_must zpool import $TESTPOOL
	if [[ $* == *encryption* ]]; then
		log_must eval "echo $PASSPHRASE | zfs mount -l \
		    $TESTPOOL/$TESTFS"
	fi
	[[ $target == /dev/* ]] && block_device_wait $target
	for i in {1..500}; do
		echo $i > /$TESTPOOL/small.$i || log_fail "write small.$i"
	done
	sync_pool $TESTPOOL
	log_must write_4k $target
	for i in {1..3}; do
		sync_pool $TESTPOOL
	done
	log_must zdb -b $TESTPOOL

	log_must zpool destroy $TESTPOOL
}

crash_zil_commit "file system" /$TESTPOOL/$TESTFS/datafile
crash_zil_commit "encrypted file system" /$TESTPOOL/$TESTFS/datafile \
    -o encryption=on -o keyformat=passphrase
crash_zil_commit "volume" $ZVOL_DEVDIR/$TESTPOOL/$TESTFS -V 64m

[[ -z $failed ]] || log_fail "stale ZIL header: $failed"

log_pass $desc
