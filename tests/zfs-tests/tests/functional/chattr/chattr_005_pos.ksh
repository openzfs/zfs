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

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
#	The file_getattr() and file_setattr() system calls (Linux 6.17) get
#	and set the flags and project ID of files and directories, and agree
#	with the FS_IOC_GETFLAGS/FS_IOC_SETFLAGS ioctls that chattr uses.
#
# STRATEGY:
#	1. On a file and a directory, set FS_XFLAG_NODUMP with file_setattr()
#	   and check it with file_getattr() and lsattr.
#	2. Clear it with chattr and check it with file_getattr().
#	3. Set FS_XFLAG_IMMUTABLE and check that the file can't be appended to.
#	4. Check that a flag ZFS doesn't store (FS_XFLAG_NOATIME) is refused.
#	5. Set FS_XFLAG_PROJINHERIT and a project ID on the directory and
#	   check them with zfs project.
#

verify_runnable "global"

typeset FILE=$TESTDIR/fileattr_file
typeset DIR=$TESTDIR/fileattr_dir
typeset XF_IMMUTABLE=0x8
typeset XF_NOATIME=0x40
typeset XF_NODUMP=0x80
typeset XF_PROJINHERIT=0x200
typeset PRJID=1234

function cleanup
{
	[[ -e $FILE ]] && log_must chattr -i $FILE
	log_must rm -rf $FILE $DIR
}

log_onexit cleanup

log_assert "file_getattr() and file_setattr() work on ZFS files"

log_must touch $FILE
log_must mkdir $DIR

file_attr get $FILE > /dev/null 2>&1
[[ $? -eq 2 ]] && log_unsupported "no file_getattr() system call"

for obj in $FILE $DIR; do
	log_must test "$(file_attr get $obj)" = "0x0 0"
	log_must file_attr set $obj $XF_NODUMP
	log_must test "$(file_attr get $obj)" = "$XF_NODUMP 0"
	log_must eval "lsattr -d $obj | awk '{print \$1}' | grep -q d"
	log_must chattr -d $obj
	log_must test "$(file_attr get $obj)" = "0x0 0"
done

log_must file_attr set $FILE $XF_IMMUTABLE
log_must test "$(file_attr get $FILE)" = "$XF_IMMUTABLE 0"
log_mustnot eval "echo data >> $FILE"
log_must file_attr set $FILE 0x0

log_mustnot file_attr set $FILE $XF_NOATIME
# glibc says "Operation not supported", musl "Not supported"
log_must eval "file_attr set $FILE $XF_NOATIME 2>&1 |" \
    "grep -qi 'not supported'"
log_must test "$(file_attr get $FILE)" = "0x0 0"

log_must file_attr set $DIR $XF_PROJINHERIT $PRJID
log_must test "$(file_attr get $DIR)" = "$XF_PROJINHERIT $PRJID"
log_must eval "zfs project -d $DIR | grep -q '$PRJID P '"

log_pass "file_getattr() and file_setattr() work on ZFS files"
