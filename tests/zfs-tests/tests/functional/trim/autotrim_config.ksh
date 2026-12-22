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
. $STF_SUITE/tests/functional/trim/trim.kshlib
. $STF_SUITE/tests/functional/trim/trim.cfg

#
# DESCRIPTION:
# 	Check various pool geometries stripe, mirror, anyraid, raidz.
#
# STRATEGY:
#	1. Create a pool on file vdevs to trim.
#	2. Set 'autotrim=on' on pool.
#	3. Fill the pool to a known percentage of capacity.
#	4. Verify the vdevs contain 75% or more allocated blocks.
#	5. Remove all files making it possible to trim the entire pool.
#	6. Wait for auto trim to issue trim IOs for the free blocks.
#	7. Verify the disks contain 30% or less allocated blocks.
#	8. Repeat for test for striped, mirrored, AnyRAID, and RAIDZ pools.

verify_runnable "global"

# On FreeBSD, autotrim does not reclaim space on file vdevs stored
# on a ZFS filesystem within the test framework.
if is_freebsd; then
	log_unsupported "Autotrim on file vdevs not supported on FreeBSD"
fi

log_assert "Set 'autotrim=on' verify pool disks were trimmed"

function cleanup
{
	if poolexists $TESTPOOL; then
		destroy_pool $TESTPOOL
	fi

	log_must rm -f $TRIM_VDEVS

	log_must set_tunable64 TRIM_EXTENT_BYTES_MIN $trim_extent_bytes_min
	log_must set_tunable64 TRIM_TXG_BATCH $trim_txg_batch
	log_must set_tunable64 VDEV_MIN_MS_COUNT $vdev_min_ms_count
}
log_onexit cleanup

# Minimum trim size is decreased to verify all trim sizes.
typeset trim_extent_bytes_min=$(get_tunable TRIM_EXTENT_BYTES_MIN)
log_must set_tunable64 TRIM_EXTENT_BYTES_MIN 512

# Reduced TRIM_TXG_BATCH to make trimming more frequent.
typeset trim_txg_batch=$(get_tunable TRIM_TXG_BATCH)
log_must set_tunable64 TRIM_TXG_BATCH 8

# Increased metaslabs to better simulate larger more realistic devices.
typeset vdev_min_ms_count=$(get_tunable VDEV_MIN_MS_COUNT)
log_must set_tunable64 VDEV_MIN_MS_COUNT 32

typeset VDEV_MAX_MB
typeset VDEV_MIN_MB
typeset TXGS=64

for type in "" "mirror" "anymirror0" "anymirror1" "anymirror2" "anymirror3" "raidz2" "draid"; do

	VDEV_MAX_MB=$(( floor(4 * MINVDEVSIZE * 0.75 / 1024 / 1024) ))
	VDEV_MIN_MB=$(( floor(4 * MINVDEVSIZE * 0.40 / 1024 / 1024) ))

	if [[ "$type" = "" ]]; then
		VDEVS="$TRIM_VDEV1"
	elif [[ "$type" = "mirror" ]]; then
		VDEVS="$TRIM_VDEV1 $TRIM_VDEV2"
	elif [[ "$type" =~ "anymirror" ]]; then
		VDEVS="$TRIM_VDEV1 $TRIM_VDEV2 $TRIM_VDEV3 $TRIM_VDEV4"

		# The tile map leaves room for 11 tiles (704 MiB) on each
		# vdev, and the ~250 MiB the fill leaves free can all lie in
		# the tiles of one vdev, which then holds about 450 MiB.
		VDEV_MAX_MB=$(( floor(4 * MINVDEVSIZE * 0.42 / 1024 / 1024) ))
		TXGS=128
	elif [[ "$type" = "raidz2" ]]; then
		VDEVS="$TRIM_VDEV1 $TRIM_VDEV2 $TRIM_VDEV3"
	elif [[ "$type" = "draid" ]]; then
		VDEVS="$TRIM_VDEV1 $TRIM_VDEV2 $TRIM_VDEV3 $TRIM_VDEV4"

		# The per-vdev utilization is lower due to the capacity
		# reserved for the distributed spare.
		VDEV_MAX_MB=$(( floor(4 * MINVDEVSIZE * 0.50 / 1024 / 1024) ))
		VDEV_MIN_MB=$(( floor(4 * MINVDEVSIZE * 0.45 / 1024 / 1024) ))
	fi

	log_must truncate -s $((4 * MINVDEVSIZE)) $VDEVS
	log_must zpool create -f $TESTPOOL $type $VDEVS
	# Autotrim yields to the TRIM of the new vdevs (zfs_trim_on_add) and
	# would miss frees, so let what pool creation has started complete.
	log_must zpool wait $TESTPOOL
	log_must zpool set autotrim=on $TESTPOOL

	typeset availspace=$(get_prop available $TESTPOOL)
	typeset fill_mb=$(( floor(availspace * 0.95 / 1024 / 1024) ))

	# Fill the pool, verify the vdevs are no longer sparse.
	file_write -o create -f /$TESTPOOL/file -b 1048576 -c $fill_mb -d R
	sync_pool $TESTPOOL
	verify_vdevs "-ge" "$VDEV_MAX_MB" $VDEVS

	# Remove the file, wait for trim, verify the vdevs are now sparse.
	log_must rm /$TESTPOOL/file
	wait_trim_io $TESTPOOL "ind" "$VDEV_MIN_MB" $VDEVS
	verify_vdevs "-le" "$VDEV_MIN_MB" $VDEVS

	log_must zpool destroy $TESTPOOL
	log_must rm -f $VDEVS
done

log_pass "Auto trim successfully shrunk vdevs"
