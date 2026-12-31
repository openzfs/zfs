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
# On a degraded mirror, a disk that takes a ZIL write and then fails a probe
# before the cache flush has the only copy of the log block, maybe only in
# its volatile write cache.  The commit must not be reported as done.
#
# STRATEGY:
# 1. Create a mirror with one disk offline.
# 2. Delay the writes to the other disk, and make its reads and probes fail.
# 3. Start a sync write.  While its log write is delayed, read a file that
#    isn't cached, so that the disk fails a probe and can't be written to.
#    The file is in another file system: with sync=always, a read commits
#    the ZIL first.
# 4. Check that the commit falls back to a txg sync.
#

verify_runnable "global"

typeset vdev="$TEST_BASE_DIR/flush_probe.$$"
typeset done_file="$TEST_BASE_DIR/flush_probe_done.$$"

function cleanup
{
	zinject -c all >/dev/null 2>&1
	poolexists $TESTPOOL && zpool clear $TESTPOOL >/dev/null 2>&1
	wait
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	restore_tunable TXG_TIMEOUT
	rm -f $vdev.* $done_file
}

# fallbacks: how many ZIL commits have fallen back to a txg sync
function fallbacks
{
	kstat zil.zil_commit_error_count
}

# delayed_writes: how many writes the delay injection has matched
function delayed_writes
{
	zinject | awk '$4 == 3000 { n = $NF } END { print n + 0 }'
}

log_assert "A ZIL commit falls back if its disk fails a probe before the flush"
log_onexit cleanup

log_must save_tunable TXG_TIMEOUT
log_must set_tunable64 TXG_TIMEOUT 600

log_must truncate -s $MINVDEVSIZE $vdev.0 $vdev.1
log_must zpool create -f -o failmode=wait -O compression=off \
    -O primarycache=metadata $TESTPOOL mirror $vdev.0 $vdev.1
log_must zfs create -o sync=always $TESTPOOL/$TESTFS
typeset fs=/$TESTPOOL/$TESTFS
log_must dd if=/dev/urandom of=/$TESTPOOL/cold bs=128k count=8
log_must dd if=/dev/urandom of=$fs/file bs=8k count=1
log_must zpool offline $TESTPOOL $vdev.1
log_must zpool sync $TESTPOOL

typeset -i before=$(fallbacks)
log_must eval "zinject -d $vdev.0 -D 3000:1 -T write $TESTPOOL >/dev/null"
log_must eval "zinject -d $vdev.0 -e io -T probe $TESTPOOL >/dev/null"
log_must eval "zinject -d $vdev.0 -e io -T read $TESTPOOL >/dev/null"

( dd if=/dev/urandom of=$fs/file bs=8k count=1 conv=notrunc 2>/dev/null; \
    touch $done_file ) &
# wait for the log write to reach the disk
typeset -i i
for ((i = 0; i < 50; i++)); do
	(( $(delayed_writes) > 0 )) && break
	sleep 0.05
done
(( i < 50 )) || log_fail "the log write didn't reach the disk"
dd if=/$TESTPOOL/cold of=/dev/null bs=128k count=1 >/dev/null 2>&1 &

for ((i = 0; i < 100; i++)); do
	[[ -f $done_file ]] && break
	(( $(fallbacks) > before )) && break
	sleep 0.2
done
log_note "write returned: $([[ -f $done_file ]] && echo yes || echo no)," \
    "fallbacks: $(( $(fallbacks) - before ))"
(( $(fallbacks) > before )) || \
    log_fail "the ZIL reported a commit as done, but nothing was flushed"

log_pass "A ZIL commit falls back if its disk fails a probe before the flush"
