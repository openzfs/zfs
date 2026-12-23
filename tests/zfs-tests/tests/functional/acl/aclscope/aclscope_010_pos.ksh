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
#	Under aclscope=directory the rules OpenAFS applies where a plain
#	NFSv4 ACL would decide otherwise hold (OpenAFS's
#	src/viced/afsfileprocs.c, measured against an OpenAFS cell):
#	a file's status takes the read right; the owner with insert may
#	store a status, set-id bits included, but not read; removing takes
#	delete on the directory and nothing else; a lock takes the write
#	right; a link checks the rights before EXDEV; a non-owner writes
#	only with the owner's read or execute bit; the times are a status
#	for the owner too; a refused set-id or ACL answers EACCES.  A chown
#	keeps the mode, and a file whose directory gives its files nothing
#	still shows an ACL.
#
# STRATEGY:
#	Set up each case with root and check it as staff1 (the owner of
#	the files) or staff2.
#

verify_runnable "both"

log_assert "aclscope=directory: the AFS rules that differ from NFSv4"
log_onexit aclscope_cleanup

aclscope_on
d=$TESTDIR/d
e=$TESTDIR/e
f=$d/f
log_must mkdir $d $e
log_must eval "printf '#!/bin/sh\nexit 0\n' > $f"
log_must chown $ZFS_ACL_STAFF1 $f
log_must chmod 0644 $f

# The status takes the read right
aclscope_dir $d $ZFS_ACL_STAFF2 x c
aclscope_eacces $ZFS_ACL_STAFF2 stat $f
aclscope_dir $d $ZFS_ACL_STAFF2 x $FILER
log_must user_run $ZFS_ACL_STAFF2 stat $f

# The owner with insert stores a status, set-id too, and does not read
aclscope_dir $d $ZFS_ACL_STAFF1 xwp s
log_must user_run $ZFS_ACL_STAFF1 chmod 0640 $f
log_must user_run $ZFS_ACL_STAFF1 chmod 04640 $f
log_mustnot user_run $ZFS_ACL_STAFF1 cat $f
aclscope_eperm $ZFS_ACL_STAFF1 chown $ZFS_ACL_STAFF2 $f
log_must chmod 0644 $f

# Without insert or the write right the owner stores no status, times
# included; a refused set-id answers EACCES
aclscope_dir $d $ZFS_ACL_STAFF1 x $FILER
aclscope_eacces $ZFS_ACL_STAFF1 chmod 0640 $f
aclscope_eacces $ZFS_ACL_STAFF1 touch $f
aclscope_eacces $ZFS_ACL_STAFF1 touch -t 200001010000 $f
aclscope_dir $d $ZFS_ACL_STAFF2 x $FILERW
aclscope_eacces $ZFS_ACL_STAFF2 chmod 04644 $f
log_must user_run $ZFS_ACL_STAFF2 chmod 0644 $f

# A refused ACL answers EACCES
aclscope_eacces $ZFS_ACL_STAFF2 setfacl -a 0 user:$ZFS_ACL_STAFF2:r::allow $d

# Removing takes delete on the directory, not write and execute
log_must eval "echo two > $d/g"
aclscope_dir $d $ZFS_ACL_STAFF2 xwp $FILER
aclscope_eacces $ZFS_ACL_STAFF2 rm -f $d/g
aclscope_dir $d $ZFS_ACL_STAFF2 xwpD $FILER
log_must user_run $ZFS_ACL_STAFF2 rm -f $d/g

# A lock takes the write right
aclscope_dir $d $ZFS_ACL_STAFF2 x $FILER
log_mustnot user_run $ZFS_ACL_STAFF2 lockf -s -k -t 0 $f true
aclscope_dir $d $ZFS_ACL_STAFF2 x $FILERW
log_must user_run $ZFS_ACL_STAFF2 lockf -s -k -t 0 $f true

# A non-owner writes only with the owner's read or execute bit
log_must chmod 0244 $f
aclscope_eacces $ZFS_ACL_STAFF2 "echo x >> $f"
log_must chmod 0644 $f
log_must user_run $ZFS_ACL_STAFF2 "echo x >> $f"

# A link checks the rights before EXDEV
aclscope_dir $e $ZFS_ACL_STAFF2 x $FILER
aclscope_eacces $ZFS_ACL_STAFF2 ln $f $e/h
aclscope_dir $e $ZFS_ACL_STAFF2 xwp $FILER
user_run $ZFS_ACL_STAFF2 ln $f $e/h && log_fail "cross-directory link made"
grep -q "Cross-device" $TEST_BASE_DIR/err || \
    log_fail "cross-directory link did not fail with EXDEV"

# A chown keeps the mode
log_must chmod 0400 $f
log_must chown $ZFS_ACL_STAFF2 $f
log_must test "$(stat -f %Lp $f)" = "400"

# A file whose directory gives its files nothing still shows an ACL
aclscope_bare $e
log_must eval "echo three > $e/k"
log_must getfacl $e/k
log_must ls -l $e/k

log_pass "aclscope=directory: the AFS rules that differ from NFSv4"
