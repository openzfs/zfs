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
#	Reading the content generation does not wait for a writer.  While a
#	write holds part of the file, before it has changed anything, the read
#	fails with EAGAIN at once.  A reader of the file does not keep the
#	value from being read.
#
# STRATEGY:
#	1. Write a one-block file and sync, then export and import the pool,
#	   so that the block is read from disk again, and read the value, so
#	   that the file's metadata is cached.
#	2. Delay every read from the pool's disk with zinject, and overwrite
#	   part of the block in the background: the write holds its range of
#	   the file while it waits for the block.
#	3. While the write still waits, reading the value fails with EAGAIN
#	   in much less time than the delay.
#	4. Clear the delay, which lets the write end once the read already
#	   delayed completes: after a sync the value is new.
#	5. Uncache the block again and read the file in the background with
#	   reads delayed: while the reader waits, the value reads at once.
#

verify_runnable "global"

typeset f=$TESTDIR/file
typeset vdev=${DISKS%% *}
typeset -i delay_ms=10000
typeset writer="" reader=""

function cleanup
{
	zinject -c all >/dev/null 2>&1
	[[ -n $writer ]] && wait $writer 2>/dev/null
	[[ -n $reader ]] && wait $reader 2>/dev/null
	rm -f $f
}
log_onexit cleanup

log_assert "Reading the content generation does not wait for writers"

# 1. A one-block file whose block is not cached.
log_must dd if=/dev/urandom of=$f bs=128k count=1 status=none
log_must zpool sync $TESTPOOL
log_must zpool export $TESTPOOL
log_must zpool import $TESTPOOL
cgen_synced $f
typeset v0=$CGEN

# 2. A write that holds its range while it waits for the disk.
log_must zinject -d $vdev -D $delay_ms:1 -T read $TESTPOOL
dd if=/dev/urandom of=$f bs=4k count=1 seek=5 conv=notrunc status=none &
writer=$!

# 3. EAGAIN, at once, while the writer waits: poll for at most half the
# delay.
typeset -F start=$SECONDS t0 dt
typeset v=""
while ((SECONDS - start < delay_ms / 2000)); do
	t0=$SECONDS
	v=$(cgen $f)
	((dt = SECONDS - t0))
	((dt < 3)) || log_fail "reading the value took $dt s while written"
	[[ $v == EAGAIN ]] && break
	sleep 0.1
done
[[ $v == EAGAIN ]] || log_fail "no EAGAIN while the file was written: $v"
kill -0 $writer 2>/dev/null || \
    log_fail "the write ended before the read: it did not wait for the disk"

# 4. The delayed read completes, the write ends, and its change reaches the
# value.
log_must zinject -c all
wait $writer || log_fail "the write failed"
writer=""
cgen_synced $f
[[ $CGEN != $v0 ]] || log_fail "the write kept the value"

# 5. A reader that waits for the disk holds its range for reading only.
v0=$CGEN
log_must zpool export $TESTPOOL
log_must zpool import $TESTPOOL
cgen_synced $f
log_must zinject -d $vdev -D $delay_ms:1 -T read $TESTPOOL
dd if=$f of=/dev/null bs=128k status=none &
reader=$!
# Wait until the reader sleeps on the delayed read, holding its range.
function reader_state
{
	awk '/^State:/ { print $2 }' /proc/$reader/status 2>/dev/null
}
typeset -i i=0
while ((i++ < 50)) && [[ $(reader_state) != D ]]; do
	sleep 0.1
done
[[ $(reader_state) == D ]] || log_fail "the reader never waited for the disk"
t0=$SECONDS
v=$(cgen $f)
((dt = SECONDS - t0))
kill -0 $reader 2>/dev/null || \
    log_fail "the read ended before the check: it did not wait for the disk"
[[ $v == $CGEN ]] || log_fail "a waiting reader made the value $v"
((dt < 3)) || log_fail "reading the value took $dt s while read"
log_must zinject -c all
wait $reader || log_fail "the read failed"
reader=""

log_pass "Reading the content generation does not wait for writers"
