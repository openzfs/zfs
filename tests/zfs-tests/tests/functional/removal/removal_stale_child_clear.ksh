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
#	A faulted child of the vdev being removed that is brought back with
#	'zpool clear' while the data is copied isn't copied from.
#
# STRATEGY:
#	For a mirror and for a disk with an active hot spare:
#	1. Fault one child and write a file.
#	2. Start removing the vdev and hold the copy.
#	3. Clear the fault, with the child's resilver held as well.
#	4. Let the removal finish.
#	5. Check the files, scrub, and check the pool with zdb.
#

verify_runnable "global"
verify_inject_points

log_assert "A stale child cleared during a removal isn't copied from"
log_onexit stale_child_cleanup

for layout in mirror spare; do
	stale_child_create $layout
	log_must zpool offline -f $TESTPOOL $STALE_CHILD
	stale_child_write
	stale_child_remove
	log_must zpool clear $TESTPOOL $STALE_CHILD
	log_must check_vdev_state $TESTPOOL $STALE_CHILD "ONLINE"
	stale_child_finish_removal
	stale_child_check $layout
done

log_pass "A stale child cleared during a removal isn't copied from"
