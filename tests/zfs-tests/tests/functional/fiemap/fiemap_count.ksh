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
# Copyright (c) 2026 by the OpenZFS project.  All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/fiemap/fiemap.kshlib

#
# DESCRIPTION:
#	FIEMAP honours fm_extent_count.  Zero counts the extents
#	without returning any, and an array smaller than the map is
#	filled without flagging its last extent LAST.  One call
#	returns at most 8192 extents, however large the array is.
#
# STRATEGY:
#	1. Write two 64k regions with a hole between.  The hole makes
#	   at least two extents however the blocks are allocated.
#	2. A count request reports as many extents as a full map.
#	3. An array of one returns one extent, not flagged LAST.
#	4. Write a file of 8208 records.  With NOMERGE a count request
#	   reports them all, and an array with room for them all
#	   returns 8192 extents, the last not flagged LAST.
#	5. Mapping again from the end of the last one returns the
#	   other 16 and ends with LAST.
#

verify_runnable "global"

claim="FIEMAP honours fm_extent_count."
log_assert $claim

function cleanup
{
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
}
log_onexit cleanup

log_must zpool create -O recordsize=4k $TESTPOOL $DISKS
log_must file_write -o create -f /$TESTPOOL/f -b 4096 -c 16 -d R
log_must file_write -o overwrite -f /$TESTPOOL/f -b 4096 \
    -s $((48 * 4096)) -c 16 -d R
log_must sync_pool $TESTPOOL

typeset full=$(fiemap_mapped /$TESTPOOL/f)
log_must test "$full" -ge 2

log_must test "$(fiemap_mapped -c 0 /$TESTPOOL/f)" -eq "$full"
log_must test "$(fiemap_nr_extents -c 0 /$TESTPOOL/f)" -eq 0

log_must test "$(fiemap_nr_extents -c 1 /$TESTPOOL/f)" -eq 1
log_mustnot fiemap_has_flag last -c 1 /$TESTPOOL/f

# ZFS_FIEMAP_MAX_EXTENTS in module/os/linux/zfs/zfs_fiemap.c.
typeset -i max=8192 n=8208
typeset big=/$TESTPOOL/big
log_must file_write -o create -f $big -b 4096 -c $n -d R
log_must sync_pool $TESTPOOL

log_must test "$(fiemap_mapped -N -c 0 $big)" -eq $n
log_must test "$(fiemap_nr_extents -N -c $n $big)" -eq $max
log_mustnot fiemap_ends_last -N -c $n $big

# The file has no holes, so the lengths add up to the end of the last
# extent.
typeset -i end=$(fiemap_logical_sum -N -c $n $big)
log_must test $end -eq $((max * 4096))
log_must test "$(fiemap_logical -N -c 1 -s $end $big)" = "$end"
log_must test "$(fiemap_nr_extents -N -c $n -s $end $big)" -eq $((n - max))
log_must fiemap_ends_last -N -c $n -s $end $big

log_pass $claim
