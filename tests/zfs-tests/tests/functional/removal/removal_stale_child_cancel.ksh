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
#	A removal is canceled when no child of the vdev is left that has all of
#	the data, and nothing is lost.  A child that missed writes is still
#	resilvered after a removal was canceled, also when the pool was
#	imported in between, and then the vdev can be removed.
#
# STRATEGY:
#	1. Take one side of a mirror offline and write a file.
#	2. Start removing the mirror and hold the copy.
#	3. Bring the side back, by onlining it or with an export and import, with
#	   its resilver held.
#	4. Either make reads of the other side fail and let the removal go on, or
#	   cancel the removal.
#	5. Check that the removal was canceled and that the files are intact.
#	6. Export and import, check that the side is being resilvered, and let the
#	   resilver finish.
#	7. Check that the side has the data on its own.
#	8. Remove the mirror and check the files and the pool.
#

verify_runnable "global"
verify_inject_points

log_assert "A removal without a complete child is canceled and loses nothing"
log_onexit stale_child_cleanup

for back in online import; do
	for how in "no complete child" "zpool remove -s"; do
		log_note "Back with $back; canceled by $how"
		stale_child_create mirror
		log_must zpool offline -t $TESTPOOL $STALE_CHILD
		stale_child_write
		stale_child_remove
		if [[ $back == online ]]; then
			log_must zpool online $TESTPOOL $STALE_CHILD
		else
			stale_child_import
			log_must wait_inject_point $STALE_HOLD 2
		fi
		log_must check_vdev_state $TESTPOOL $STALE_CHILD "ONLINE"
		log_must is_pool_removing $TESTPOOL

		if [[ $how == "zpool remove -s" ]]; then
			log_must zpool remove -s $TESTPOOL
			log_must zinject -c $STALE_HOLD
		else
			log_must zinject -d $STALE_DIR/b -e io -T read -f 100 \
			    $TESTPOOL
			log_must zinject -c $STALE_HOLD
			log_must zpool wait -t remove $TESTPOOL
			log_must zinject -c all
			log_must eval "zpool status $TESTPOOL |" \
			    "grep -q 'Some data could not be copied'"
		fi
		sync_pool $TESTPOOL
		log_must check_pool_status $TESTPOOL "remove" "canceled on"
		log_must vdevs_in_pool $TESTPOOL $STALE_VDEV

		stale_child_check_files "after the cancel"
		stale_child_wait_resilvering
		log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
		log_must zpool wait -t resilver $TESTPOOL

		log_must stale_child_retry \
		    zpool offline $TESTPOOL $STALE_DIR/b
		stale_child_check_files "without the side that stayed"
		log_must zpool online $TESTPOOL $STALE_DIR/b

		log_must stale_child_retry \
		    zpool remove $TESTPOOL $STALE_VDEV
		wait_for_removal $TESTPOOL
		stale_child_check mirror
	done
done

log_pass "A removal without a complete child is canceled and loses nothing"
