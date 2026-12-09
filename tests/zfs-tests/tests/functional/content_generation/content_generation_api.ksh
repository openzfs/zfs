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
# Copyright (c) 2026, iXsystems, Inc.
#

. $STF_SUITE/tests/functional/content_generation/content_generation.kshlib

#
# DESCRIPTION:
#	openzfs.file.content_generation is a read-only, unlisted, 32-byte
#	value of regular files.  The VFS lets a process read it if it may read
#	the file, and ZFS handles no other openzfs.* name.
#
# STRATEGY:
#	1. Check size queries and short buffers, and read the value with
#	   getfattr(1).
#	2. Check that a directory and a FIFO have no value, that the .zfs
#	   control directories do not support it, and that a symlink is
#	   followed.
#	3. Check that the value cannot be set or removed and is not listed,
#	   that another openzfs.* name is not supported, and that user.* and
#	   trusted.* names that extend it are still stored.
#	4. Check that a user who may read the file gets the value, and one
#	   who may not gets EACCES, and that root in a new user namespace,
#	   without capabilities in the initial one, gets the value.
#	5. Check that xattr=off and readonly=on do not hide the value.
#

verify_runnable "global"

typeset fs=$TESTPOOL/$TESTFS
typeset file=$TESTDIR/api
typeset private=$TESTDIR/private
typeset user=cgenuser
typeset group=cgengroup
typeset madeuser=""
typeset madegroup=""

function cleanup
{
	log_must zfs inherit readonly $fs
	log_must zfs inherit xattr $fs
	[[ -n $madeuser ]] && del_user $user
	[[ -n $madegroup ]] && del_group $group
	rm -rf "${TESTDIR:?}"/*
}
log_onexit cleanup

function expect # expected command...
{
	typeset want=$1
	shift
	typeset got=$("$@")
	[[ $got == $want ]] || log_fail "$*: expected $want, got $got"
}

function user_expect # expected command file
{
	log_must user_run $user content_generation $2 $3
	typeset got=$(<$TEST_BASE_DIR/out)
	[[ $got == $1 ]] || log_fail "$user: $2 $3: expected $1, got $got"
}

log_assert "The content generation attribute behaves as documented"

log_must dd if=/dev/urandom of=$file bs=4k count=4 status=none
cgen_synced $file
typeset f0=$CGEN

# 1. Sizes, and a standard tool.
expect 32 content_generation size $file
expect 32 content_generation buf 32 $file
expect ERANGE content_generation buf 31 $file
typeset hex=$(getfattr --absolute-names -e hex -n $CGEN_XATTR $file | \
    sed -n 's/^.*=0x//p')
[[ $hex == $f0 ]] || log_fail "getfattr -n $CGEN_XATTR read '$hex', not $f0"

# 2. Other file types.
log_must mkdir $TESTDIR/dir
log_must mkfifo $TESTDIR/fifo
log_must ln -s $file $TESTDIR/symlink
log_must zpool sync $TESTPOOL
expect ENODATA cgen $TESTDIR/dir
expect ENODATA cgen $TESTDIR/fifo
expect $f0 cgen $TESTDIR/symlink
for f in $TESTDIR/.zfs $TESTDIR/.zfs/snapshot; do
	expect EOPNOTSUPP cgen $f
done

# 3. Read-only and unlisted.  The handler claims this one name, so other
# openzfs.* names stay unsupported and names in other namespaces that
# extend it are stored as usual.
expect EOPNOTSUPP content_generation set $file
expect EOPNOTSUPP content_generation remove $file
expect unlisted content_generation listed $file
typeset other=$(python3 -c 'import errno, os, sys
try:
    os.getxattr(sys.argv[1], "openzfs.file.other")
    print("readable")
except OSError as e:
    print("EOPNOTSUPP" if e.errno == errno.EOPNOTSUPP else
        errno.errorcode[e.errno])' $file)
[[ $other == EOPNOTSUPP ]] || log_fail "openzfs.file.other: $other"
for n in user.$CGEN_XATTR trusted.$CGEN_XATTR user.cgen_other; do
	log_must setfattr -n $n -v stored $file
	[[ $(getfattr --absolute-names --only-values -n $n $file) == stored ]] \
	    || log_fail "$n was not stored"
	log_must setfattr -x $n $file
done
cgen_synced $file
[[ $CGEN == $f0 ]] || log_fail "the generation changed"

# 4. Access follows read permission on the file.
# Cleanup removes only the user and group that this test creates.
# An aborted run can leave them behind.
id $user >/dev/null 2>&1 && log_must del_user $user
getent group $group >/dev/null 2>&1 && log_must del_group $group
madegroup=1
log_must add_group $group
madeuser=1
log_must add_user $group $user
log_must chmod 0755 $TESTDIR
log_must chmod 0644 $file
log_must cp $file $private
log_must chmod 0600 $private
cgen_synced $private
typeset p0=$CGEN
log_must user_run $user dd if=$file of=/dev/null status=none
# The read may update the access time; write it out.
log_must zpool sync $TESTPOOL
user_expect $f0 get $file
user_expect 32 size $file
user_expect EACCES get $private
user_expect EACCES size $private
if unshare -U -r true >/dev/null 2>&1; then
	expect $f0 unshare -U -r content_generation get $file
else
	log_note "unshare -U -r failed: the user namespace check is skipped"
fi
expect $f0 cgen $file
expect $p0 cgen $private

# 5. Dataset properties.
log_must zfs set xattr=off $fs
expect $f0 cgen $file
log_must zfs set readonly=on $fs
expect $f0 cgen $file
log_must zfs inherit readonly $fs
log_must zfs inherit xattr $fs

log_pass "The content generation attribute behaves as documented"
