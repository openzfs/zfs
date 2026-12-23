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
#	Under aclscope=directory the ACL shown agrees with what decides:
#	a directory does not show its owner@ and group@ entries, CREATOR
#	OWNER among them, and a file shows what the owner bits of its
#	mode take away from everyone as a deny entry for everyone@ ahead
#	of the rest.
#
# STRATEGY:
#	1. Give a directory inheritable owner@ and group@ entries and
#	   verify getfacl on it shows neither, and still shows staff1's.
#	2. For modes 0755, 0644, 0444 and 0000 on a file, verify the deny
#	   entry for everyone@ heads its ACL with the rights the mode
#	   takes away, or is absent when it takes none.
#	3. Verify staff1 is refused what the deny entry names.
#

verify_runnable "both"

function cleanup
{
	aclscope_cleanup
}

#
# The first entry of the ACL of $1, if it is a deny entry for everyone@,
# as aclscope_getacl prints it, with the rights only.
#
function first_deny
{
	typeset line

	line=$(aclscope_getacl $1 | grep -v '^#' | grep -v '^$' | head -1)
	line=$(echo $line)
	[[ $line == everyone@:*:deny ]] && echo $line | cut -d: -f2
}

log_assert "aclscope=directory: the ACL shown agrees with what decides"
log_onexit cleanup

aclscope_on
d=$TESTDIR/d
f=$d/f
log_must mkdir $d
aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILERW
aclscope_add $d owner@ rwxp fdi allow
aclscope_add $d group@ r fd allow

acl=$(aclscope_getacl $d)
log_note "$acl"
echo "$acl" | grep -qiE "owner@|group@" && \
    log_fail "owner@ or group@ shown in the directory's ACL"
echo "$acl" | grep -q "$(aclscope_who $ZFS_ACL_STAFF1)" || \
    log_fail "staff1's entry is missing from the directory's ACL"

log_must user_run $ZFS_ACL_STAFF1 "echo hello > $f"

set -A want "" "--x-----------" "-wxp----------" "rwxp----------"
set -A modes 0755 0644 0444 0000
typeset -i i=0
while ((i < ${#modes[@]})); do
	log_must chmod ${modes[i]} $f
	log_note "$(aclscope_getacl $f)"
	got=$(first_deny $f)
	[[ $got == "${want[i]}" ]] || \
	    log_fail "mode ${modes[i]}: deny entry '$got', not '${want[i]}'"
	((i += 1))
done

# Mode 0000: the deny entry names read and write, and they are refused.
log_mustnot user_run $ZFS_ACL_STAFF1 cat $f
log_mustnot user_run $ZFS_ACL_STAFF1 "echo again >> $f"
log_must chmod 0644 $f
log_must user_run $ZFS_ACL_STAFF1 cat $f

log_pass "aclscope=directory: the ACL shown agrees with what decides"
