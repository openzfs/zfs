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
#	Under aclscope=directory the ACL a file shows is the one that
#	decides: what it inherits from its directory, without owner@ and
#	group@, and it follows the directory at once whether or not the
#	ACL made for the file is kept.
#
# STRATEGY:
#	1. Give the directory inheritable owner@ and group@ entries.
#	2. Verify getfacl on a file shows staff1's entry and no owner@ or
#	   group@.
#	3. With vfs.zfs.aclscope_cache 1 and then 0, grant staff2 read on
#	   the directory, verify staff2 reads at once and getfacl shows it,
#	   then take it away again.
#	4. Grant staff2 read with the cache on and read the file, take the
#	   entry away with the cache off, turn the cache on again, and
#	   verify staff2 cannot read: the ACL kept from before is not used.
#

verify_runnable "both"

function cleanup
{
	# Clean up even where the tunable is missing.
	set_tunable32 ACLSCOPE_CACHE 1
	aclscope_cleanup
}

log_assert "aclscope=directory: getfacl shows the ACL that decides"
log_onexit cleanup

aclscope_on
d=$TESTDIR/d
f=$d/f
log_must mkdir $d
aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILERW $ZFS_ACL_STAFF2 x s
aclscope_add $d owner@ rw fdi allow
aclscope_add $d group@ r fdi allow

log_must user_run $ZFS_ACL_STAFF1 "echo hello > $f"
acl=$(aclscope_getacl $f)
log_note "$acl"
echo "$acl" | grep -q "$(aclscope_who $ZFS_ACL_STAFF1)" || \
    log_fail "staff1's entry is missing from the file's ACL"
echo "$acl" | grep -qiE "owner@|group@" && \
    log_fail "owner@ or group@ shown in the file's ACL"

for c in 1 0; do
	aclscope_set_cache $c
	log_mustnot user_run $ZFS_ACL_STAFF2 cat $f
	aclscope_add $d $ZFS_ACL_STAFF2 $FILER fdi allow
	log_must user_run $ZFS_ACL_STAFF2 cat $f
	aclscope_getacl $f | grep -q "$(aclscope_who $ZFS_ACL_STAFF2)r" || \
	    log_fail "staff2's new entry not shown with aclscope_cache=$c"
	aclscope_del0 $d
done

aclscope_set_cache 1
aclscope_add $d $ZFS_ACL_STAFF2 $FILER fdi allow
log_must user_run $ZFS_ACL_STAFF2 cat $f
aclscope_set_cache 0
aclscope_del0 $d
log_mustnot user_run $ZFS_ACL_STAFF2 cat $f
aclscope_set_cache 1
log_mustnot user_run $ZFS_ACL_STAFF2 cat $f

log_pass "aclscope=directory: getfacl shows the ACL that decides"
