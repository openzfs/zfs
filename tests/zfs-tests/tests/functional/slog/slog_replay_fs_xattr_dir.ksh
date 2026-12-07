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

. $STF_SUITE/tests/functional/slog/slog.kshlib

#
# DESCRIPTION:
#	Verify that fsync(2) of a file logs the data of its xattrs with
#	xattr=dir, and that replay restores them.
#
# STRATEGY:
#	1. Create a pool with a slog and a file system with xattr=dir (and
#	   POSIX ACLs on Linux), and freeze the pool.
#	2. Create a file, give it a user xattr (and on Linux a POSIX ACL
#	   entry), then fsync(2) that file alone.  The xattrs are files of
#	   the hidden xattr directory, and fsync(2) of the owner must carry
#	   their data.
#	3. Read the log on disk with zdb: it must already hold the write of
#	   each xattr.
#	4. Copy the devices, as a crash would leave them, and replay the log
#	   from the copies.  An unmount or export would close the log and
#	   write out every pending record, with or without the fix.
#	5. The user xattr must hold its value and the ACL entry must be
#	   readable.  The file mode is not checked: it is not logged.
#
#	FreeBSD does not store ACLs as xattrs, so the ACL part runs on
#	Linux only.
#

verify_runnable "global"

log_assert "fsync logs the xattr=dir xattrs of a file, and replay keeps them."
log_onexit cleanup
log_must setup

typeset file=/$TESTPOOL/$TESTFS/file
typeset name=replay_test
typeset value=HelloWorld
typeset acl_uid=12345

log_must zpool create $TESTPOOL $VDEV log mirror $LDEV
if is_linux; then
	log_must zfs create -o xattr=dir -o acltype=posix -o compression=off \
	    $TESTPOOL/$TESTFS
else
	log_must zfs create -o xattr=dir -o compression=off $TESTPOOL/$TESTFS
fi

# Make sure the dataset has a ZIL header before freezing.
log_must dd if=/dev/zero of=/$TESTPOOL/$TESTFS/sync \
    conv=fdatasync,fsync bs=1 count=1
log_must zpool freeze $TESTPOOL

log_must dd if=/dev/urandom of=$file bs=4k count=1
log_must set_xattr $name $value $file
if is_linux; then
	log_must setfacl -m u:$acl_uid:r-- $file
fi

# fsync(2) this file only: no sync(1), syncfs(2) or unmount.
log_must dd if=/dev/zero of=$file bs=1 count=1 conv=notrunc,fsync

# Each xattr is written at offset 0 of its own file: the user xattr as
# its value, and on Linux the ACL as a POSIX ACL xattr of 4 + 5 * 8 = 44
# (0x2c) bytes (user::, user:$acl_uid, group::, mask:: and other::).
typeset lens
lens=$(printf %x ${#value})
if is_linux; then
	lens="$lens 2c"
fi
typeset zil
zil=$(zdb -ivv $TESTPOOL/$TESTFS 2>&1) || log_fail "zdb -ivv failed: $zil"
for len in $lens; do
	echo "$zil" | grep -q "offset 0, length $len\$" || \
	    log_fail "fsync left a $((16#$len)) byte xattr out of the log: $zil"
done

for dev in $VDEV $LDEV; do
	log_must cp $dev $VDIR2/
done
log_must zpool export $TESTPOOL
log_must zpool import -f -d $VDIR2 $TESTPOOL

log_must test -f $file
typeset actual
actual=$(get_xattr $name $file) || log_fail "reading xattr $name failed"
[[ "$actual" == "$value" ]] || \
    log_fail "xattr $name is '$actual' after replay, expected '$value'"

if is_linux; then
	typeset acl
	acl=$(getfacl -p $file) || log_fail "getfacl failed after replay"
	echo "$acl" | grep -q "^user:$acl_uid:r--\$" || \
	    log_fail "ACL entry for uid $acl_uid is lost after replay: $acl"
fi

log_pass "fsync logs the xattr=dir xattrs of a file, and replay keeps them."
