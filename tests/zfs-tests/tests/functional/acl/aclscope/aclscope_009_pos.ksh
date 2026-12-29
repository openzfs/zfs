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
#	Under aclscope=directory the owner of the file system's root
#	directory may look up and change the ACL of every directory in it,
#	as AFS lets the owner of a volume (VolumeOwner() in OpenAFS's
#	src/viced/afsfileprocs.c), and nobody else may without the rights.
#
# STRATEGY:
#	1. Make staff1 the owner of the root directory.
#	2. Give a subdirectory an ACL with lookup for staff2 and nothing
#	   for staff1, and no write_acl for anyone.
#	3. Verify staff1 lists the subdirectory and staff2 cannot change
#	   its ACL.
#	4. Verify staff1 adds read of the files for staff2, and staff2
#	   then reads a file in it while staff1 still does not.
#

verify_runnable "both"

owner=$(aclscope_stat uid $TESTDIR)

function cleanup
{
	log_must chown $owner $TESTDIR
	aclscope_cleanup
}

log_assert "aclscope=directory: the root's owner administers every directory"
log_onexit cleanup

aclscope_on
log_must chown $ZFS_ACL_STAFF1 $TESTDIR
d=$TESTDIR/d
f=$d/f
log_must mkdir $d
aclscope_dir $d $ZFS_ACL_STAFF2 x s
log_must eval "echo hello > $f"

log_must user_run $ZFS_ACL_STAFF1 ls $d
log_mustnot user_run $ZFS_ACL_STAFF2 \
    "$(aclscope_setcmd $d $ZFS_ACL_STAFF2 $FILER fdi allow)"
log_mustnot user_run $ZFS_ACL_STAFF2 cat $f
log_must user_run $ZFS_ACL_STAFF1 \
    "$(aclscope_setcmd $d $ZFS_ACL_STAFF2 $FILER fdi allow)"
log_must user_run $ZFS_ACL_STAFF2 cat $f
log_mustnot user_run $ZFS_ACL_STAFF1 cat $f

log_pass "aclscope=directory: the root's owner administers every directory"
