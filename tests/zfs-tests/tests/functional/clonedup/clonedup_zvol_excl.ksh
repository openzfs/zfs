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
# Copyright (c) 2026, Patrick Domack. All rights reserved.
#

. $STF_SUITE/tests/functional/clonedup/clonedup.kshlib

#
# DESCRIPTION:
#	On FreeBSD a volume in volmode=dev opened with O_EXCL takes no
#	other opener.  The apply's count on an open volume is not an
#	opener's, so an O_EXCL open neither fails nor waits for it,
#	and the apply lets go of the volume once the flag is set and
#	takes no count on it while it stays set, as a destination or
#	as a source.  The exclusive close asserts that the exclusive
#	opener holds the only count but the apply's.
#
# STRATEGY:
#	1. Fill a volume in volmode=dev from a file, so the volume's
#	   blocks are the destinations, and hold it open so the apply
#	   takes the open volume's path.  With one worker that waits
#	   XE_DELAY ms before it queues each block, start a run and
#	   wait until the worker has opened the volume.
#	2. Close the volume, so the apply's count is its only one,
#	   and open it with O_EXCL.  The open must succeed within
#	   XE_BOUND seconds.  Hold it open with O_EXCL for XE_HOLD
#	   seconds, and check that a second O_EXCL open fails.
#	3. Let the run finish.  The worker let go of the volume, so
#	   some pairs count as busy and the rest are cloned, and the
#	   volume holds the file's data.
#	4. In a new pool, write a volume in volmode=dev, then a file
#	   copied from it, so the volume's blocks are the sources.
#	   Open the volume with O_EXCL, start a run with the same
#	   delay, and close the volume XE_HOLD seconds after the
#	   worker opened the file, while the run still goes.  The
#	   source's pin takes no count while the flag is set, so the
#	   pairs queued meanwhile count as busy, and the exclusive
#	   close finds its own count alone.
#	5. In a new pool, fill a closed volume in volmode=dev from a
#	   file, so the apply owns it as the destination, and start
#	   a run with the same delay.  Once the worker owns the
#	   volume, open it from two threads at once and hold it open
#	   for XE_HOLD seconds.  Each open finds the volume closed
#	   and owned, waits for the apply to let go and tries again,
#	   and the later of the two finds the volume open.  Once
#	   both have closed it, an O_EXCL open must succeed, so
#	   neither open left a count behind.  Only the microseconds
#	   between the two opens can let the apply go first and
#	   spare the later open its retry.
#

verify_runnable "global"

is_freebsd || log_unsupported "only FreeBSD has O_EXCL volume opens"

typeset -ri XE_NBLK=16
typeset -ri XE_DELAY=1000
typeset -ri XE_BOUND=3
typeset -ri XE_HOLD=5
typeset xe_pid=""
typeset -F SECONDS

function cleanup
{
	exec 3<&-
	[[ -n $xe_pid ]] && kill $xe_pid 2>/dev/null &&
	    clonedup_reap $xe_pid 60
	log_must restore_tunable CLONEDUP_APPLY_TXG_DELAY
	poolexists $TESTPOOL &&
	    zpool clonedup -s $TESTPOOL 2>/dev/null
	log_must restore_tunable CLONEDUP_APPLY_ENABLED
	log_must restore_tunable CLONEDUP_APPLY_BLOCKS_PER_TXG
	log_must restore_tunable CLONEDUP_APPLY_THREADS
	clonedup_cleanup
	rm -f $TEST_BASE_DIR/xe_v
}

#
# Open device $1 with O_EXCL and close it again after $2 seconds.
#
function xe_excl # dev secs
{
	python3 -c "import os, sys, time
fd = os.open(sys.argv[1], os.O_RDONLY | os.O_EXCL)
time.sleep(float(sys.argv[2]))
os.close(fd)" "$@"
}

#
# Open device $1 from two threads at once, and close it in each
# after $2 seconds.  Fails if either open fails.
#
function xe_two # dev secs
{
	python3 -c "import os, sys, threading, time
bad = []
def hold():
	try:
		fd = os.open(sys.argv[1], os.O_RDONLY)
	except OSError as e:
		bad.append(e)
		return
	time.sleep(float(sys.argv[2]))
	os.close(fd)
ts = [threading.Thread(target=hold) for i in range(2)]
for t in ts:
	t.start()
for t in ts:
	t.join()
sys.exit(str(bad) if bad else 0)" "$@"
}

# Wait until kstat $1 grows past $2.
function xe_kstat_above # name value
{
	typeset -i i

	for ((i = 0; i < 1200; i++)); do
		(( $(clonedup_kstat $1) > $2 )) && return 0
		sleep 0.1
	done
	log_note "dst mounted $(clonedup_kstat dst_mounted)," \
	    "zvol $(clonedup_kstat dst_zvol)," \
	    "owned $(clonedup_kstat dst_owned), applied" \
	    "$(clonedup_jstat clonedup_applied), busy" \
	    "$(clonedup_jstat clonedup_skipped_busy)"
	log_note "$(sysctl -n kstat.zfs.misc.dbgmsg | grep clonedup |
	    tail -n 40)"
	log_fail "$1 never grew past $2"
}

# Let the run finish, and return its busy count.
function xe_finish
{
	typeset applied busy

	log_must set_tunable32 CLONEDUP_APPLY_TXG_DELAY 0
	log_must zpool wait -t clonedup $TESTPOOL
	clonedup_jstat_is state FINISHED
	applied=$(clonedup_jstat clonedup_applied)
	busy=$(clonedup_jstat clonedup_skipped_busy)
	clonedup_assert_counts "$applied" "$busy"
	log_note "applied $applied, busy $busy of $XE_NBLK"
	log_must [ $((applied + busy)) -eq $XE_NBLK ]
	clonedup_jstat_is clonedup_skipped $busy
	log_must [ $busy -gt 0 ]
}

log_assert "an O_EXCL volume open never fails or waits on the apply"
log_onexit cleanup
log_must save_tunable CLONEDUP_APPLY_TXG_DELAY
log_must save_tunable CLONEDUP_APPLY_ENABLED
log_must save_tunable CLONEDUP_APPLY_BLOCKS_PER_TXG
log_must save_tunable CLONEDUP_APPLY_THREADS

clonedup_pool_create
log_must set_tunable32 CLONEDUP_APPLY_THREADS 1
log_must set_tunable32 CLONEDUP_APPLY_BLOCKS_PER_TXG $((2 * XE_NBLK))

# The volume is the destination.
typeset dev=$ZVOL_DEVDIR/$TESTPOOL/v
clonedup_write /$TESTPOOL/a $XE_NBLK
clonedup_sync
log_must zfs create -V $((CD_BS * XE_NBLK)) -b $CD_BS -o volmode=dev \
    $TESTPOOL/v
block_device_wait $dev
clonedup_zvol_fill /$TESTPOOL/a $TESTPOOL/v
clonedup_sync
exec 3< $dev
typeset -i z0=$(clonedup_kstat dst_zvol)
clonedup_assert_counts "$z0"
log_must set_tunable32 CLONEDUP_APPLY_TXG_DELAY $XE_DELAY
log_must zpool clonedup $TESTPOOL
xe_kstat_above dst_zvol $z0
exec 3<&-
clonedup_timed $XE_BOUND xe_excl $dev 0
xe_excl $dev $XE_HOLD &
xe_pid=$!
log_must sleep 1
log_mustnot xe_excl $dev 0
clonedup_reap $xe_pid $((XE_HOLD * 2)) ||
    log_fail "the O_EXCL open failed"
xe_pid=""
xe_finish
log_must dd if=$dev of=$TEST_BASE_DIR/xe_v bs=$CD_BS count=$XE_NBLK \
    status=none
log_must cmp /$TESTPOOL/a $TEST_BASE_DIR/xe_v
rm -f $TEST_BASE_DIR/xe_v

# The volume is the source.  The run above left BRT entries, and the
# walk ranks a block in a range that holds some above one in a range
# that holds none, so b could outrank the volume.
destroy_pool $TESTPOOL
clonedup_pool_create
dev=$ZVOL_DEVDIR/$TESTPOOL/s
log_must zfs create -V $((CD_BS * XE_NBLK)) -b $CD_BS -o volmode=dev \
    $TESTPOOL/s
block_device_wait $dev
clonedup_write $TEST_BASE_DIR/xe_v $XE_NBLK
clonedup_zvol_fill $TEST_BASE_DIR/xe_v $TESTPOOL/s
rm -f $TEST_BASE_DIR/xe_v
clonedup_sync
log_must dd if=$dev of=/$TESTPOOL/b bs=$CD_BS count=$XE_NBLK \
    status=none
clonedup_sync
xe_excl $dev 600 &
xe_pid=$!
log_must sleep 1
kill -0 $xe_pid || log_fail "the O_EXCL open failed"
typeset -i m0=$(clonedup_kstat dst_mounted)
clonedup_assert_counts "$m0"
log_must set_tunable32 CLONEDUP_APPLY_TXG_DELAY $XE_DELAY
log_must zpool clonedup $TESTPOOL
xe_kstat_above dst_mounted $m0
log_must sleep $XE_HOLD
clonedup_is_running || log_fail "the run ended before the close"
log_must kill $xe_pid
clonedup_reap $xe_pid 60
xe_pid=""
xe_finish
log_must dd if=$dev of=$TEST_BASE_DIR/xe_v bs=$CD_BS count=$XE_NBLK \
    status=none
log_must cmp /$TESTPOOL/b $TEST_BASE_DIR/xe_v
rm -f $TEST_BASE_DIR/xe_v
clonedup_leakcheck

# Two opens at once of a closed volume that the apply owns.
destroy_pool $TESTPOOL
clonedup_pool_create
dev=$ZVOL_DEVDIR/$TESTPOOL/v
clonedup_write /$TESTPOOL/a $XE_NBLK
clonedup_sync
log_must zfs create -V $((CD_BS * XE_NBLK)) -b $CD_BS \
    -o volmode=dev $TESTPOOL/v
block_device_wait $dev
clonedup_zvol_fill /$TESTPOOL/a $TESTPOOL/v
clonedup_sync
typeset -i xo0=$(clonedup_kstat dst_owned)
clonedup_assert_counts "$xo0"
log_must set_tunable32 CLONEDUP_APPLY_TXG_DELAY $XE_DELAY
log_must zpool clonedup $TESTPOOL
xe_kstat_above dst_owned $xo0
clonedup_timed $((XE_HOLD + XE_BOUND)) xe_two $dev $XE_HOLD
clonedup_timed $XE_BOUND xe_excl $dev 0
log_must set_tunable32 CLONEDUP_APPLY_TXG_DELAY 0
log_must zpool wait -t clonedup $TESTPOOL
clonedup_jstat_is state FINISHED
typeset xa=$(clonedup_jstat clonedup_applied)
typeset xb=$(clonedup_jstat clonedup_skipped_busy)
clonedup_assert_counts "$xa" "$xb"
log_note "applied $xa, busy $xb of $XE_NBLK"
log_must [ $((xa + xb)) -eq $XE_NBLK ]
clonedup_jstat_is clonedup_skipped $xb
log_must dd if=$dev of=$TEST_BASE_DIR/xe_v bs=$CD_BS \
    count=$XE_NBLK status=none
log_must cmp /$TESTPOOL/a $TEST_BASE_DIR/xe_v
rm -f $TEST_BASE_DIR/xe_v
clonedup_leakcheck

log_pass "an O_EXCL volume open never fails or waits on the apply"
