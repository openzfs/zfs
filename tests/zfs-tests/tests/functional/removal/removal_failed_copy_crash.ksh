#! /bin/ksh -p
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
. $STF_SUITE/tests/functional/removal/removal.kshlib

#
# DESCRIPTION:
#	A removal that failed to copy some data doesn't complete after a crash.
#
# STRATEGY:
#	1. Create a pool on one vdev, write a file, add another vdev, start
#	   removing the first one, and hold the copy.
#	2. Make some reads of the vdev fail.
#	3. Pause the import of another pool where it holds the namespace lock.
#	   Meanwhile the removal can't be canceled, since that needs the lock.
#	4. Let the copy go on and give the pool time to sync.
#	5. Copy the vdevs: this is what a crash would leave behind.
#	6. Import the copies read-only, and check the file.
#	7. Import the copies.  The removal must be canceled, not completed, and
#	   the file must be intact.  An import resumes a removal at two places.
#	   Delay it between them, so that the removal's thread has ended at the
#	   second one, but can't cancel the removal before the import is done.
#	   No second thread may be started, as the cancel would clash with it.
#	8. Remove the vdev again, now without errors, and check the pool.
#

verify_runnable "global"
verify_inject_points

DIR=$TEST_BASE_DIR/removal_failed_copy_crash
IMG=$DIR/img
OTHER=$TESTPOOL1

ORIG_MAX_SEGMENT=$(get_tunable REMOVE_MAX_SEGMENT)
ORIG_TXG_TIMEOUT=$(get_tunable TXG_TIMEOUT)
ORIG_DBGMSG=$(get_tunable DBGMSG_ENABLE)

typeset copy id=""

function cleanup
{
	# Listing the handlers may wait for the paused import, so end it first.
	[[ -n $id ]] && zinject -c $id
	wait
	zinject -c all
	set_tunable32 REMOVE_MAX_SEGMENT $ORIG_MAX_SEGMENT
	set_tunable32 TXG_TIMEOUT $ORIG_TXG_TIMEOUT
	set_tunable32 DBGMSG_ENABLE $ORIG_DBGMSG
	poolexists $OTHER && destroy_pool $OTHER
	if poolexists $TESTPOOL; then
		zpool destroy -f $TESTPOOL || zpool export -f $TESTPOOL
	fi
	rm -f $IMG/a $IMG/c $DIR/a $DIR/c $DIR/other $DIR/zdb.out $DIR/status.out
	[[ -d $IMG ]] && rmdir $IMG
	[[ -d $DIR ]] && rmdir $DIR
}

function check_file # description
{
	[[ "$(xxh128digest $FILE)" == "$DIGEST" ]] ||
	    log_fail "$1: the file is damaged"
}

function count_restarts
{
	kstat dbgmsg | grep -c "restarting removal of"
}

log_assert "A removal that failed to copy some data doesn't complete" \
    "after a crash"
log_onexit cleanup

log_must mkdir -p $IMG
log_must truncate -s 512M $DIR/a $DIR/c
log_must truncate -s $MINVDEVSIZE $DIR/other
log_must zpool create -f $OTHER $DIR/other
log_must zpool export $OTHER

log_must zpool create -f -O compression=off $TESTPOOL $DIR/a
FILE=$(get_prop mountpoint $TESTPOOL)/file
log_must dd if=/dev/urandom of=$FILE bs=1M count=64
sync_pool $TESTPOOL
DIGEST=$(xxh128digest $FILE)
log_must zpool add -f $TESTPOOL $DIR/c

log_must set_tunable32 TXG_TIMEOUT 1
log_must set_tunable32 DBGMSG_ENABLE 1
log_must set_tunable32 REMOVE_MAX_SEGMENT 131072
copy=$(zinject -q -n vdev_removal:copy -A pause $TESTPOOL)
log_must zpool remove $TESTPOOL $DIR/a
log_must wait_inject_point $copy
log_must is_pool_removing $TESTPOOL

log_must zinject -d $DIR/a -e io -T read -f 20 $TESTPOOL
id=$(zinject -q -n spa_load:trusted-config -A pause $OTHER)
log_must test -n "$id"
zpool import -d $DIR $OTHER &
typeset pid=$!
sleep 3
log_must zinject -c $copy
sleep 10
log_must cp $DIR/a $DIR/c $IMG
log_must kill -0 $pid

log_must zinject -c $id
id=""
log_must wait $pid
log_must zinject -c all
log_must zpool wait -t remove $TESTPOOL
sync_pool $TESTPOOL
log_must check_pool_status $TESTPOOL "remove" "canceled on"
zpool status $TESTPOOL >$DIR/status.out
check_file "without a crash"
log_must zpool destroy $TESTPOOL

log_must zpool import -o readonly=on -d $IMG $TESTPOOL
log_must is_pool_removing $TESTPOOL
check_file "read-only after the crash"
log_must zpool export $TESTPOOL

typeset -i restarts=$(count_restarts)
log_must zinject -P import -s 5 $TESTPOOL
log_must zpool import -d $IMG $TESTPOOL
restarts=$(($(count_restarts) - restarts))
((restarts == 1)) ||
    log_fail "the import started $restarts removal threads instead of one"
log_must zpool wait -t remove $TESTPOOL
sync_pool $TESTPOOL
log_must check_pool_status $TESTPOOL "remove" "canceled on"
log_must vdevs_in_pool $TESTPOOL $IMG/a
check_file "after the crash"

log_must zpool remove $TESTPOOL $IMG/a
wait_for_removal $TESTPOOL
log_must zpool export $TESTPOOL
log_must zpool import -d $IMG $TESTPOOL
check_file "after the second removal"
verify_pool $TESTPOOL
log_must zpool export $TESTPOOL
if ! zdb -e -p $IMG -bccd $TESTPOOL >$DIR/zdb.out 2>&1; then
	grep -iE "error|leak" $DIR/zdb.out | head -20
	log_fail "zdb found damage or leaks"
fi
log_must zpool import -d $IMG $TESTPOOL

# Without the crash, "zpool status" said why the removal was canceled.
log_must grep "Some data could not be copied" $DIR/status.out

log_pass "A removal that failed to copy some data doesn't complete" \
    "after a crash"
