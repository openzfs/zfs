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
#	Under aclscope=directory the lock right k of AFS lets a user take
#	a read lock without the write right, as HandleLocking() has it,
#	and not a write lock.  The directory keeps k apart from its ACL:
#	setting the ACL leaves it, and a new directory takes its parent's.
#
# STRATEGY:
#	1. Give staff2 read on the files of a directory, and verify staff2
#	   takes no lock.
#	2. Give staff2 k, and verify a shared flock() and a POSIX read lock
#	   succeed and an exclusive flock() fails.
#	3. Set the directory's ACL again and verify k stays; make a
#	   subdirectory and verify it has k too.
#	4. Verify k by group and for everyone@, that staff2 may not set k
#	   without the right to set the ACL, and may with it alone, without
#	   the right to write the directory, that bad text is refused, and
#	   that removing k takes the read lock away again.
#

verify_runnable "both"

LK=$TEST_BASE_DIR/aclscope_lk.py

function cleanup
{
	rm -f $LK
	aclscope_cleanup
}

function k_set
{
	echo "setextattr system zfs.afs_lock \"$2\" $1"
}

function k_getcmd
{
	echo "getextattr -q system zfs.afs_lock $1"
}

function k_get
{
	eval "$(k_getcmd $1)"
}

function k_rm
{
	log_must rmextattr system zfs.afs_lock $1
}

# lock <user> <sh|ex> <flock|posix>
function lock
{
	user_run $1 python3 $LK $2 $3 $f
}

log_assert "aclscope=directory: the lock right k"
log_onexit cleanup

cat > $LK <<'PY'
import fcntl, sys
kind, api, path = sys.argv[1:]
op = (fcntl.LOCK_SH if kind == "sh" else fcntl.LOCK_EX) | fcntl.LOCK_NB
with open(path) as f:
    (fcntl.flock if api == "flock" else fcntl.lockf)(f, op)
PY
log_must chmod 0644 $LK

aclscope_on
d=$TESTDIR/d
f=$d/f
log_must mkdir $d
log_must eval "echo one > $f"
aclscope_dir $d $ZFS_ACL_STAFF2 x $FILER
uid=$(id -u $ZFS_ACL_STAFF2)

log_mustnot lock $ZFS_ACL_STAFF2 sh flock
log_mustnot lock $ZFS_ACL_STAFF2 sh posix

log_must eval "$(k_set $d user:$uid)"
log_must lock $ZFS_ACL_STAFF2 sh flock
log_must lock $ZFS_ACL_STAFF2 sh posix
log_mustnot lock $ZFS_ACL_STAFF2 ex flock
[[ $(k_get $d) == "user:$uid" ]] || log_fail "k reads back as '$(k_get $d)'"

aclscope_dir $d $ZFS_ACL_STAFF2 x $FILER
[[ $(k_get $d) == "user:$uid" ]] || log_fail "setting the ACL dropped k"
log_must lock $ZFS_ACL_STAFF2 sh flock
log_must mkdir $d/sub
[[ $(k_get $d/sub) == "user:$uid" ]] || log_fail "a new directory lacks k"

log_must eval "$(k_set $d group:$(id -g $ZFS_ACL_STAFF2))"
log_must lock $ZFS_ACL_STAFF2 sh flock
log_must eval "$(k_set $d everyone@)"
log_must lock $ZFS_ACL_STAFF2 sh flock
log_mustnot user_run $ZFS_ACL_STAFF2 "$(k_set $d user:$uid)"
aclscope_dir $d $ZFS_ACL_STAFF2 xcC $FILER
log_must user_run $ZFS_ACL_STAFF2 "$(k_set $d user:$uid)"
log_must user_run $ZFS_ACL_STAFF2 "$(k_getcmd $d)"
grep -q "user:$uid" $TEST_BASE_DIR/out || \
    log_fail "staff2 with read_acl does not read k"
aclscope_dir $d $ZFS_ACL_STAFF2 x $FILER
log_mustnot eval "$(k_set $d user:x)"
log_mustnot eval "$(k_set $d user:4294967296)"
log_mustnot eval "$(k_set $f user:$uid)"

k_rm $d
k_get $d && log_fail "k is still there after removing it"
log_mustnot lock $ZFS_ACL_STAFF2 sh flock

log_pass "aclscope=directory: the lock right k"
