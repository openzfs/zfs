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
# Writes that fail and are then reexecuted successfully must not leave
# entries in the pool's error log.
#
# STRATEGY:
# 1. Create a pool on a single file vdev and dirty a file in it.
# 2. Make every write to the vdev fail until some of the txg sync's writes
#    have failed; they are reexecuted until the fault is cleared.
# 3. Clear the fault, so the reexecuted writes succeed.
# 4. Verify that the file is intact and that zpool status reports no data
#    errors, before and after an export and import.
#

verify_runnable "global"

VDEV=$TEST_BASE_DIR/write_reexecute_vdev
SRC=$TEST_BASE_DIR/write_reexecute_src

function cleanup
{
	zinject -c all >/dev/null 2>&1
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	log_must rm -f $VDEV $SRC
}

# Print how many writes the handler of $TESTPOOL has failed so far.
function injected_writes
{
	zinject | awk -v pool=$TESTPOOL \
	    '$2 == pool && $4 == "write" { n += $NF } END { print n + 0 }'
}

log_assert "reexecuted writes leave no entry in the error log"
log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $VDEV
log_must dd if=/dev/urandom of=$SRC bs=128k count=8
log_must zpool create -f $TESTPOOL $VDEV
log_must zpool sync $TESTPOOL

log_must zinject -d $VDEV -e io -T write -f 100 $TESTPOOL
log_must cp $SRC /$TESTPOOL/file

typeset -i i=0
while (( $(injected_writes) < 100 )); do
	(( i++ > 30 )) && log_fail "the writes to $VDEV did not fail"
	sleep 1
done
log_note "$(injected_writes) writes failed after about $i seconds"

log_must zinject -c all
log_must zpool sync $TESTPOOL
log_must check_state $TESTPOOL "" "ONLINE"
log_must cmp $SRC /$TESTPOOL/file
log_must zpool status -v $TESTPOOL
log_must check_pool_status $TESTPOOL "errors" "No known data errors"

log_must zpool export $TESTPOOL
log_must zpool import -d $TEST_BASE_DIR $TESTPOOL
log_must cmp $SRC /$TESTPOOL/file
log_must zpool status -v $TESTPOOL
log_must check_pool_status $TESTPOOL "errors" "No known data errors"

log_pass "reexecuted writes leave no entry in the error log"
