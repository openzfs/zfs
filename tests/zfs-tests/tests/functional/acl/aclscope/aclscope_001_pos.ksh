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
#	Under aclscope=directory chmod(2) succeeds, changes the mode and
#	leaves every ACL alone, and the owner bits of the mode restrict what
#	the ACL gives, for the owner too, as in AFS: "If the first r mode
#	bit is not set, no one (including the owner) can read the file"
#	(Admin Guide, HDRWQ580).  root is not restricted.
#
# STRATEGY:
#	1. Give staff1 read and write in a directory, staff2 only search.
#	2. As staff1 create a file and chmod it 000.
#	3. Verify the mode is 000, the ACL the file shows is unchanged but
#	   for the deny entry for everyone@ that stands for the mode,
#	   staff1 neither reads nor writes it, and root does both.
#	4. chmod it 0444 and verify staff1 reads it and does not write it.
#	5. As root chmod it 0777 and verify staff2 still cannot read it.
#

verify_runnable "both"

# The ACL of $1 as shown, less the deny entry for everyone@ that
# stands for the owner bits of the mode.
function acl_less_mode
{
	aclscope_getacl $1 | grep -v -e '^D::EVERYONE@:' -e 'everyone@:.*:deny$'
}

log_assert "aclscope=directory: the owner bits of the mode restrict all"
log_onexit aclscope_cleanup

aclscope_on
d=$TESTDIR/d
f=$d/f
log_must mkdir $d
aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILERW $ZFS_ACL_STAFF2 x s

log_must user_run $ZFS_ACL_STAFF1 "echo hello > $f"
before=$(acl_less_mode $f)
log_must user_run $ZFS_ACL_STAFF1 chmod 000 $f
log_must test "$(aclscope_stat mode $f)" = "0"
after=$(acl_less_mode $f)
log_must test "$before" = "$after"
log_mustnot user_run $ZFS_ACL_STAFF1 cat $f
log_mustnot user_run $ZFS_ACL_STAFF1 "echo again >> $f"
log_must cat $f
log_must eval "echo root >> $f"

log_must user_run $ZFS_ACL_STAFF1 chmod 0444 $f
log_must user_run $ZFS_ACL_STAFF1 cat $f
log_mustnot user_run $ZFS_ACL_STAFF1 "echo again >> $f"
log_mustnot user_run $ZFS_ACL_STAFF1 "echo again > $f"
log_must user_run $ZFS_ACL_STAFF1 chmod 0600 $f
log_must user_run $ZFS_ACL_STAFF1 "echo again >> $f"

log_must chmod 0777 $f
log_mustnot user_run $ZFS_ACL_STAFF2 cat $f
log_mustnot user_run $ZFS_ACL_STAFF2 "echo no >> $f"

log_pass "aclscope=directory: the owner bits of the mode restrict all"
