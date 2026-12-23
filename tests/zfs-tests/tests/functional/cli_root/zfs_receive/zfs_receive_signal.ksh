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

#
# DESCRIPTION:
# A signal that is sent to 'zfs receive' while it waits for its first
# transaction group to sync must stop the receive.  The signal is still
# pending when the receive creates its writer thread, and interrupts
# kthread_create().  spl_kthread_create() hides the signal to try again,
# and must not leave it hidden.
#
# STRATEGY:
# 1. Create a pool on a file, and keep the send stream of a file system.
# 2. Delay the pool's writes, so that a transaction group takes seconds
#    to sync.
# 3. Start 'zfs receive' with the stream in a pipe, and send it SIGTERM
#    as soon as it is waiting in dmu_recv_begin().
# 4. Remove the delay and wait for the receive to exit.  It must have
#    been terminated by the signal, and the file system must not have
#    been received.
# 5. Do this several times: kthread_create() is only interrupted when
#    the receive gets to wait for the new thread before the kernel has
#    started it.  On a kernel where that doesn't happen this test passes
#    whatever spl_kthread_create() does.  Ubuntu's are such: they wait
#    up to ten more seconds for the new thread.
#

verify_runnable "global"

typeset sendfs=$TESTPOOL/signal_src
typeset recvfs=$TESTPOOL1/signal_dst
typeset vdev=$TEST_BASE_DIR/zfs_receive_signal.vdev
typeset stream=$TEST_BASE_DIR/zfs_receive_signal.stream
typeset fifo=$TEST_BASE_DIR/zfs_receive_signal.fifo
typeset pid catpid
typeset -i i j status

function cleanup
{
	zinject -c all
	[[ -n $pid ]] && kill -9 $pid 2>/dev/null
	[[ -n $catpid ]] && kill -9 $catpid 2>/dev/null
	wait
	poolexists $TESTPOOL1 && destroy_pool $TESTPOOL1
	datasetexists $sendfs && destroy_dataset $sendfs -r
	rm -f $vdev $stream $fifo
}

log_assert "A signal sent to 'zfs receive' as it starts stops the receive"

log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $vdev
log_must zpool create $TESTPOOL1 $vdev
log_must zfs create $sendfs
log_must dd if=/dev/urandom of=$(get_prop mountpoint $sendfs)/file bs=1M count=4
log_must zfs snapshot $sendfs@snap
log_must eval "zfs send $sendfs@snap >$stream"
log_must mkfifo $fifo

for i in {1..5}; do
	#
	# One write every half a second: the transaction group that
	# dmu_recv_begin() waits for takes seconds to sync.
	#
	log_must zinject -d $vdev -D 500:1 -T write $TESTPOOL1
	cat $stream >$fifo &
	catpid=$!
	zfs receive $recvfs <$fifo &
	pid=$!
	#
	# Wait until the receive is in dmu_recv_begin(), or for a second if
	# its stack can't be read.
	#
	for j in {1..10}; do
		grep -q dmu_recv_begin /proc/$pid/stack 2>/dev/null && break
		sleep 0.1
	done
	log_note "zfs receive is in:" \
	    $(grep -o -m 1 -E 'dmu_recv_[a-z]+' /proc/$pid/stack 2>/dev/null)
	log_must kill $pid
	log_must zinject -c all
	wait $pid
	status=$?
	pid=""
	kill $catpid 2>/dev/null
	wait $catpid
	catpid=""
	log_must test "$(kill -l $status)" = TERM
	log_mustnot datasetexists $recvfs
done

log_pass "A signal sent to 'zfs receive' as it starts stops the receive"
