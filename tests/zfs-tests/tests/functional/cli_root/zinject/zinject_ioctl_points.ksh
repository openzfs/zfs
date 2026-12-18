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
# DESCRIPTION:
#	Each ioctl that takes a pool or dataset name has injection points
#	ioctl:<name>, after its checks and before its handler, and
#	ioctl:<name>:return, after its handler.  They hold nothing from the
#	pool, and their handlers are matched by pool name.
#
# STRATEGY:
#	1. Pause ioctl:set_prop for one pool, and start 'zfs set' on a
#	   dataset of it.  Check that it stays paused there, and that the
#	   dataset is logged with the pause.
#	2. Check that 'zfs set' on a pool whose name starts with the same
#	   name is not paused: handlers are matched by the whole pool name.
#	3. Export the pool while 'zfs set' is paused, which nothing held by
#	   the paused ioctl prevents, then clear the handler.  The set must
#	   fail because the dataset is gone, and leave the property unset.
#	4. Inject EIO at ioctl:set_prop: one 'zfs set' fails with it, and
#	   the next succeeds.
#	5. Pause ioctl:snapshot:return: the snapshot exists while the
#	   command is paused, and the command succeeds once released.
#

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"
verify_inject_points

typeset POOL=zinject_ioctl_points
typeset POOL2=${POOL}2
typeset VDEV=$TEST_BASE_DIR/$POOL.dat
typeset VDEV2=$TEST_BASE_DIR/$POOL2.dat
typeset ERR=$TEST_BASE_DIR/$POOL.err
typeset DBG=$TEST_BASE_DIR/$POOL.dbgmsg
typeset -i pid=0

function cleanup
{
	zinject -c all
	((pid != 0)) && wait $pid
	poolexists $POOL || zpool import -d $TEST_BASE_DIR $POOL
	destroy_pool $POOL
	destroy_pool $POOL2
	rm -f $VDEV $VDEV2 $ERR $DBG
}

function check_paused # id point object
{
	wait_inject_point $1 1 60 || log_fail "nothing reached $2"
	sleep 1
	kill -0 $pid || log_fail "the command did not stay paused at $2"
	log_must test "$(inject_point_field $1 INJECT)" = "1"
	# Not 'kstat dbgmsg | grep -q': grep would exit at the first match,
	# and kstat, in the pipeline's subshell, would fail on the closed
	# pipe and call log_fail there, running the cleanup under the test.
	log_must eval "kstat dbgmsg > $DBG"
	log_must grep -q "zinject: $2 in $3\$" $DBG
}

log_onexit cleanup

log_assert "zinject -n ioctl:<name> acts in each ioctl, matched by pool name"

log_must truncate -s $MINVDEVSIZE $VDEV $VDEV2
log_must zpool create $POOL $VDEV
log_must zpool create $POOL2 $VDEV2
log_must zfs create $POOL/fs
log_must zfs create $POOL2/fs

# 1. A pause before the handler, with the dataset logged.
typeset id=$(zinject -q -n ioctl:set_prop -A pause $POOL)
log_must test -n "$id"
zfs set user:t=1 $POOL/fs 2>$ERR &
pid=$!
check_paused $id ioctl:set_prop $POOL/fs

# 2. Only that pool's ioctls are paused.
log_must zfs set user:t=1 $POOL2/fs
log_must test "$(get_prop user:t $POOL2/fs)" = "1"
log_must test "$(inject_point_field $id MATCH)" = "1"

# 3. The paused ioctl holds nothing: the pool can be exported under it.
log_must zpool export $POOL
log_must zinject -c $id
wait $pid
typeset -i status=$?
pid=0
log_note "zfs set: $(<$ERR)"
((status != 0)) || log_fail "zfs set succeeded on an exported pool"
log_must grep -q "dataset does not exist" $ERR
log_must zpool import -d $TEST_BASE_DIR $POOL
log_must test "$(get_prop user:t $POOL/fs)" = "-"

# 4. An error injected on entry fails one ioctl, without its handler.
id=$(zinject -q -n ioctl:set_prop -e io $POOL)
log_must test -n "$id"
log_mustnot eval "zfs set user:t=2 $POOL/fs 2>$ERR"
log_note "zfs set: $(<$ERR)"
log_must grep -q "I/O error" $ERR
log_must test "$(get_prop user:t $POOL/fs)" = "-"
log_must test -z "$(inject_point_field $id POINT)"
log_must zfs set user:t=2 $POOL/fs
log_must test "$(get_prop user:t $POOL/fs)" = "2"

# 5. A pause after the handler, before the command sees its result.
id=$(zinject -q -n ioctl:snapshot:return -A pause $POOL)
log_must test -n "$id"
zfs snapshot $POOL/fs@snap &
pid=$!
check_paused $id ioctl:snapshot:return $POOL
log_must snapexists $POOL/fs@snap
log_must zinject -c $id
wait $pid
status=$?
pid=0
((status == 0)) || log_fail "zfs snapshot exited $status after the pause"

log_pass "zinject -n ioctl:<name> acts in each ioctl, matched by pool name"
