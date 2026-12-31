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
# Copyright (c) 2026 by Stéphane Graber. All rights reserved.
#

. $STF_SUITE/tests/functional/truncate/truncate.cfg
. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
# Truncating a file in the same txg as a write which added a new last
# block must not leave a stale maxblkid on disk.
#
# STRATEGY:
# 1. Create a multi-block file and sync it
# 2. Append a new last block and truncate the file, in the same txg
# 3. Grow the file's single block to a non-power-of-2 size
# 4. Verify the on-disk maxblkid is 0
# 5. Verify the file can be extended after an export and import
#

verify_runnable "global"

fs=$TESTPOOL/$TESTFS/maxblkid
file=$TESTDIR/maxblkid/file

function cleanup
{
	poolexists $TESTPOOL || zpool import $TESTPOOL
	datasetexists $fs && destroy_dataset $fs
}

log_assert "Truncating a file doesn't leave a stale maxblkid on disk"
log_onexit cleanup

log_must zfs create -o recordsize=16k $fs
log_must dd if=/dev/urandom of=$file bs=16k count=128
sync_pool $TESTPOOL
log_must zfs set recordsize=128k $fs

# Both operations must land in the same txg.
echo x >>$file && : >$file || log_fail "Failed to append and truncate"

log_must eval "head -c 20000 /dev/urandom >>$file"
sync_pool $TESTPOOL

obj=$(get_objnum $file)
maxblkid=$(zdb -dddd $fs $obj | awk '/dnode maxblkid:/ {print $3}')
log_must test "$maxblkid" = "0"

log_must zpool export $TESTPOOL
log_must zpool import $TESTPOOL
log_must eval "head -c 20000 /dev/urandom >>$file"
log_must test "$(stat_size $file)" = "40000"

log_pass "Truncating a file doesn't leave a stale maxblkid on disk"
