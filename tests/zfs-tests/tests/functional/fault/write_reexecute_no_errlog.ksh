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
# Writes that fail and whose data is then written again successfully must
# not leave entries in the pool's error log: writes that are reexecuted,
# and dmu_sync() writes, whose data the txg writes when the ZIL falls back
# to waiting for it.
#
# STRATEGY:
# 1. Create a pool on a single file vdev and dirty a file in it.
# 2. Make every write to the vdev fail until some of the txg sync's writes
#    have failed; they are reexecuted until the fault is cleared.
# 3. Clear the fault, so the reexecuted writes succeed.
# 4. Verify that the file is intact and that zpool status reports no data
#    errors, before and after an export and import.
# 5. Recreate the pool with a log device and logbias=throughput, so that
#    a synchronous write is logged indirectly: dmu_sync() writes its block
#    to the main vdev.  Dirty a file, make every write to the main vdev
#    fail, and fsync the file, so that the dmu_sync() writes fail and the
#    ZIL waits for the txg, whose writes are reexecuted.
# 6. Clear the fault and verify as in 4.
#

verify_runnable "global"

VDEV=$TEST_BASE_DIR/write_reexecute_vdev
LOGVDEV=$TEST_BASE_DIR/write_reexecute_log
SRC=$TEST_BASE_DIR/write_reexecute_src
typeset -i timeout_saved=0

function cleanup
{
	zinject -c all >/dev/null 2>&1
	((timeout_saved)) && restore_tunable TXG_TIMEOUT
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	log_must rm -f $VDEV $LOGVDEV $SRC
}

# Print how many writes the handler of $TESTPOOL has failed so far.
function injected_writes
{
	zinject | awk -v pool=$TESTPOOL \
	    '$2 == pool && $4 == "write" { n += $NF } END { print n + 0 }'
}

# Wait until the handler of $TESTPOOL has failed 100 writes.
function wait_injected_writes
{
	typeset -i i=0
	while (( $(injected_writes) < 100 )); do
		(( i++ > 30 )) && log_fail "the writes to $VDEV did not fail"
		sleep 1
	done
	log_note "$(injected_writes) writes failed after about $i seconds"
}

# Verify that $1 is intact and that the pool reports no data errors,
# before and after an export and import.
function verify_no_errors
{
	typeset file=$1

	log_must check_state $TESTPOOL "" "ONLINE"
	log_must cmp $SRC $file
	log_must zpool status -v $TESTPOOL
	log_must check_pool_status $TESTPOOL "errors" "No known data errors"

	log_must zpool export $TESTPOOL
	log_must zpool import -d $TEST_BASE_DIR $TESTPOOL
	log_must cmp $SRC $file
	log_must zpool status -v $TESTPOOL
	log_must check_pool_status $TESTPOOL "errors" "No known data errors"
}

log_assert "writes whose data is written again leave no entry in the error log"
log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $VDEV
log_must dd if=/dev/urandom of=$SRC bs=128k count=8
log_must zpool create -f $TESTPOOL $VDEV
log_must zpool sync $TESTPOOL

log_must zinject -d $VDEV -e io -T write -f 100 $TESTPOOL
log_must cp $SRC /$TESTPOOL/file
wait_injected_writes

log_must zinject -c all
log_must zpool sync $TESTPOOL
verify_no_errors /$TESTPOOL/file

log_must destroy_pool $TESTPOOL
log_must rm -f $VDEV
log_must truncate -s $MINVDEVSIZE $VDEV $LOGVDEV
log_must zpool create -f $TESTPOOL $VDEV log $LOGVDEV
log_must zfs set compression=off recordsize=128k logbias=throughput $TESTPOOL

# Create the ZIL header now, so that the fsync below doesn't sync a txg.
log_must dd if=/dev/zero of=/$TESTPOOL/sync oflag=sync bs=1 count=1
log_must zpool sync $TESTPOOL

# Keep the file's data in the open txg until the fsync.  The sync thread
# picks up the new timeout after the next txg.
log_must save_tunable TXG_TIMEOUT
timeout_saved=1
log_must set_tunable32 TXG_TIMEOUT 3600
log_must zpool sync $TESTPOOL

log_must cp $SRC /$TESTPOOL/file
log_must zinject -d $VDEV -e io -T write -f 100 $TESTPOOL
typeset -i zilerr=$(kstat zil.zil_commit_error_count)
typeset -i indirect=$(kstat zil.zil_itx_indirect_count)
dd if=/dev/null of=/$TESTPOOL/file conv=notrunc,fsync &
typeset -i pid=$!

typeset -i i=0
until (( $(kstat zil.zil_commit_error_count) > zilerr )); do
	(( i++ > 30 )) && log_fail "the dmu_sync() writes did not fail"
	sleep 1
done
log_note "indirect itxs: $indirect -> $(kstat zil.zil_itx_indirect_count)"
wait_injected_writes

log_must zinject -c all
wait $pid || log_fail "fsync failed"
log_must restore_tunable TXG_TIMEOUT
timeout_saved=0
log_must zpool sync $TESTPOOL
verify_no_errors /$TESTPOOL/file

log_pass "writes whose data is written again leave no entry in the error log"
