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
#	A receive into a mounted file system changes the content generation
#	of the files whose content it changes, also by their size alone, and
#	keeps the values of the others.  A forced receive that discards a
#	local change brings back the file's earlier content and value.
#
# STRATEGY:
#	1. Create a source with a file to change, a file to extend and a file
#	   to leave alone, snapshot it and receive it into a target.
#	2. Change the first file's data and extend the second, snapshot and
#	   receive the increment into the mounted target: the first two values
#	   change and the third does not.
#	3. Change the third file in the target, then force a receive of the
#	   next increment: the file has its earlier content and value again.
#

verify_runnable "global"

typeset src=$TESTPOOL/cgen_src dst=$TESTPOOL/cgen_dst

function cleanup
{
	datasetexists $dst && destroy_dataset $dst -r
	datasetexists $src && destroy_dataset $src -r
}
log_onexit cleanup

log_assert "A receive changes the values of the files it changes"

log_must zfs create -o atime=off $src
typeset sdir=$(get_prop mountpoint $src)
for f in data size same; do
	log_must dd if=/dev/urandom of=$sdir/$f bs=64k count=3 status=none
done
log_must zfs snapshot $src@a
log_must eval "zfs send $src@a | zfs receive -o atime=off $dst"
typeset ddir=$(get_prop mountpoint $dst)
typeset -A v d
for f in data size same; do
	cgen_synced $ddir/$f
	v[$f]=$CGEN
	d[$f]=$(xxh128digest $ddir/$f)
done

# 2. An increment received into the mounted target.
log_must dd if=/dev/urandom of=$sdir/data bs=4k count=1 seek=9 conv=notrunc \
    status=none
log_must truncate -s +4096 $sdir/size
log_must zfs snapshot $src@b
log_must eval "zfs send -i @a $src@b | zfs receive $dst"
cgen_synced $ddir/data
[[ $CGEN != ${v[data]} ]] || log_fail "a received data change kept the value"
cgen_synced $ddir/size
[[ $CGEN != ${v[size]} ]] || log_fail "a received size change kept the value"
cgen_synced $ddir/same
[[ $CGEN == ${v[same]} ]] || log_fail "a receive changed an untouched file"

# 3. A forced receive discards a local change.
log_must dd if=/dev/urandom of=$ddir/same bs=4k count=1 conv=notrunc \
    status=none
cgen_synced $ddir/same
[[ $CGEN != ${v[same]} ]] || log_fail "a local change kept the value"
log_must zfs snapshot $src@c
log_must eval "zfs send -i @b $src@c | zfs receive -F $dst"
cgen_synced $ddir/same
[[ $(xxh128digest $ddir/same) == ${d[same]} ]] || \
    log_fail "the forced receive did not discard the local change"
[[ $CGEN == ${v[same]} ]] || \
    log_fail "the forced receive did not bring back the earlier value"

log_pass "A receive changes the values of the files it changes"
