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
#	The pool still knows which child of the vdev being removed is missing
#	data when it is imported during the removal, as after a reboot.
#
# STRATEGY:
#	For a mirror, a disk with an active hot spare and a special mirror:
#	1. Take one child offline until the next import, and write a file.
#	2. Start removing the vdev and hold the copy.
#	3. Export and import the pool, which brings the child back.
#	4. Check that the child is being resilvered.
#	5. Let the removal finish, with the resilver held.
#	6. Check the files, scrub, and check the pool with zdb, also for DTL
#	   objects left behind by the removal.
#

verify_runnable "global"
verify_inject_points

log_assert "A child that is back after an import during a removal isn't" \
    "copied from"
log_onexit stale_child_cleanup

for layout in mirror spare special; do
	stale_child_create $layout
	log_must zpool offline -t $TESTPOOL $STALE_CHILD
	stale_child_write
	stale_child_remove
	stale_child_import
	log_must check_vdev_state $TESTPOOL $STALE_CHILD "ONLINE"
	log_must is_pool_removing $TESTPOOL
	log_must wait_inject_point $STALE_HOLD 2
	stale_child_wait_resilvering
	stale_child_finish_removal
	stale_child_check $layout
done

log_pass "A child that is back after an import during a removal isn't" \
    "copied from"
