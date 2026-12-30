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
. $STF_SUITE/tests/functional/direct/dio.kshlib

#
# DESCRIPTION:
#	zfs_write() issues a large O_DIRECT write in chunks of 32M.  When a
#	later chunk fails, write(2) returns the length of the chunks before
#	it, and nothing beyond that length may have changed.
#
# STRATEGY:
#	1. Create a pool with two vdevs, and write and sync a file of 96M.
#	2. Slow down the writes to both vdevs, and overwrite the file with one
#	   Direct I/O write.
#	3. When the blocks of the second chunk have been issued, make the
#	   writes to one of the vdevs fail.
#	4. The write must return 32M.  The file must have the new data up to
#	   there and the old data after it, also after an export and import.
#

verify_runnable "global"

typeset -i MB=1048576
typeset -i CHUNK=256		# blocks of 128K in 32M
typeset DPOOL=testpool_dio_error
typeset WORK=$TEST_BASE_DIR/dio_write_error_chunks
typeset MNT=$WORK/mnt
typeset WRITE_PID=

function cleanup
{
	zinject -c all >/dev/null 2>&1
	[[ -n $WRITE_PID ]] && wait $WRITE_PID
	poolexists $DPOOL && destroy_pool $DPOOL
	rm -rf $WORK
}

function direct_writes
{
	kstat_pool $DPOOL iostats.direct_write_count
}

log_assert "An O_DIRECT write that fails partway returns what it changed"
log_onexit cleanup

log_must mkdir -p $WORK/vdev
log_must dd if=/dev/urandom of=$WORK/A bs=$MB count=96
log_must dd if=/dev/urandom of=$WORK/B bs=$MB count=96
log_must truncate -s 1G $WORK/vdev/file1 $WORK/vdev/file2
log_must zpool create -o cachefile=none -O recordsize=128k -O atime=off \
    -O compression=off -O direct=standard -O mountpoint=$MNT $DPOOL \
    $WORK/vdev/file1 $WORK/vdev/file2
log_must dd if=$WORK/A of=$MNT/file bs=$MB
log_must zpool sync $DPOOL

for v in 1 2; do
	log_must zinject -d $WORK/vdev/file$v -D 200:16 -T write $DPOOL
done
typeset -i before=$(direct_writes)
stride_dd -i $WORK/B -o $MNT/file -b $((96 * MB)) -c 1 -D 2>$WORK/err &
WRITE_PID=$!
typeset -i issued=0
for i in {1..600}; do
	((issued = $(direct_writes) - before))
	((issued >= 2 * CHUNK)) && break
	sleep 0.05
done
log_must zinject -d $WORK/vdev/file2 -e io -T write $DPOOL
wait $WRITE_PID
typeset -i rc=$?
WRITE_PID=
((issued = $(direct_writes) - before))
log_must zinject -c all

log_note "exit status $rc, $issued blocks issued: $(<$WORK/err)"
# Otherwise the fault came too late, and the third chunk was the one to fail
log_must test $issued -eq $((2 * CHUNK))
log_must test $rc -ne 0
log_must grep "short write, wrote $((32 * MB)) bytes" $WORK/err

log_must dd if=$WORK/B of=$WORK/expect bs=$MB count=32
log_must dd if=$WORK/A of=$WORK/expect bs=$MB count=64 skip=32 seek=32
log_must eval "cat $MNT/file | cmp - $WORK/expect"
log_must zpool export $DPOOL
log_must zpool import -o cachefile=none -d $WORK/vdev $DPOOL
log_must eval "cat $MNT/file | cmp - $WORK/expect"

log_pass "An O_DIRECT write that fails partway returns what it changed"
