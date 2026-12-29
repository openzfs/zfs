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
#	Under aclscope=directory the owner of a file has no rights the
#	directory's ACL does not give, a file takes no ACL of its own, and
#	root keeps its privilege.
#
# STRATEGY:
#	1. Let staff1 create a file, then take staff1's file rights away.
#	2. Verify staff1 can neither read, chmod nor set an ACL on it.
#	3. Verify setting an ACL on the file fails with EOPNOTSUPP even
#	   for root, and that root reads and chmods it.
#	4. Verify staff1 cannot set the set-user-ID bit where it may chmod,
#	   and that chown and chgrp fail with EPERM for staff1, its owner,
#	   as Check_PermissionRights() in OpenAFS's
#	   src/viced/afsfileprocs.c has it, while root may.
#

verify_runnable "both"

log_assert "aclscope=directory: no implicit owner rights, root keeps its own"
log_onexit aclscope_cleanup

aclscope_on
d=$TESTDIR/d
f=$d/f
log_must mkdir $d
aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILERW

log_must user_run $ZFS_ACL_STAFF1 "echo hello > $f"
log_must test "$(aclscope_stat owner $f)" = "$ZFS_ACL_STAFF1"
# A new file takes its directory's group.
log_must chgrp 0 $f
aclscope_dir $d $ZFS_ACL_STAFF1 x $FILERW
aclscope_eacces $ZFS_ACL_STAFF1 chmod 04755 $f
aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILERW
grp=$(aclscope_stat group $f)
log_must test "$grp" != "$ZFS_ACL_STAFF_GROUP"
aclscope_eperm $ZFS_ACL_STAFF1 chgrp $ZFS_ACL_STAFF_GROUP $f
aclscope_eperm $ZFS_ACL_STAFF1 chown $ZFS_ACL_STAFF2 $f
log_must test "$(aclscope_stat owner $f):$(aclscope_stat group $f)" = \
    "$ZFS_ACL_STAFF1:$grp"
log_must chgrp $ZFS_ACL_STAFF_GROUP $f
log_must chown $ZFS_ACL_STAFF2 $f
log_must chown $ZFS_ACL_STAFF1 $f

aclscope_dir $d $ZFS_ACL_STAFF1 x "s"
log_mustnot user_run $ZFS_ACL_STAFF1 cat $f
log_mustnot user_run $ZFS_ACL_STAFF1 chmod 0600 $f
log_mustnot user_run $ZFS_ACL_STAFF1 \
    "$(aclscope_setcmd $f $ZFS_ACL_STAFF1 r "" allow)"

out=$(eval "$(aclscope_setcmd $f $ZFS_ACL_STAFF2 r "" allow)" 2>&1)
log_note "$out"
echo "$out" | grep -q "Operation not supported" || \
    log_fail "setting an ACL on a file did not fail with EOPNOTSUPP"
log_must cat $f
log_must chmod 0600 $f

log_pass "aclscope=directory: no implicit owner rights, root keeps its own"
