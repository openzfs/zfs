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
#	FIEMAP zeroes the caller's extent array before it takes any
#	lock, so a fault on the array taken then does not hold up a
#	write to the file.
#
# STRATEGY:
#	1. Write a file and sync.
#	2. Map it with the extent array in a userfaultfd region.  The
#	   first fault on the array, taken while FIEMAP zeroes it,
#	   starts a one byte pwrite() to the file and is resolved once
#	   the write returns, or after 10 seconds.  The write returns
#	   in time, and the map ends with LAST.  The zeroing touches
#	   the whole array, so copying the extents out does not fault.
#

verify_runnable "global"

claim="A fault while FIEMAP zeroes its array does not hold up a write."
log_assert $claim

typeset -r EPERM=1
typeset -r ENOSYS=38

function cleanup
{
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
}
log_onexit cleanup

# True if the last extent in the output $1 carries LAST.
function ends_last
{
	echo "$1" | awk '
	    /^ext / {
		last = 0
		for (i = 6; i <= NF; i++)
			if ($i == "last")
				last = 1
	    }
	    END { exit !last }'
}

log_must zpool create -O recordsize=128k -O compression=off \
    $TESTPOOL $DISKS

typeset f=/$TESTPOOL/f
log_must file_write -o create -f $f -b 131072 -c 4 -d R
log_must sync_pool $TESTPOOL

typeset out=$(fiemap -u $f)
typeset err=$(echo "$out" | awk '/^error /{print $2}')
# userfaultfd() fails with EPERM or ENOSYS where it is not available.
if [[ $err == $EPERM || $err == $ENOSYS ]]; then
	log_unsupported "userfaultfd is not available: $out"
fi
log_must test -z "$err"
log_must test "$(echo "$out" | awk '/^blocked /{print $2}')" = "0"
log_must ends_last "$out"

log_pass $claim
