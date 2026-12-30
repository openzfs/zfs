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
#	FIEMAP fails cleanly on a directory or a FIFO, with
#	EOPNOTSUPP, on a request flag it does not know, with EBADR,
#	and on an indirect block it cannot read, with EIO.  It
#	accepts FIEMAP_FLAG_XATTR.
#
# STRATEGY:
#	1. A directory and a FIFO return EOPNOTSUPP.
#	2. 0x02000000, not a FIEMAP flag, returns EBADR on a regular
#	   file, FIEMAP_FLAG_XATTR succeeds on it, and the pool is
#	   healthy afterwards.
#	3. With checksum errors injected into its level 1 block, a two
#	   record file returns EIO, as a read would, not ECKSUM.
#

verify_runnable "global"

claim="FIEMAP fails cleanly on bad requests and unreadable blocks."
log_assert $claim

typeset -r EIO=5
typeset -r EBADR=53
typeset -r EOPNOTSUPP=95

function cleanup
{
	zinject -c all
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
}
log_onexit cleanup

log_must zpool create -O recordsize=128k $TESTPOOL $DISKS

log_must mkdir /$TESTPOOL/dir
log_must test "$(fiemap_errno /$TESTPOOL/dir)" -eq $EOPNOTSUPP

log_must mkfifo /$TESTPOOL/fifo
log_must test "$(fiemap_errno /$TESTPOOL/fifo)" -eq $EOPNOTSUPP

log_must file_write -o create -f /$TESTPOOL/f -b 131072 -c 1 -d R
log_must test "$(fiemap_errno -f 0x02000000 /$TESTPOOL/f)" -eq $EBADR
log_must test -z "$(fiemap_errno -x /$TESTPOOL/f)"

log_must eval "zpool status -x $TESTPOOL | grep -q 'is healthy'"

log_must zfs create $TESTPOOL/inj
typeset g=/$TESTPOOL/inj/g
log_must file_write -o create -f $g -b 131072 -c 2 -d R
log_must zfs unmount $TESTPOOL/inj
log_must zfs mount $TESTPOOL/inj
log_must zinject -a -t data -e checksum -T read -l 1 -f 100 $g
log_must test "$(fiemap_errno $g)" -eq $EIO

log_pass $claim
