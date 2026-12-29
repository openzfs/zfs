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
#	A write bit of the mode computed from an NFSv4 ACL is set only when
#	both write_data and append_data are allowed (RFC 8881 6.3.2).
#
# STRATEGY:
#	1. Check the mode of a file with a trivial ACL.
#	2. Deny append_data to owner@ ahead of the trivial entries.
#	3. Allow write_data alone to everyone@.
#	4. Allow append_data alone to everyone@.
#	5. Allow both to everyone@.
#	6. Deny add_subdirectory (append_data) to owner@ on a directory.
#

verify_runnable "both"

function cleanup
{
	rm -rf $file $dir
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

log_assert "A write bit needs both write_data and append_data"
log_onexit cleanup

file=$TESTDIR/file
log_must touch $file

log_must chmod 644 $file
check_mode $file 644 "trivial ACL"

log_must setfacl -a 0 owner@:append_data::deny $file
check_mode $file 444 "append_data denied to owner@"

log_must chmod 444 $file
log_must setfacl -a 0 everyone@:write_data::allow $file
check_mode $file 444 "write_data alone allowed to everyone@"

log_must chmod 444 $file
log_must setfacl -a 0 everyone@:append_data::allow $file
check_mode $file 444 "append_data alone allowed to everyone@"

log_must chmod 444 $file
log_must setfacl -a 0 everyone@:write_data/append_data::allow $file
check_mode $file 666 "write_data and append_data allowed to everyone@"

dir=$TESTDIR/dir
log_must mkdir $dir
log_must chmod 755 $dir
# On a directory append_data is add_subdirectory.
log_must setfacl -a 0 owner@:append_data::deny $dir
check_mode $dir 555 "add_subdirectory denied to owner@ on a directory"

log_pass "A write bit needs both write_data and append_data"
