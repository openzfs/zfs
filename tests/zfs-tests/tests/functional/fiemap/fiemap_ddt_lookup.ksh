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

. $STF_SUITE/tests/functional/fiemap/fiemap.kshlib

#
# DESCRIPTION:
#	FIEMAP returns a failed read of a DDT object as an error, rather
#	than map the block as not shared.
#
# STRATEGY:
#	1. Write a file with dedup=on and sync.
#	2. Fail a lookup in the DDT objects.  FIEMAP must return the error.
#	3. FIEMAP must succeed when it is tried again.
#

verify_runnable "global"
verify_inject_points

claim="FIEMAP returns a failed DDT lookup as an error."
log_assert $claim

function cleanup
{
	zinject -c all
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
}
log_onexit cleanup

set -A d $DISKS
log_must zpool create -O recordsize=128k -O compression=off -O dedup=on \
    $TESTPOOL ${d[0]}

typeset f=/$TESTPOOL/f
log_must dd if=/dev/urandom of=$f bs=128k count=4 status=none
log_must sync_pool $TESTPOOL

log_must zinject -q -n ddt_contains:lookup -e io $TESTPOOL
log_must test "$(fiemap_errno $f)" -eq 5
log_must fiemap $f

log_pass $claim
