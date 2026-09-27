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
#	OverlayFS copy-ups in a user namespace are published through the
#	intent log.  An overlay mounted in a user namespace, as rootless
#	container engines mount theirs, gives every copied-up file an empty
#	overlay origin xattr and publishes it with linkat(2) from an
#	O_TMPFILE.  A publication that is not logged waits for a TXG.
#
# STRATEGY:
#	1. Create a file system with xattr=sa and a lower directory of files.
#	2. In a new user and mount namespace, mount an overlay over it with
#	   the upper and work directories on the same file system, and change
#	   the mode of every file, which copies each one up.
#	3. Require every file in the upper directory, with the new mode and
#	   its contents.
#	4. Require that far fewer TXGs went by than files were copied up.
#	5. fsync one of the files, which commits the publications, and
#	   require that the ziltmpfile feature became active.
#

verify_runnable "global"

typeset fs=$TESTPOOL/$TESTFS/ovl
typeset dir=$TESTDIR/ovl
typeset -i nfiles=64

function cleanup
{
	datasetexists $fs && destroy_dataset $fs -f
}

function last_txg
{
	tail -1 /proc/spl/kstat/zfs/$TESTPOOL/txgs | awk '{print $1}'
}

log_assert "OverlayFS copy-ups in a user namespace are logged, not TXG waits"
log_onexit cleanup

if ! unshare -Urm true 2>/dev/null; then
	log_unsupported "Cannot create a user namespace"
fi

log_must zfs create -o xattr=sa $fs
log_must mkdir $dir/lower $dir/upper $dir/work $dir/merged
typeset -i i
for ((i = 0; i < nfiles; i++)); do
	log_must eval "echo file-$i > $dir/lower/f$i"
done
log_must chmod 644 $dir/lower/*

typeset opts="lowerdir=$dir/lower,upperdir=$dir/upper,workdir=$dir/work"
if ! unshare -Urm mount -t overlay overlay -o $opts,userxattr \
    $dir/merged 2>/dev/null; then
	log_unsupported "Cannot mount an overlay in a user namespace"
fi

sync_pool $TESTPOOL
typeset -i before=$(last_txg)
log_must unshare -Urm sh -c "mount -t overlay overlay -o $opts,userxattr \
    $dir/merged && chmod 600 $dir/merged/f*"
typeset -i after=$(last_txg)

for ((i = 0; i < nfiles; i++)); do
	[[ -f $dir/upper/f$i ]] || log_fail "f$i was not copied up"
	[[ $(stat -c %a $dir/upper/f$i) == 600 ]] || \
	    log_fail "f$i has mode $(stat -c %a $dir/upper/f$i)"
	[[ $(<$dir/upper/f$i) == file-$i ]] || log_fail "f$i has other contents"
done

log_note "TXGs during $nfiles copy-ups: $((after - before))"
((after - before < nfiles / 4)) || \
    log_fail "$((after - before)) TXGs for $nfiles copy-ups: not logged"

typeset origin=$(get_xattr overlay.origin $dir/upper/f0 2>/dev/null | wc -c)
log_note "user.overlay.origin of a copied-up file: $origin bytes"

log_must sync -d $dir/upper/f0
[[ $(get_pool_prop feature@ziltmpfile $TESTPOOL) == "active" ]] || \
    log_fail "ziltmpfile is not active: no publication was logged"

log_pass "OverlayFS copy-ups in a user namespace are logged, not TXG waits"
