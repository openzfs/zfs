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
# Copyright (c) 2026 by Showta Ishizaki. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/acl/acl_common.kshlib

#
# DESCRIPTION:
#	The mode that chown recomputes from the ACL for the new owner is
#	the mode written to disk.
#
# STRATEGY:
#	1. Allow write_data and append_data to a named user ahead of a
#	   read-only trivial ACL, so the owner bits do not include write.
#	2. chown the file to that user, so the entry now names the owner
#	   and the recomputed mode includes the owner's write bit.
#	3. Remount and check that the mode read back from disk is the
#	   one stat returned before.
#	4. chown back to root, so the entry no longer names the owner,
#	   and check the mode the same way.
#

verify_runnable "both"

function cleanup
{
	rm -f $file
}

function check_mode # <file> <mode> <what>
{
	typeset mode=$(stat -f %Lp $1)

	if [[ $mode != $2 ]]; then
		getfacl $1
		log_fail "$3: mode is $mode, expected $2"
	fi
	log_note "$3: mode $mode"
}

log_assert "chown writes the mode it recomputes from the ACL"
log_onexit cleanup

newuid=2999
file=$TESTDIR/file
log_must touch $file
log_must chmod 444 $file
log_must setfacl -a 0 user:$newuid:write_data/append_data::allow $file
check_mode $file 444 "named user allowed to write, before chown"

log_must chown $newuid $file
check_mode $file 644 "after chown to that user"

log_must zfs unmount $TESTPOOL/$TESTFS
log_must zfs mount $TESTPOOL/$TESTFS
check_mode $file 644 "after remount"

log_must chown 0 $file
check_mode $file 444 "after chown back to root"

log_must zfs unmount $TESTPOOL/$TESTFS
log_must zfs mount $TESTPOOL/$TESTFS
check_mode $file 444 "after chown back to root and remount"

log_pass "chown writes the mode it recomputes from the ACL"
