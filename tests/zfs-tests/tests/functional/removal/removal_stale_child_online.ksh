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
#	A child of the vdev being removed that missed writes, and is brought
#	online while the data is copied, isn't copied from.
#
# STRATEGY:
#	For a two-way and a three-way mirror, a disk with an active hot spare,
#	a special mirror, and a mirror whose data goes to another mirror:
#	1. Take one child offline and write a file.
#	2. Start removing the vdev and hold the copy.
#	3. Bring the child online, with its resilver held as well.
#	4. Let the removal finish.
#	5. Check the files, scrub, and check the pool with zdb.  Where the data
#	   went to a mirror, check that each side has it on its own.
#	Controls: the child was never away, or it stays offline.
#

verify_runnable "global"
verify_inject_points

log_assert "A stale child brought online during a removal isn't copied from"
log_onexit stale_child_cleanup

for layout in mirror mirror3 spare tomirror special; do
	stale_child_create $layout
	log_must zpool offline $TESTPOOL $STALE_CHILD
	stale_child_write
	stale_child_remove
	log_must zpool online $TESTPOOL $STALE_CHILD
	log_must check_vdev_state $TESTPOOL $STALE_CHILD "ONLINE"
	stale_child_finish_removal
	stale_child_check $layout
done

for control in "never away" "stays offline"; do
	log_note "Control: the child $control"
	stale_child_create mirror
	[[ $control == "stays offline" ]] && \
	    log_must zpool offline $TESTPOOL $STALE_CHILD
	stale_child_write
	stale_child_remove
	stale_child_finish_removal
	stale_child_check mirror
done

log_pass "A stale child brought online during a removal isn't copied from"
