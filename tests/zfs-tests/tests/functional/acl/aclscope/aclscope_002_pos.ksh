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
#	Under aclscope=directory a change to a directory's ACL applies at
#	once to the files already in it, deny entries included.
#
# STRATEGY:
#	1. Create a file staff2 may look up but not read.
#	2. Add a file entry for staff2 to the directory and verify staff2
#	   reads the existing file.
#	3. Put a deny for staff1 in front and verify staff1 no longer can.
#	4. Verify root still reads it.
#

verify_runnable "both"

log_assert "aclscope=directory: a directory ACL change applies at once"
log_onexit aclscope_cleanup

aclscope_on
d=$TESTDIR/d
f=$d/f
log_must mkdir $d
aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILERW $ZFS_ACL_STAFF2 x s

log_must user_run $ZFS_ACL_STAFF1 "echo hello > $f"
log_mustnot user_run $ZFS_ACL_STAFF2 cat $f

aclscope_add $d $ZFS_ACL_STAFF2 $FILER fdi allow
log_must user_run $ZFS_ACL_STAFF2 cat $f

log_must user_run $ZFS_ACL_STAFF1 cat $f
aclscope_add $d $ZFS_ACL_STAFF1 r fdi deny
log_mustnot user_run $ZFS_ACL_STAFF1 cat $f
log_must cat $f

log_pass "aclscope=directory: a directory ACL change applies at once"
