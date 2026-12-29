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
#	After a device removal FIEMAP reports where each remapped
#	block lives now, and never an offset on the indirect vdev.
#
# STRATEGY:
#	With two top-level vdevs the vdev id is the top bit of
#	fe_physical.  Removing the second disk leaves an indirect
#	vdev, and its blocks are remapped to the first.  A split
#	block cannot be remapped and is UNKNOWN, with no address.
#
#	1. Write 64 MiB across two disks.  Some extents are on the
#	   second.
#	2. Remove it.  No extent is on it any more, and every UNKNOWN
#	   extent has physical offset 0.
#

verify_runnable "global"

claim="FIEMAP does not report indirect vdev offsets as physical."
log_assert $claim

function cleanup
{
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
}
log_onexit cleanup

set -A d $DISKS
if (( ${#d[@]} < 2 )); then
	log_unsupported "Needs at least two disks"
fi

log_must zpool create -O recordsize=128k -O compression=off \
    $TESTPOOL ${d[0]} ${d[1]}

typeset vdev1=9223372036854775808

log_must file_write -o create -f /$TESTPOOL/f -b 1048576 -c 64 -d R
log_must sync_pool $TESTPOOL
log_must eval "fiemap /$TESTPOOL/f | awk -v vdev1=$vdev1 '
    \$1 == \"ext\" && \$3 >= vdev1 { n++ }
    END { exit n == 0 }'"

if ! zpool remove $TESTPOOL ${d[1]} 2>/dev/null; then
	log_unsupported "Pool layout does not support device removal"
fi
log_must zpool wait -t remove $TESTPOOL
log_must sync_pool $TESTPOOL

log_must test "$(fiemap_mapped /$TESTPOOL/f)" -ge 1
log_must eval "fiemap /$TESTPOOL/f | awk -v vdev1=$vdev1 '
    \$1 == \"ext\" && \$0 ~ /unknown/ && \$3 != 0 { bad = 1 }
    \$1 == \"ext\" && \$0 !~ /unknown/ && \$3 >= vdev1 { bad = 1 }
    END { exit bad }'"

log_must eval "zpool status -x $TESTPOOL | grep -q 'is healthy'"
log_pass $claim
