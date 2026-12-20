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
# 'zdb --anyraid-map' prints the loaded map, the tile layout and the on-disk
# copies at each documented verbosity level.
#
# STRATEGY:
# 1. Create a pool with an anymirror1 vdev and a plain mirror vdev
# 2. Write a file and sync, so that at least one tile is mapped and on disk
# 3. Check the default output and the output at each verbosity level
# 4. Check that a non-AnyRAID vdev and an invalid vdev are reported
#

verify_runnable "global"

cleanup() {
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	rm -f $TEST_BASE_DIR/vdev_file.{0,1,2,3}
	set_tunable64 ANYRAID_MIN_TILE_SIZE 1073741824
}

log_onexit cleanup

log_must truncate -s 512M $TEST_BASE_DIR/vdev_file.{0,1,2,3}
set_tunable64 ANYRAID_MIN_TILE_SIZE 67108864

log_assert "'zdb --anyraid-map' prints the map at every verbosity level"

log_must zpool create -f $TESTPOOL anymirror1 $TEST_BASE_DIR/vdev_file.0 \
    $TEST_BASE_DIR/vdev_file.1 mirror $TEST_BASE_DIR/vdev_file.2 \
    $TEST_BASE_DIR/vdev_file.3
log_must file_write -o create -f /$TESTPOOL/file -b 1048576 -c 1

# The tile map goes to one of four copies per txg, rotating, so dirty the
# pool and sync enough times for every copy to hold a map that reads back.
for i in {1..5}; do
	log_must file_write -o create -f /$TESTPOOL/file$i -b 1048576 -c 1
	log_must zpool sync $TESTPOOL
done

# The default level prints the in-memory map.
out=$(zdb --anyraid-map $TESTPOOL)
echo "$out" | grep -q "AnyRAID tiles:" || \
	log_fail "missing header: $out"
echo "$out" | grep -q "tile_size" || \
	log_fail "missing tile size: $out"
echo "$out" | grep -q "offset" || \
	log_fail "missing tile rows: $out"

# -v adds the tile layout table.
zdb -v --anyraid-map $TESTPOOL | grep -q "│" || \
	log_fail "-v did not print the tile layout table"

# -vv prints the copy an import would choose.
count=$(zdb -vv --anyraid-map $TESTPOOL | grep -c "^anyraid map ")
[[ $count -eq 1 ]] || log_fail "-vv printed $count copies, expected 1"

# -vvv prints all four copies of the first child.
count=$(zdb -vvv --anyraid-map $TESTPOOL | grep -c "^anyraid map ")
[[ $count -eq 4 ]] || log_fail "-vvv printed $count copies, expected 4"

# -vvvv prints every copy of every child.
count=$(zdb -vvvv --anyraid-map $TESTPOOL | grep -c "^anyraid map ")
[[ $count -eq 8 ]] || log_fail "-vvvv printed $count copies, expected 8"

# A vdev that is not an AnyRAID one is reported, not dumped.
zdb --anyraid-map $TESTPOOL 1 2>&1 | grep -q "Not an anyraid vdev" || \
	log_fail "a mirror vdev was not rejected"

# So is a vdev that does not exist.
zdb --anyraid-map $TESTPOOL 99 2>&1 | grep -q "Invalid vdev" || \
	log_fail "an invalid vdev was not reported"

log_pass "'zdb --anyraid-map' prints the map at every verbosity level"
