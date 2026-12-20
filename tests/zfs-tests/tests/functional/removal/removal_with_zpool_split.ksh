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
. $STF_SUITE/tests/functional/removal/removal.kshlib

#
# DESCRIPTION:
# 'zpool split' fails while a mirror is being removed, and works again
# once the removal is done.
#
# STRATEGY:
# 1. Create a pool of two mirrors and write some data to it.
# 2. Remove the second mirror with the removal progress suspended.
# 3. Verify that 'zpool split' fails during the removal.
# 4. Verify that 'zpool split' succeeds after the removal.
#

verify_runnable "global"

DISKDIR=$(mktemp -d)

function cleanup
{
	poolexists $TESTPOOL2 && destroy_pool $TESTPOOL2
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	log_must rm -rf $DISKDIR
}

function callback
{
	log_mustnot zpool split $TESTPOOL $TESTPOOL2
	log_must vdevs_in_pool $TESTPOOL $DISKDIR/dsk0 $DISKDIR/dsk1 \
	    $DISKDIR/dsk2 $DISKDIR/dsk3
	return 0
}

log_assert "'zpool split' fails during a removal and works after it"
log_onexit cleanup

for i in 0 1 2 3; do
	log_must truncate -s $MINVDEVSIZE $DISKDIR/dsk$i
done
log_must zpool create -f $TESTPOOL \
    mirror $DISKDIR/dsk0 $DISKDIR/dsk1 mirror $DISKDIR/dsk2 $DISKDIR/dsk3

# The removal only pauses once it has data to copy.
mntpnt=$(get_prop mountpoint $TESTPOOL)
log_must file_write -o create -f $mntpnt/file -b 1048576 -c 64 -d R
sync_pool $TESTPOOL

log_must attempt_during_removal $TESTPOOL mirror-1 callback
log_must zpool split $TESTPOOL $TESTPOOL2

log_pass "'zpool split' fails during a removal and works after it"
