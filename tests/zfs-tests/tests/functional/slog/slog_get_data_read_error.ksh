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
# Copyright (c) 2026 by the OpenZFS project.  All rights reserved.
#

. $STF_SUITE/tests/functional/slog/slog.kshlib

#
# DESCRIPTION:
#	When zfs_get_data() can't read the data of a WR_NEED_COPY log
#	record, the commit falls back to waiting for the txg to sync.
#
# STRATEGY:
#	1. Freeze the pool, so log records outlive their txg
#	2. Write 4K into a file without syncing it: a WR_NEED_COPY record
#	3. Sync the txg and evict the file's cached data
#	4. Inject checksum errors on reads of the file's block
#	5. fsync: zfs_get_data()'s read fails with ECKSUM, and the fsync
#	   must still return
#

verify_runnable "global"

typeset -i FSYNC_TIMEOUT=60
typeset -i spid=0

function cleanup_fs
{
	zinject -c all
	if ((spid > 0)); then
		kill -0 $spid 2>/dev/null && log_note "fsync is still running"
	fi
	restore_tunable DBUF_CACHE_MAX_BYTES
	restore_tunable DBUF_METADATA_CACHE_MAX_BYTES
	cleanup
}

log_assert "A log record whose data can't be read falls back to a txg sync."
log_onexit cleanup_fs
log_must setup
log_must save_tunable DBUF_CACHE_MAX_BYTES
log_must save_tunable DBUF_METADATA_CACHE_MAX_BYTES

typeset file=/$TESTPOOL/$TESTFS/file

log_must zpool create $TESTPOOL $VDIR/a
log_must zfs create -o compression=off -o recordsize=128k $TESTPOOL/$TESTFS
log_must dd if=/dev/urandom of=$file bs=128k count=1

# Create the ZIL header now, so that the fsync below doesn't sync a txg.
log_must dd if=/dev/zero of=/$TESTPOOL/$TESTFS/sync oflag=sync bs=1 count=1
log_must sync_pool $TESTPOOL

#
# 1. Log records of a frozen pool stay until they are committed.
#
log_must zpool freeze $TESTPOOL

#
# 2. An asynchronous 4K write is logged as WR_NEED_COPY: zfs_get_data()
#    reads its data when the record is committed.
#
log_must dd if=/dev/urandom of=$file bs=4k count=1 conv=notrunc

#
# 3. Sync the write, then evict the file's dbufs and ARC buffers.
#
log_must sync_pool $TESTPOOL
log_must set_tunable64 DBUF_CACHE_MAX_BYTES 4096
log_must set_tunable64 DBUF_METADATA_CACHE_MAX_BYTES 4096
log_must sleep 3
log_must restore_tunable DBUF_CACHE_MAX_BYTES
log_must restore_tunable DBUF_METADATA_CACHE_MAX_BYTES

#
# 4. Fail reads of the file's L0 block with checksum errors.
#
typeset objset=$(printf "%x" $(get_prop objsetid $TESTPOOL/$TESTFS))
typeset object=$(printf "%x" $(get_objnum $file))
log_must zinject -b $objset:$object:0:0 -e checksum -a $TESTPOOL
log_must zpool events -c

#
# 5. fsync.
#
dd if=/dev/null of=$file conv=notrunc,fsync &
spid=$!

typeset -i waited=0
while kill -0 $spid 2>/dev/null; do
	if ((waited++ >= FSYNC_TIMEOUT)); then
		log_fail "fsync hung for ${FSYNC_TIMEOUT}s"
	fi
	sleep 1
done
wait $spid
typeset -i rc=$?
spid=0
log_note "fsync returned $rc after ${waited}s"
log_must [ $rc -eq 0 ]
# The read back must have failed.
log_must eval "zpool events | grep -q ereport.fs.zfs.checksum"
log_must zinject -c all

log_pass "A log record whose data can't be read falls back to a txg sync."
