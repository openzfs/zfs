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
# Copyright (c) 2026 by Showta Ishizaki
#

. $STF_SUITE/tests/functional/acl/aclscope/aclscope.kshlib

#
# DESCRIPTION:
#	Under aclscope=directory a hard link may only be made in the
#	directory the file is in, and a renamed file follows the ACL of
#	the directory it lands in.
#
# STRATEGY:
#	1. Verify ln within a directory works and across directories
#	   fails with EXDEV.
#	2. Rename the file into a directory that gives staff2 read and
#	   staff1 only search, and verify the access turned over.
#

verify_runnable "both"

log_assert "aclscope=directory: links stay in one directory, rename follows"
log_onexit aclscope_cleanup

aclscope_on
d=$TESTDIR/d
e=$TESTDIR/e
log_must mkdir $d $e
aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILERW
aclscope_dir $e $ZFS_ACL_STAFF2 $DIRRW $FILERW $ZFS_ACL_STAFF1 x s

log_must user_run $ZFS_ACL_STAFF1 "echo hello > $d/f"
log_must ln $d/f $d/g
log_mustnot ln $d/f $e/g
ln $d/f $e/g 2>&1 | grep -qi "cross-device" || \
    log_fail "cross-directory link did not fail with EXDEV"

log_must rm $d/g
log_must user_run $ZFS_ACL_STAFF1 cat $d/f
log_mustnot user_run $ZFS_ACL_STAFF2 cat $d/f
log_must mv $d/f $e/f
log_must user_run $ZFS_ACL_STAFF2 cat $e/f
log_mustnot user_run $ZFS_ACL_STAFF1 cat $e/f

log_pass "aclscope=directory: links stay in one directory, rename follows"
