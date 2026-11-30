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
#	A file's content fingerprint changes with its content and not with its
#	metadata.  It is EAGAIN until a change is written out, and reading it
#	neither waits for nor forces a sync.
#
# STRATEGY:
#	1. Create a file with at least three levels of blocks (recordsize=512).
#	2. Make each metadata-only change in turn, including extended
#	   attributes in the bonus buffer, in a spill block and in an xattr
#	   directory: after a sync the fingerprint is unchanged.
#	3. With txgs held open, change the mode, then the access time by
#	   reading the file: EAGAIN until a sync, then the same value.
#	4. With txgs held open, change the content in each way in turn: EAGAIN,
#	   also for repeated reads and a size query, until a sync, and then a
#	   new value.  Check that the Direct I/O write took the Direct I/O
#	   path.
#

verify_runnable "global"

typeset fs=$TESTPOOL/$TESTFS
typeset file=$TESTDIR/content
typeset other=$TESTDIR/other

function cleanup
{
	cfp_release_txgs
	log_must zfs set atime=off $fs
	log_must zfs inherit relatime $fs
	log_must zfs inherit recordsize $fs
	log_must zfs inherit xattr $fs
	log_must zfs inherit acltype $fs
	rm -rf "${TESTDIR:?}"/*
}
log_onexit cleanup

log_assert "Content changes, and only they, change the content fingerprint"

# 1. A deep block tree.
log_must zfs set recordsize=512 $fs
log_must zfs set xattr=sa $fs
log_must zfs set acltype=posix $fs
log_must dd if=/dev/urandom of=$file bs=1M count=2 status=none
log_must dd if=/dev/urandom of=$other bs=1M count=2 status=none
log_must zpool sync $TESTPOOL
typeset -i levels=$(zdb -dddd $fs $(stat -c %i $file) | \
    awk '$1 == "Object" { getline; print $2; exit }')
((levels >= 3)) || log_fail "expected a deep block tree, got $levels levels"
cfp_synced $file
typeset f0=$CFP
cfp_expect $f0 $file

# 2. Metadata-only changes.
typeset big=$(printf '%01000d' 0)
set -A changes \
    "chmod 600 $file" \
    "chown 1:1 $file" \
    "touch -m -d 2001-01-01 $file" \
    "touch -a -d 2002-02-02 $file" \
    "zfs project -p 42 $file" \
    "setfacl -m u:1:r $file" \
    "setfattr -n user.small -v 1 $file" \
    "setfattr -n user.spill -v $big $file" \
    "setfattr -x user.spill $file" \
    "zfs set xattr=dir $fs" \
    "setfattr -n user.dir -v 1 $file" \
    "setfattr -x user.dir $file" \
    "ln $file $file.link" \
    "rm $file.link" \
    "mv $file $file.moved" \
    "mv $file.moved $file" \
    "cat $file"
for change in "${changes[@]}"; do
	log_must eval "$change >/dev/null"
	typeset path=$file
	[[ -e $path ]] || path=$file.moved
	cfp_synced $path
	[[ $CFP == $f0 ]] || log_fail "'$change' changed the fingerprint"
done

# 3. A metadata change makes the value EAGAIN until it is written out.
cfp_hold_txgs $TESTPOOL
log_must chmod 640 $file
cfp_expect EAGAIN $file
cfp_release_txgs
cfp_synced $file
[[ $CFP == $f0 ]] || log_fail "chmod changed the fingerprint"
log_must zfs set atime=on $fs
log_must zfs set relatime=off $fs
cfp_hold_txgs $TESTPOOL
log_must eval "cat $file >/dev/null"
cfp_expect EAGAIN $file
cfp_release_txgs
cfp_synced $file
[[ $CFP == $f0 ]] || log_fail "an access time update changed the fingerprint"
log_must zfs set atime=off $fs

# 4. Content changes.  With txgs held, a read that forced or waited for a
# sync would return a value or hang.
typeset pg=$(getconf PAGESIZE)
# stride_dd, not dd: dd's buffer need not be page-aligned, and ZFS then
# writes through the ARC instead of taking the Direct I/O path.
set -A changes \
    "cfp_flip $file 1500000" \
    "dd if=/dev/urandom of=$file bs=1 count=1 oflag=append conv=notrunc" \
    "truncate -s -1 $file" \
    "truncate -s +4096 $file" \
    "cfp_punch $file 65536 65536" \
    "clonefile -r $other $file 0 1048576 131072" \
    "clonefile -f $other $file 262144 4096 1000" \
    "stride_dd -i /dev/urandom -o $file -b $pg -c 1 -k 8 -D"
typeset s0=$(xxh128digest $file)
typeset -i first=1
for change in "${changes[@]}"; do
	typeset dio=$(kstat_pool $TESTPOOL iostats.direct_write_count)
	cfp_hold_txgs $TESTPOOL
	log_must eval "$change >/dev/null 2>&1"
	cfp_expect EAGAIN $file
	if ((first)); then
		for i in {1..100}; do
			cfp_expect EAGAIN $file
		done
		[[ $(content_fingerprint size $file) == EAGAIN ]] || \
		    log_fail "a size query of a changed file did not fail"
		first=0
	fi
	cfp_release_txgs
	if [[ $change == stride_dd* ]]; then
		(($(kstat_pool $TESTPOOL iostats.direct_write_count) > dio)) \
		    || log_fail "'$change' did not take the Direct I/O path"
	fi
	cfp_synced $file
	typeset s=$(xxh128digest $file)
	[[ $s != $s0 ]] || log_fail "'$change' did not change the content"
	[[ $CFP != $f0 ]] || log_fail "'$change' kept the fingerprint $CFP"
	f0=$CFP
	s0=$s
done

log_pass "Content changes, and only they, change the content fingerprint"
