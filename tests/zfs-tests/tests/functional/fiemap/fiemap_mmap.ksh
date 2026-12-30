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
#	Data written through a shared mapping and not yet written back
#	maps as data, not as a hole.
#
# STRATEGY:
#	1. Truncate a file to 1 MiB, so it is all hole.
#	2. From one process, write its first page through a MAP_SHARED
#	   mapping and map it with no msync() and no FIEMAP_FLAG_SYNC.
#	   An extent starts at logical 0.
#

verify_runnable "global"

claim="FIEMAP maps data written through mmap() before writeback."
log_assert $claim

function cleanup
{
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
}
log_onexit cleanup

log_must zpool create -O recordsize=128k -O compression=off \
    $TESTPOOL $DISKS

typeset f=/$TESTPOOL/mapped
log_must truncate -s 1M $f
log_must eval "fiemap -m $f | awk '
    \$1 == \"ext\" && \$2 == 0 { hit = 1 }
    END { exit !hit }'"

log_pass $claim
