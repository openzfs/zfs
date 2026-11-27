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
# Copyright (c) 2019 by Tim Chase. All rights reserved.
# Copyright (c) 2019 Lawrence Livermore National Security, LLC.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zpool_initialize/zpool_initialize.kshlib
. $STF_SUITE/tests/functional/cli_root/zpool_trim/zpool_trim.kshlib

#
# DESCRIPTION:
# After trimming, the disk is actually trimmed.
#
# STRATEGY:
# 1. Create a one-disk pool using a sparse file, on a pool of its own.
# 2. Initialize the pool and verify the file vdev is no longer sparse.
# 3. Trim the pool and verify the file vdev is again sparse.
#

# On FreeBSD, manual 'zpool trim' does not reclaim space on file
# vdevs stored on a ZFS filesystem within the test framework.
if is_freebsd; then
	log_unsupported "Manual trim on file vdevs not supported on FreeBSD"
fi

function cleanup
{
	if poolexists $TESTPOOL; then
		destroy_pool $TESTPOOL
	fi

	if poolexists $TESTPOOL1; then
		destroy_pool $TESTPOOL1
	fi

	log_must set_tunable64 TRIM_EXTENT_BYTES_MIN $trim_extent_bytes_min
}
log_onexit cleanup

#
# Keep the file vdev on a pool of our own, on a dataset with zle compression,
# so that its size on disk does not depend on where $TESTDIR is or on how that
# pool compresses.  zle stores the pattern zpool initialize writes at full
# size, since the pattern has no zero bytes.  du reports the blocks a file had
# at its pool's last txg sync, so sync that pool before each du.
#
DISK1=${DISKS%% *}
LARGESIZE=$((MINVDEVSIZE * 4))
LARGEFILE="/$TESTPOOL1/largefile"

# Reduce trim size to allow for tighter tolerance below when checking.
typeset trim_extent_bytes_min=$(get_tunable TRIM_EXTENT_BYTES_MIN)
log_must set_tunable64 TRIM_EXTENT_BYTES_MIN 512

log_must zpool create -f -O compression=zle $TESTPOOL1 $DISK1
log_must truncate -s $LARGESIZE "$LARGEFILE"
log_must zpool create $TESTPOOL "$LARGEFILE"

sync_pool $TESTPOOL1
original_size=$(du -k "$LARGEFILE" | awk '{print $1 * 1024}')

log_must zpool initialize $TESTPOOL

while [[ "$(initialize_progress $TESTPOOL $LARGEFILE)" -lt "100" ]]; do
        sleep 0.5
done

sync_pool $TESTPOOL1
new_size=$(du -k "$LARGEFILE" | awk '{print $1 * 1024}')
log_must within_tolerance $new_size $LARGESIZE $((200 * 1024 * 1024))

log_must zpool trim $TESTPOOL

while [[ "$(trim_progress $TESTPOOL $LARGEFILE)" -lt "100" ]]; do
        sleep 0.5
done

sync_pool $TESTPOOL1
new_size=$(du -k "$LARGEFILE" | awk '{print $1 * 1024}')
log_must within_tolerance $new_size $original_size $((128 * 1024 * 1024))

log_pass "Trimmed appropriate amount of disk space"
