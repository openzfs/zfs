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
#	An ACL in which owner@, group@ or everyone@ names only one of
#	write_data and append_data is not trivial, since the mode sets
#	both together (RFC 8881 6.3.2) and cannot describe it.
#
# STRATEGY:
#	1. Check that a file with a mode-derived ACL is trivial.
#	2. Allow write_data alone to owner@, deny append_data alone to
#	   group@, allow write_data alone to everyone@, and check that
#	   each ACL is not trivial.
#	3. Allow both to everyone@ and check that the ACL stays trivial.
#	4. Deny add_subdirectory alone to owner@ on a directory.
#	5. With aclmode=restricted, check that chmod is refused on a
#	   file whose owner@ allows write_data alone.
#

verify_runnable "both"

function cleanup
{
	rm -rf $file $dir
	log_must zfs set aclmode=discard $TESTPOOL/$TESTFS
}

function check_trivial # <object> <yes|no> <what>
{
	typeset obj pflags trivial

	sync_pool $TESTPOOL
	obj=$(stat -f %i $1)
	pflags=$(zdb -dddd $TESTPOOL/$TESTFS $obj | \
	    awk '$1 == "pflags" {print $2}')
	[[ -n $pflags ]] || log_fail "$3: no pflags for object $obj"
	# ZFS_ACL_TRIVIAL
	if (( 0x$pflags & 0x4 )); then
		trivial=yes
	else
		trivial=no
	fi
	if [[ $trivial != $2 ]]; then
		getfacl $1
		log_fail "$3: trivial is $trivial (pflags $pflags), expected $2"
	fi
	log_note "$3: trivial $trivial"
}

log_assert "An ACL that splits write_data and append_data is not trivial"
log_onexit cleanup

file=$TESTDIR/file
dir=$TESTDIR/dir
log_must touch $file

log_must chmod 644 $file
check_trivial $file yes "mode 644"

log_must chmod 444 $file
log_must setfacl -a 0 owner@:write_data::allow $file
check_trivial $file no "write_data alone allowed to owner@"

log_must chmod 664 $file
log_must setfacl -a 0 group@:append_data::deny $file
check_trivial $file no "append_data alone denied to group@"

log_must chmod 444 $file
log_must setfacl -a 0 everyone@:write_data::allow $file
check_trivial $file no "write_data alone allowed to everyone@"

log_must chmod 444 $file
log_must setfacl -a 0 everyone@:write_data/append_data::allow $file
check_trivial $file yes "write_data and append_data allowed to everyone@"

log_must mkdir $dir
log_must chmod 755 $dir
# On a directory append_data is add_subdirectory.
log_must setfacl -a 0 owner@:append_data::deny $dir
check_trivial $dir no "add_subdirectory denied to owner@ on a directory"

log_must chmod 444 $file
log_must setfacl -a 0 owner@:write_data::allow $file
log_must zfs set aclmode=restricted $TESTPOOL/$TESTFS
log_mustnot chmod 644 $file
log_must zfs set aclmode=discard $TESTPOOL/$TESTFS

log_pass "An ACL that splits write_data and append_data is not trivial"
