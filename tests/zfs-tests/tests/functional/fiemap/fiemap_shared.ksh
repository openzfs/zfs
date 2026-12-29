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
#	The cloned blocks of a file and their clones map the same
#	physical offsets and both carry SHARED.  The blocks of the
#	file that are not cloned are not SHARED.
#
# STRATEGY:
#	1. Write a file of four 128k blocks in one txg, on a pool of
#	   one disk.  One allocator places them all, so the BRT's
#	   coarse range filter passes the uncloned blocks along with
#	   the cloned ones.
#	2. Clone the first two blocks to a new file.
#	3. With NOMERGE, which gives one extent per block, the first
#	   two extents of the source are SHARED and the last two are
#	   not.
#	4. The two extents of the clone are SHARED, at the physical
#	   offsets of the first two of the source.
#

verify_runnable "global"

claim="FIEMAP flags cloned extents SHARED at the source's offsets."
log_assert $claim

function cleanup
{
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
}
log_onexit cleanup

log_must zpool create -o feature@block_cloning=enabled \
    -O recordsize=128k $TESTPOOL ${DISKS%% *}

typeset src=/$TESTPOOL/src
typeset clone=/$TESTPOOL/clone
log_must file_write -o create -f $src -b 131072 -c 4 -d R
log_must sync_pool $TESTPOOL

log_must clonefile -f $src $clone 0 0 262144
log_must sync_pool $TESTPOOL

log_must test "$(fiemap_nr_extents -N $src)" -eq 4
log_must test "$(fiemap_nr_extents -N -l 262144 $src)" -eq 2
log_must fiemap_all_flag shared -N -l 262144 $src
log_mustnot fiemap_has_flag shared -N -s 262144 $src

log_must test "$(fiemap_nr_extents -N $clone)" -eq 2
log_must fiemap_all_flag shared -N $clone
log_must test "$(fiemap_physical -N $clone)" = \
    "$(fiemap_physical -N -l 262144 $src)"

log_pass $claim
