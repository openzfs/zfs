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

. $STF_SUITE/tests/functional/projectquota/projectquota_common.kshlib

#
# DESCRIPTION:
#	Symlinks that OpenZFS 2.4.5 created with a project ID keep working and
#	keep being accounted to their project.
#
# STRATEGY:
#	1. Import a pool made by 2.4.5.  In its file system, a and a2 have
#	   project 1001 and b has project 1002, all with the inherit flag.
#	   a holds a file and the symlinks l1 to l4, which carry ID 1001.
#	   "none" is in no project and holds the symlink l0, with ID 0.
#	2. Rename and hard link the symlinks within the project, which is
#	   allowed, and into the other one, which fails with EXDEV.  The
#	   project's object count doesn't change.
#	3. Remove one, and replace one with "ln -sfn".  Each takes one object
#	   off the project's count, since the new symlink has no project ID.
#
# The pool was made with
#	zpool create -d -o feature@userobj_accounting=enabled \
#	    -o feature@project_quota=enabled -o ashift=9 -O compression=lz4 \
#	    projsym projectid_symlink.dat
#

verify_runnable "global"

POOL=projsym
DIR=$TEST_BASE_DIR/dir.projectid_008_pos.$$
IMG=$STF_SUITE/tests/functional/projectquota/projectid_symlink.dat.bz2
MNT=/$POOL.$$

function cleanup
{
	poolexists $POOL && destroy_pool $POOL
	rm -rf $DIR
}

function syscall # rename|link old new
{
	python3 -c '
import errno, os, sys
f, old, new = sys.argv[1:]
try:
    if f == "rename":
        os.rename(old, new)
    else:
        os.link(old, new, follow_symlinks=False)
except OSError as e:
    print(errno.errorcode[e.errno])
' "$@"
}

function check_syscall # expected-error rename|link old new
{
	typeset want=$1 err; shift
	err=$(syscall "$@")
	[[ $err == "$want" ]] || log_fail "$*: \"$err\", expected \"$want\""
	log_note "$*: ${err:-allowed}"
}

function check_count # expected
{
	typeset n
	sync_pool $POOL
	n=$(get_prop projectobjused@1001 $POOL)
	[[ $n == $1 ]] || log_fail "project 1001 has $n objects, not $1"
}

log_onexit cleanup
log_assert "Symlinks with a project ID from 2.4.5 keep working"

log_must mkdir -p $DIR
log_must eval "bzcat $IMG > $DIR/projectid_symlink.dat"
log_must zpool import -d $DIR -o cachefile=none -N $POOL
log_must zfs set mountpoint=$MNT $POOL
ismounted $POOL || log_must zfs mount $POOL

# a, a2, the file and l1 to l4
check_count 7

check_syscall "" rename $MNT/a/l1 $MNT/a/l1.old
check_syscall "" rename $MNT/a/l1.old $MNT/a2/l1
check_syscall "" link $MNT/a/l2 $MNT/a2/l2
check_syscall EXDEV rename $MNT/a/l2 $MNT/b/l2
check_syscall EXDEV link $MNT/a/l2 $MNT/b/l2
check_syscall EXDEV rename $MNT/none/l0 $MNT/a/l0
check_syscall "" rename $MNT/a/l4 $MNT/none/l4
log_must eval "[[ $(readlink $MNT/a2/l1) == file && $(readlink $MNT/a2/l2) == file ]]"
check_count 7

log_must rm $MNT/a2/l1
check_count 6
log_must ln -sfn file $MNT/a/l3
check_count 5
log_must cmp $MNT/a/l3 $MNT/a/file

log_pass "Symlinks with a project ID from 2.4.5 keep working"
