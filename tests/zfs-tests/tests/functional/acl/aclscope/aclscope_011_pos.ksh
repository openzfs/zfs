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
#	Under aclscope=directory a file with more than one name cannot be
#	renamed into another directory (OpenAFS SAFSS_Rename()), a new
#	directory takes its parent's ACL as it is (SAFSS_MakeDir()), and
#	a chown by root leaves the mode alone.
#
# STRATEGY:
#	1. Rename a file with two names across directories; expect EXDEV.
#	2. Make a directory with a mode that would grant everyone@ and
#	   compare its ACL with its parent's.
#	3. chown a file as root and compare the mode.
#

verify_runnable "both"

log_assert "aclscope=directory: rename of linked files, mkdir, chown"
log_onexit aclscope_cleanup

function rename_errno
{
	python3 -c '
import errno, os, sys
try:
	os.rename(sys.argv[1], sys.argv[2])
except OSError as e:
	print(errno.errorcode[e.errno])
	sys.exit(1)
print("OK")' "$@"
}

aclscope_on
d=$TESTDIR/d
e=$TESTDIR/e
log_must mkdir $d $e
log_must eval "echo one > $d/f"
log_must ln $d/f $d/g

out=$(rename_errno $d/g $e/g)
log_note "rename $d/g $e/g: $out"
[[ $out == EXDEV ]] || \
    aclscope_soft_fail "a linked file moved to another directory"
out=$(rename_errno $d/g $d/h)
[[ $out == OK ]] || aclscope_soft_fail "rename within the directory: $out"
log_must rm -f $d/h $e/g
out=$(rename_errno $d/f $e/f)
[[ $out == OK ]] || aclscope_soft_fail "rename of a file with one name: $out"

aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILERW $ZFS_ACL_STAFF2 x $FILER
log_must mkdir -m 0777 $d/sub
pacl=$(aclscope_getacl $d | grep -v '^#')
sacl=$(aclscope_getacl $d/sub | grep -v '^#')
log_note "parent: $pacl"
log_note "new: $sacl"
[[ "$pacl" == "$sacl" ]] || \
    aclscope_soft_fail "the new directory's ACL is not its parent's"

f=$e/f
log_must chmod 0604 $f
log_must chown $ZFS_ACL_STAFF1 $f
mode=$(aclscope_stat mode $f)
[[ $mode == 604 ]] || aclscope_soft_fail "chown changed the mode to $mode"

aclscope_soft_done
log_pass "aclscope=directory: rename of linked files, mkdir, chown"
