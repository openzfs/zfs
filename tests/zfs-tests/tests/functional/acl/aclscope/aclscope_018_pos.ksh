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
#	Edges of aclscope=directory: removing the lock right k where there
#	is none, a snapshot judges as its file system does, the set-id and
#	sticky bits keep their privilege checks, and a new directory that
#	takes its parent's ACL passes its inheritable entries on.
#
# STRATEGY:
#	1. As staff1, remove zfs.afs_lock from a file and from a file of a
#	   dataset without aclscope, and as root from a directory without
#	   k, and verify each fails with ENOATTR.  staff1 may not change
#	   the directory's ACL, so it gets EACCES there.
#	2. Snapshot a file staff2 may not read and verify staff2 cannot
#	   read it through .zfs/snapshot either.
#	3. As staff1, who may store the status of its own file, verify it
#	   cannot make the file setgid to a group it is not in, nor sticky.
#	4. Make a subdirectory under aclscope=directory, set aclscope back
#	   to file, and verify a file made in the subdirectory inherits.
#

verify_runnable "global"

function cleanup
{
	datasetexists $TESTPOOL/$TESTFS@aclscope018 && \
	    destroy_snapshot $TESTPOOL/$TESTFS@aclscope018
	datasetexists $TESTPOOL/aclscope018 && \
	    destroy_dataset $TESTPOOL/aclscope018
	aclscope_cleanup
}

function enoattr
{
	user_run "$@" && log_fail "$* succeeded"
	grep -q "Attribute not found" $TEST_BASE_DIR/err || \
	    log_fail "$* did not fail with ENOATTR"
}

log_assert "aclscope=directory: k removal, snapshots, set-id, new directories"
log_onexit cleanup

aclscope_on
d=$TESTDIR/d
f=$d/f
log_must mkdir $d
aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILERW $ZFS_ACL_STAFF2 x s
log_must user_run $ZFS_ACL_STAFF1 "echo hello > $f"

# 1. Remove a list from a file, and from a directory that has none.
enoattr $ZFS_ACL_STAFF1 rmextattr system zfs.afs_lock $f
log_mustnot user_run $ZFS_ACL_STAFF1 rmextattr system zfs.afs_lock $d
grep -q "Permission denied" $TEST_BASE_DIR/err || \
    log_fail "staff1 removing k from $d did not fail with EACCES"
rmextattr system zfs.afs_lock $d 2>$TEST_BASE_DIR/err && \
    log_fail "root removed k from $d, which has none"
grep -q "Attribute not found" $TEST_BASE_DIR/err || \
    log_fail "root removing k from $d did not fail with ENOATTR"
log_must zfs create -o mountpoint=$TESTDIR/aclscope018 $TESTPOOL/aclscope018
log_must chmod 0777 $TESTDIR/aclscope018
log_must user_run $ZFS_ACL_STAFF1 touch $TESTDIR/aclscope018/f
enoattr $ZFS_ACL_STAFF1 rmextattr system zfs.afs_lock $TESTDIR/aclscope018/f

# 2.
log_mustnot user_run $ZFS_ACL_STAFF2 cat $f
log_must zfs snapshot $TESTPOOL/$TESTFS@aclscope018
log_must ls $TESTDIR/.zfs/snapshot/aclscope018/d
log_mustnot user_run $ZFS_ACL_STAFF2 \
    cat $TESTDIR/.zfs/snapshot/aclscope018/d/f
log_must user_run $ZFS_ACL_STAFF1 \
    cat $TESTDIR/.zfs/snapshot/aclscope018/d/f

# 3. The file takes the directory's group, which staff1 is not in.
log_must test "$(aclscope_stat group $f)" != "$ZFS_ACL_STAFF_GROUP"
log_must user_run $ZFS_ACL_STAFF1 chmod 0755 $f
log_mustnot user_run $ZFS_ACL_STAFF1 chmod 2755 $f
log_mustnot user_run $ZFS_ACL_STAFF1 chmod 1755 $f
log_must test "$(aclscope_stat mode $f)" = "755"
log_must user_run $ZFS_ACL_STAFF1 chmod 4755 $f

# 4.
log_must mkdir $d/sub
log_must zfs set aclscope=file $TESTPOOL/$TESTFS
log_must touch $d/sub/g
log_note "$(getfacl -q $d/sub/g)"
getfacl -q $d/sub/g | grep -q "$(aclscope_who $ZFS_ACL_STAFF1)" || \
    log_fail "a file in a directory made under aclscope=directory" \
    "did not inherit"

log_pass "aclscope=directory: k removal, snapshots, set-id, new directories"
