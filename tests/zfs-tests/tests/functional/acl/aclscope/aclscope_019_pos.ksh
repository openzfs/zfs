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
#	Under aclscope=directory, changing file flags and taking locks go
#	on safely while rollbacks suspend the file system.
#
# STRATEGY:
#	1. As staff1, set and clear the nodump flag and take a lock on a
#	   file in a loop.
#	2. Meanwhile roll the file system back to a snapshot over and over.
#	3. Verify the system is still up and the file is there.
#

verify_runnable "global"

function cleanup
{
	[[ -n $pid ]] && wait $pid
	datasetexists $TESTPOOL/$TESTFS@aclscope019 && \
	    destroy_snapshot $TESTPOOL/$TESTFS@aclscope019
	aclscope_cleanup
}

log_assert "aclscope=directory: flags and locks across rollbacks"
log_onexit cleanup

aclscope_on
d=$TESTDIR/d
f=$d/f
log_must mkdir $d
aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILERW
log_must user_run $ZFS_ACL_STAFF1 "echo hello > $f"
log_must zfs snapshot $TESTPOOL/$TESTFS@aclscope019
log_must zfs rollback $TESTPOOL/$TESTFS@aclscope019
log_must ls -l $f

# Bounded, so that nothing is left to kill: killing user_run leaves the
# shell under sudo running.  lockf(1) is told to keep the file (-k) and not
# to make one (-n); by default it removes the file when done.
user_run $ZFS_ACL_STAFF1 "i=0; while [ \$i -lt 3000 ]; do i=\$((i + 1));
    chflags nodump $f; chflags dump $f; lockf -kns -t 0 $f true; done" &
pid=$!

typeset -i i=0
while ((i < 50)); do
	log_must zfs rollback $TESTPOOL/$TESTFS@aclscope019
	((i += 1))
done
wait $pid
pid=

log_must ls -l $f
log_pass "aclscope=directory: flags and locks across rollbacks"
