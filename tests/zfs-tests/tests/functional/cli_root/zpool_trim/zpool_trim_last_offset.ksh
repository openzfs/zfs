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
. $STF_SUITE/tests/functional/cli_root/zpool_trim/zpool_trim.kshlib

#
# DESCRIPTION:
# A manual TRIM must trim the free space at the start of every metaslab.
#
# STRATEGY:
# 1. Create a pool on a sparse file vdev and fill most of it with random
#    data, so that the metaslabs it uses hold non-zero bytes.
# 2. Remove the data and sync until its space is free again.
# 3. Trim the pool and wait for the TRIM to complete.  Trimming a file vdev
#    punches holes, which read back as zeros.
# 4. Verify that almost no non-zero bytes remain in the allocatable space.
#    A recorded offset which wrongly includes the 4 MiB front labels makes
#    the TRIM skip the first 4 MiB of each metaslab after the first.
#

# On FreeBSD, manual 'zpool trim' does not reclaim space on file
# vdevs stored on a ZFS filesystem within the test framework.
if is_freebsd; then
	log_unsupported "Manual trim on file vdevs not supported on FreeBSD"
fi

function cleanup
{
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	rm -rf "$TESTDIR"
}
log_onexit cleanup

VDEV="$TESTDIR/vdev"
LABEL_MB=4

log_must mkdir -p "$TESTDIR"
log_must truncate -s $MINVDEVSIZE "$VDEV"
log_must zpool create -O compression=off -O recordsize=1M $TESTPOOL "$VDEV"

mntpnt=$(get_prop mountpoint $TESTPOOL)
avail=$(get_prop available $TESTPOOL)
log_must dd if=/dev/urandom of="$mntpnt/file" bs=1048576 \
    count=$((avail * 9 / 10 / 1048576))
sync_pool $TESTPOOL
log_must rm "$mntpnt/file"

# The file may be freed in the background.  Once it is, one more sync
# returns its space from the deferred frees to the metaslabs.
typeset -i i=0
while [[ $(get_pool_prop allocated $TESTPOOL) -gt $((4 * 1048576)) ]]; do
	((i++ > 60)) && log_fail "The removed file was not freed"
	sync_pool $TESTPOOL
	sleep 0.5
done
sync_pool $TESTPOOL

log_must zpool trim -w $TESTPOOL
log_must zpool export $TESTPOOL

# Skip the front labels, and the back labels with the end of the space
# after the last metaslab, which was never written.
nonzero=$(dd if="$VDEV" bs=1048576 skip=$LABEL_MB \
    count=$((MINVDEVSIZE / 1048576 - LABEL_MB - 1)) 2>/dev/null | \
    tr -d '\000' | wc -c)
log_note "non-zero bytes left in the allocatable space: $nonzero"

# What stays allocated, the MOS and the space maps, takes about 1 MiB.
# Skipping the start of a metaslab leaves 4 MiB of data in each one that
# the file used.
if [[ $nonzero -gt $((4 * 1048576)) ]]; then
	log_fail "Manual TRIM left free space untrimmed ($nonzero bytes)"
fi

log_pass "Manual TRIM trims the start of every metaslab"
