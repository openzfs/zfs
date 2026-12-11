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
#	'zpool offline -f' degrades a device instead of faulting it when the
#	device has the only valid copy of the data.  Such a device must still
#	be degraded, not faulted, after an export and import, so that the
#	pool can be imported.
#
# STRATEGY:
#	1. Create a pool on a single device and force fault the device.
#	2. Verify the device is degraded, before and after an export and
#	   import, that its label does not ask for a fault at import, and
#	   that 'zpool clear' brings it back online.
#	3. Create a mirror, offline one side and force fault the other.
#	4. Verify the same for the second side.
#	5. Create a raidz1 pool and force fault two of its devices.
#	6. Verify the first is faulted and the second degraded, before and
#	   after an export and import, and that the data can be read.
#

verify_runnable "global"

# check_state looks for the state in the device's line of 'zpool status',
# so the path must not contain the name of a state.
VDEVDIR=$TEST_BASE_DIR/last_replica

function cleanup
{
	poolexists $TESTPOOL2 && destroy_pool $TESTPOOL2
	rm -rf $VDEVDIR
}

# The label of an exported device says that it is degraded, and does not
# have the aux_state that faults a device at import.
function label_is_degraded # <device>
{
	typeset label="$(zdb -l $1)"

	[[ "$label" == *"degraded: 1"* ]] &&
	    [[ "$label" != *"aux_state: 'external'"* ]]
}

log_assert "A device degraded by 'zpool offline -f' is still degraded" \
    "after an import"
log_onexit cleanup

log_must mkdir -p $VDEVDIR
log_must truncate -s $MINVDEVSIZE $VDEVDIR/a $VDEVDIR/b $VDEVDIR/c

# A single device has the only copy of the data, so it is only degraded.
log_must zpool create -f $TESTPOOL2 $VDEVDIR/a
log_must zpool offline -f $TESTPOOL2 $VDEVDIR/a
log_must check_state $TESTPOOL2 $VDEVDIR/a "degraded"

log_must zpool export $TESTPOOL2
log_must label_is_degraded $VDEVDIR/a
log_must zpool import -d $VDEVDIR $TESTPOOL2
log_must check_state $TESTPOOL2 $VDEVDIR/a "degraded"

log_must zpool clear $TESTPOOL2
log_must check_state $TESTPOOL2 $VDEVDIR/a "online"
log_must destroy_pool $TESTPOOL2

# The same goes for a mirror whose other side is offline.
log_must zpool create -f $TESTPOOL2 mirror $VDEVDIR/a $VDEVDIR/b
log_must zpool offline $TESTPOOL2 $VDEVDIR/a
log_must zpool offline -f $TESTPOOL2 $VDEVDIR/b
log_must check_state $TESTPOOL2 $VDEVDIR/b "degraded"

log_must zpool export $TESTPOOL2
log_must label_is_degraded $VDEVDIR/b
log_must zpool import -d $VDEVDIR $TESTPOOL2
log_must check_state $TESTPOOL2 $VDEVDIR/a "offline"
log_must check_state $TESTPOOL2 $VDEVDIR/b "degraded"
log_must destroy_pool $TESTPOOL2

# With raidz1 the first device is faulted and the second is only degraded.
log_must zpool create -f $TESTPOOL2 raidz1 $VDEVDIR/a $VDEVDIR/b $VDEVDIR/c
log_must dd if=/dev/urandom of=/$TESTPOOL2/file bs=1M count=8
typeset digest=$(xxh128digest /$TESTPOOL2/file)
log_must test -n "$digest"

log_must zpool offline -f $TESTPOOL2 $VDEVDIR/a
log_must zpool offline -f $TESTPOOL2 $VDEVDIR/b
log_must check_state $TESTPOOL2 $VDEVDIR/a "faulted"
log_must check_state $TESTPOOL2 $VDEVDIR/b "degraded"

log_must zpool export $TESTPOOL2
log_must zpool import -d $VDEVDIR $TESTPOOL2
log_must check_state $TESTPOOL2 $VDEVDIR/a "faulted"
log_must check_state $TESTPOOL2 $VDEVDIR/b "degraded"
log_must test "$digest" = "$(xxh128digest /$TESTPOOL2/file)"

log_pass "A device degraded by 'zpool offline -f' is still degraded" \
    "after an import"
