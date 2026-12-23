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
# Copyright (c) 2026, lizhanchun
#

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
# 'zpool attach -s' is refused on AnyRAID vdevs.
#
# STRATEGY:
# 1. Create an anymirror1 vdev
# 2. Try to attach a new device with -s, which must fail and name the
#    unsupported sequential reconstruction
# 3. Verify that the refused device was not added and the pool size is
#    unchanged
# 4. Verify that a plain attach still adds capacity
#

verify_runnable "global"

cleanup() {
	poolexists $TESTPOOL2 && destroy_pool $TESTPOOL2
	rm -f $TEST_BASE_DIR/vdev_file.{0,1,2}
	set_tunable64 ANYRAID_MIN_TILE_SIZE 1073741824
}

log_onexit cleanup

log_must truncate -s 512M $TEST_BASE_DIR/vdev_file.{0,1,2}
set_tunable64 ANYRAID_MIN_TILE_SIZE 67108864

log_assert "'zpool attach -s' is refused on AnyRAID vdevs"

log_must create_pool $TESTPOOL2 anymirror1 $TEST_BASE_DIR/vdev_file.{0,1}
cap=$(zpool get -Hp -o value size $TESTPOOL2)

out=$(zpool attach -s $TESTPOOL2 anymirror1-0 $TEST_BASE_DIR/vdev_file.2 \
    2>&1)
rc=$?
[[ $rc -eq 0 ]] && log_fail "'zpool attach -s' unexpectedly succeeded"
echo "$out" | grep -q "sequential reconstruction" || \
	log_fail "unexpected error message: $out"

new_cap=$(zpool get -Hp -o value size $TESTPOOL2)
[[ "$new_cap" -eq "$cap" ]] || \
	log_fail "pool size changed after a refused attach: $cap -> $new_cap"
zpool status -P $TESTPOOL2 | grep -q "vdev_file.2" && \
	log_fail "the refused device was added to the pool"

log_must zpool attach $TESTPOOL2 anymirror1-0 $TEST_BASE_DIR/vdev_file.2
new_cap=$(zpool get -Hp -o value size $TESTPOOL2)
[[ "$new_cap" -gt "$cap" ]] || \
	log_fail "a plain attach added no capacity: $cap -> $new_cap"

log_pass "'zpool attach -s' is refused on AnyRAID vdevs"
