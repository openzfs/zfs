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

. $STF_SUITE/tests/functional/content_fingerprint/content_fingerprint.kshlib

#
# DESCRIPTION:
#	trusted.zfs.content_fingerprint is a read-only, unlisted, 32-byte value
#	of regular files, and the module advertises it.  Like every trusted.*
#	attribute it is reserved to callers with CAP_SYS_ADMIN in the initial
#	user namespace, also when read through overlayfs.
#
# STRATEGY:
#	1. Check the kernel feature, size queries and short buffers, and read
#	   the value with getfattr(1).
#	2. Check that a directory, a FIFO and the .zfs control directory have
#	   no value and that a symlink is followed.
#	3. Check that the value cannot be set or removed and is not listed,
#	   and that other trusted.* names, even ones that extend it, are still
#	   stored.
#	4. Check that a user who may read the file, root without
#	   CAP_SYS_ADMIN and, where possible, root in a new user namespace get
#	   ENODATA from a read or a size query and EPERM from a change.
#	5. Check that xattr=off and readonly=on do not hide the value.
#	6. If overlayfs is available, mount an overlay over dataset
#	   directories: root reads the lower file's value through it, and a
#	   user gets ENODATA.
#

verify_runnable "global"

typeset fs=$TESTPOOL/$TESTFS
typeset file=$TESTDIR/api
typeset user=cfpuser
typeset group=cfpgroup
typeset madeuser=""
typeset madegroup=""
typeset ovl=$TEST_BASE_DIR/cfp_api_ovl
typeset ovlmounted=""

function cleanup
{
	[[ -n $ovlmounted ]] && umount $ovl
	[[ -d $ovl ]] && rmdir $ovl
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
	log_must user_run $user content_fingerprint $2 $3
	typeset got=$(<$TEST_BASE_DIR/out)
	[[ $got == $1 ]] || log_fail "$user: $2 $3: expected $1, got $got"
}

log_assert "The content fingerprint attribute behaves as documented"

log_must dd if=/dev/urandom of=$file bs=4k count=4 status=none
cfp_synced $file
typeset f0=$CFP

# 1. The kernel feature, sizes, and a standard tool.
typeset feat=features.kernel/org.openzfs:content_fingerprint
[[ -d /sys/module/zfs/$feat || -d /sys/fs/zfs/$feat ]] || \
    log_fail "the module does not advertise $feat"
expect 32 content_fingerprint size $file
expect 32 content_fingerprint buf 32 $file
expect ERANGE content_fingerprint buf 31 $file
typeset hex=$(getfattr --absolute-names -e hex -n $CFP_XATTR $file | \
    sed -n 's/^.*=0x//p')
[[ $hex == $f0 ]] || log_fail "getfattr -n $CFP_XATTR read '$hex', not $f0"

# 2. Other file types.
log_must mkdir $TESTDIR/dir
log_must mkfifo $TESTDIR/fifo
log_must ln -s $file $TESTDIR/symlink
log_must zpool sync $TESTPOOL
expect ENODATA cfp $TESTDIR/dir
expect ENODATA cfp $TESTDIR/fifo
expect $f0 cfp $TESTDIR/symlink
for f in $TESTDIR/.zfs $TESTDIR/.zfs/snapshot; do
	cfp_valid $(cfp $f) && log_fail "$f has a fingerprint"
done

# 3. Read-only and unlisted.  The handler of this one name precedes the
# trusted.* prefix handler, which must still store every other name.
expect EOPNOTSUPP content_fingerprint set $file
expect EOPNOTSUPP content_fingerprint remove $file
expect unlisted content_fingerprint listed $file
for n in trusted.cfp_other ${CFP_XATTR}2 ${CFP_XATTR}.x; do
	log_must setfattr -n $n -v stored $file
	[[ $(getfattr --absolute-names --only-values -n $n $file) == stored ]] \
	    || log_fail "$n was not stored"
	log_must setfattr -x $n $file
done
cfp_synced $file
[[ $CFP == $f0 ]] || log_fail "the fingerprint changed"

# 4. Access.  The user may read the file but not the value.
# Cleanup removes only the user and group that this test creates.
id $user >/dev/null 2>&1 && log_fail "user $user already exists"
getent group $group >/dev/null 2>&1 && log_fail "group $group already exists"
madegroup=1
log_must add_group $group
madeuser=1
log_must add_user $group $user
log_must chmod 0755 $TESTDIR
log_must chmod 0644 $file
log_must zpool sync $TESTPOOL
log_must user_run $user dd if=$file of=/dev/null status=none
user_expect ENODATA get $file
user_expect ENODATA size $file
user_expect EPERM set $file
user_expect EPERM remove $file
typeset nocap="setpriv --inh-caps=-sys_admin --bounding-set=-sys_admin"
expect ENODATA $nocap content_fingerprint get $file
expect ENODATA $nocap content_fingerprint size $file
expect EPERM $nocap content_fingerprint set $file
expect EPERM $nocap content_fingerprint remove $file
if unshare -U -r true >/dev/null 2>&1; then
	expect ENODATA unshare -U -r content_fingerprint get $file
	expect EPERM unshare -U -r content_fingerprint set $file
else
	log_note "unshare -U -r failed: the user namespace check is skipped"
fi
expect $f0 cfp $file

# 5. Dataset properties.
log_must zfs set xattr=off $fs
expect $f0 cfp $file
log_must zfs set readonly=on $fs
expect $f0 cfp $file
log_must zfs inherit readonly $fs
log_must zfs inherit xattr $fs

# 6. An overlay mounted by root.  Two lower layers make an overlay without
# an upper one, which a dataset need not support.
if modprobe overlay >/dev/null 2>&1 && grep -qw overlay /proc/filesystems
then
	typeset lower=$TESTDIR/ovl_lower
	typeset lower2=$TESTDIR/ovl_lower2
	log_must mkdir -m 0755 $lower $lower2 $ovl
	log_must dd if=/dev/urandom of=$lower/file bs=4k count=4 status=none
	log_must chmod 0644 $lower/file
	cfp_synced $lower/file
	typeset o0=$CFP
	log_must mount -t overlay overlay -o lowerdir=$lower2:$lower $ovl
	ovlmounted=1
	expect $o0 cfp $ovl/file
	log_must user_run $user dd if=$ovl/file of=/dev/null status=none
	user_expect ENODATA get $ovl/file
	log_must umount $ovl
	ovlmounted=""
else
	log_note "overlayfs is not available: step 6 is skipped"
fi

log_pass "The content fingerprint attribute behaves as documented"
