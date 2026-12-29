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

. $STF_SUITE/tests/functional/slog/slog.kshlib

#
# DESCRIPTION:
#	A range of a volume that was zeroed with a synchronous write-zeroes
#	request reads as zeroes after a crash, also when a transaction group
#	synced while the request was running.
#
# STRATEGY:
#	1. Write random data in the middle of a volume with sync=always, and
#	   export and import the pool so that its metadata isn't cached.  The
#	   volume is large because a read near its start, such as udev's,
#	   prefetches the indirect blocks of the next 128M.
#	2. Delay the pool's reads, and zero a range in the background.  The
#	   request has to read an indirect block before it can free the range.
#	3. Sync the pool meanwhile, and let the request finish.
#	4. Copy the pool's device: this is what a crash would leave.  Nothing
#	   may sync before the copy, so the txg timeout is raised, and the
#	   volume is held open, because its last close waits for a sync.
#	   (zpool freeze can't be used, it waits for the delayed read.)
#	5. Import the copy, which replays the log.
#	6. Verify that the range reads as zeroes and the rest is unchanged.
#

verify_runnable "global"

typeset volume=$ZVOL_DEVDIR/$TESTPOOL/$TESTVOL
typeset expected=$TEST_BASE_DIR/slog_replay_volume_zero.expected
typeset vdev=${VDEV%% *}
typeset crashed=$VDIR/crashed
typeset pid

function cleanup_zero
{
	zinject -c all
	[[ -n $pid ]] && wait $pid
	exec 9<&-
	restore_tunable TXG_TIMEOUT
	rm -f $expected
	cleanup
}

log_assert "A zeroed range of a volume reads as zeroes after a crash"
log_must save_tunable TXG_TIMEOUT
log_onexit cleanup_zero
log_must setup

if blkdiscard --help | grep -q '\-\-force'; then
	zerocmd='blkdiscard --force -z'
else
	zerocmd='blkdiscard -z'
fi

log_must zpool create -O compression=off $TESTPOOL $vdev
log_must zfs create -s -V 1G -o volblocksize=16k -o sync=always \
    $TESTPOOL/$TESTVOL
block_device_wait $volume
log_must dd if=/dev/urandom of=$expected bs=1M count=32
log_must dd if=$expected of=$volume bs=1M seek=512
log_must dd if=/dev/zero of=$expected bs=1M count=16 seek=8 conv=notrunc

log_must_busy zpool export $TESTPOOL
log_must zpool import -d $VDIR $TESTPOOL
block_device_wait $volume

exec 9<$volume
log_must set_tunable32 TXG_TIMEOUT 600
# So that the sync below has nothing to read.
log_must dd if=/dev/urandom of=$volume bs=16k count=1
sync_pool $TESTPOOL true
log_must zinject -d $vdev -D 5000:16 -T read $TESTPOOL
$zerocmd -o 520M -l 16M $volume &
pid=$!
sleep 1
sync_pool $TESTPOOL
kill -0 $pid 2>/dev/null || log_note "the range was zeroed before the sync"
log_must wait $pid
pid=""
log_must cp $vdev $crashed
log_must zinject -c all

exec 9<&-
log_must_busy zpool destroy $TESTPOOL
log_must mv $crashed $vdev
log_must zpool import -f -d $VDIR $TESTPOOL
block_device_wait $volume

log_must cmp -n $((32 * 1024 * 1024)) -i 0:$((512 * 1024 * 1024)) \
    $expected $volume

log_pass "A zeroed range of a volume reads as zeroes after a crash"
