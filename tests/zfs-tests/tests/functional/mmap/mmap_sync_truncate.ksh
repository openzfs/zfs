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

#
# DESCRIPTION:
#	A dirty page of a shared mapping written back by msync(2) while
#	ftruncate(2) cuts the file short of the page must not be written
#	past the new end of the file.  Extending the file again must not
#	bring the page's data back.
#
# STRATEGY:
#	1. Store into the page at 712M of a 768M file through a shared
#	   mapping.
#	2. Run msync(2) with MS_SYNC on the page and ftruncate(2) to 48M at
#	   the same time from two threads.
#	3. Extend the file to 768M again and verify that the page at 712M
#	   reads back as zeros.
#	4. Repeat for 30 seconds.
#

verify_runnable "global"

FS=$TESTPOOL/$TESTFS
FILE=$TESTDIR/mmap_sync_truncate

function cleanup
{
	log_must rm -f $FILE
	log_must zfs inherit recordsize $FS
}

log_assert "Writeback racing a truncate writes nothing past the new EOF"

log_onexit cleanup

log_must zfs set recordsize=1M $FS
log_must mmap_sync_truncate $FILE 30

log_pass "Writeback racing a truncate writes nothing past the new EOF"
