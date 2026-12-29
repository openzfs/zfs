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
#	chmod(2) sets the mode it was asked for on a file whose NFSv4 ACL has
#	entries that name its owner or its owning group.
#
# STRATEGY:
#	1. With aclmode=groupmask and passthrough, chmod files that have such
#	   entries to a range of modes, and check that the mode reads back.
#	2. Check that the entries keep the permissions a mode does not have.
#	3. Check that chmod 700 leaves an entry that denies the group.
#	4. chmod a directory whose entries are inheritable, and check that a
#	   file created in it inherits what it did before.
#

verify_runnable "both"

fs=$TESTPOOL/$TESTFS
top=$TESTDIR/owner

function cleanup
{
	rm -rf $top
	log_must zfs inherit aclinherit $fs
	log_must zfs set aclmode=discard $fs
}

function acl # <object>
{
	getfacl -qn $1 | tr -d ' '
}

function check_mode # <object> <mode> <what>
{
	typeset mode=$(stat -f %Lp $1)

	if [[ $mode != $2 ]]; then
		getfacl $1
		log_fail "$3: mode is $mode, expected $2"
	fi
}

log_assert "chmod sets the mode with entries for the owner and its group"
log_onexit cleanup

uid=$(id -u $ZFS_ACL_STAFF1)
gid=$(id -g $ZFS_ACL_STAFF1)
log_must zfs set aclinherit=passthrough $fs
log_must mkdir $top

for aclmode in groupmask passthrough; do
	log_must zfs set aclmode=$aclmode $fs
	for who in user:$uid group:$gid; do
		for type in allow deny; do
			file=$top/file
			log_must touch $file
			log_must chown $uid:$gid $file
			for mode in 640 604 460 47 0 777; do
				log_must setfacl -b $file
				log_must setfacl -a 0 $who:rwxpd:$type $file
				log_must chmod $mode $file
				check_mode $file $mode \
				    "$aclmode, $who $type, chmod $mode"
			done
			# groupmask limits what is allowed to the group bits.
			if [[ $aclmode == passthrough || $type == deny ]]; then
				acl $file | grep -q "^$who:.....d.*:$type" ||
				    log_fail "$aclmode: $who:d:$type is gone"
			fi
			log_must rm $file
		done
	done
done

# What a mode does not go against stays, so that chmod does not let in a member
# of the group whom the entry keeps out.
file=$top/file
for aclmode in groupmask passthrough; do
	log_must zfs set aclmode=$aclmode $fs
	log_must touch $file
	log_must chown $uid:$gid $file
	log_must setfacl -a 0 \
	    group:$gid:rwxp:deny,user:$((uid + 1)):rwxp:allow $file
	log_must chmod 700 $file
	check_mode $file 700 "$aclmode, group $gid deny"
	acl $file | head -1 | grep -q "^group:$gid:rwxp-.*:deny" ||
	    log_fail "$aclmode: chmod 700 changes an entry that agrees with it"
	log_must rm $file
done

log_must zfs set aclmode=passthrough $fs
dir=$top/dir
log_must mkdir $dir
log_must chown $uid:$gid $dir
log_must setfacl -a 0 user:$uid:rwxp:fd:allow,group:$gid:rwxpD:fd:allow $dir
log_must touch $dir/before
for i in 1 2; do
	log_must chmod 750 $dir
	check_mode $dir 750 "directory"
	[[ $(acl $dir | grep -c "^group:$gid:") -eq 2 ]] ||
	    log_fail "directory: not two entries for the group"
done
log_must touch $dir/after
[[ "$(acl $dir/before)" == "$(acl $dir/after)" ]] ||
    log_fail "directory: chmod changes what is inherited"

log_pass "chmod sets the mode with entries for the owner and its group"
