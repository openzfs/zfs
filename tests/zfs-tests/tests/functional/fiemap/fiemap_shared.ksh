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
#	A block clone and its source map the same physical offsets and
#	both carry SHARED.  An independent copy of the same data maps
#	elsewhere and is not SHARED.
#
# STRATEGY:
#	The pool has one disk, so every block is on vdev 0 and its
#	physical offset is its DVA offset.
#
#	1. Write a 512k file and clone it.
#	2. Both files are SHARED, at identical physical offsets.
#	3. Copy the source with dd.  Remove the copy and copy again,
#	   up to five times, until one of its blocks lands in a 16 MiB
#	   BRT range that holds a cloned block, so that the BRT's
#	   coarse range filter passes it.  The copy maps other offsets
#	   and is not SHARED.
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

log_must file_write -o create -f /$TESTPOOL/src -b 131072 -c 4 -d R
log_must sync_pool $TESTPOOL

log_must clonefile -f /$TESTPOOL/src /$TESTPOOL/clone 0 0 524288
log_must sync_pool $TESTPOOL

log_must fiemap_has_flag shared /$TESTPOOL/src
log_must fiemap_has_flag shared /$TESTPOOL/clone
log_must test "$(fiemap_physical /$TESTPOOL/src)" = \
    "$(fiemap_physical /$TESTPOOL/clone)"

# BRT_RANGESIZE, 16 MiB, in include/sys/brt_impl.h.
typeset -i range=16777216

function in_cloned_range
{
	{
		fiemap -N /$TESTPOOL/src | sed 's/^ext /src /'
		fiemap -N /$TESTPOOL/indep
	} | awk -v r=$range '
	    $1 == "src" { c[int($3 / r)] = 1 }
	    $1 == "ext" && (int($3 / r) in c) { hit = 1 }
	    END { exit !hit }'
}

typeset hit=false
for try in 1 2 3 4 5; do
	log_must dd if=/$TESTPOOL/src of=/$TESTPOOL/indep bs=128k
	log_must sync_pool $TESTPOOL
	if in_cloned_range; then
		hit=true
		break
	fi
	log_must rm /$TESTPOOL/indep
	log_must sync_pool $TESTPOOL
done
$hit || log_fail "No copy landed in a BRT range with a cloned block"

log_mustnot test "$(fiemap_physical /$TESTPOOL/src)" = \
    "$(fiemap_physical /$TESTPOOL/indep)"
log_mustnot fiemap_has_flag shared /$TESTPOOL/indep

log_pass $claim
