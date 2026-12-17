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
. $STF_SUITE/tests/functional/rsend/rsend.kshlib
. $STF_SUITE/tests/functional/block_cloning/block_cloning.kshlib

#
# DESCRIPTION:
# An incremental that reallocates objects at a new dnode size makes
# the receiver defer their writes.  A clone of one of those blocks
# must wait for the write, or it clones a hole.
#
# STRATEGY:
# 1. Write files with 1k dnodes, snapshot, send and receive.
# 2. Recreate the files with legacy dnodes, reusing the object
#    numbers, and clone each of them into two new files.
# 3. Send -k -i.  At least one clone must reference an object that
#    takes over the slots of an old 1k dnode, and at least one such
#    clone must land outside those slots, so the receiver parks it
#    for its reference alone.  If none does, copy the file of the
#    lowest such reference until a copy lands outside the old slots
#    above it, and send again.
# 4. Receive with a defer batch large enough to hold every deferred
#    record until the end of the stream.
# 5. Every received file matches its source; zdb -b is clean.
#

verify_runnable "both"

function cleanup
{
	log_must restore_tunable RECV_DEFER_BATCH_SIZE
	destroy_dataset $POOL/crl -rR
	destroy_dataset $POOL2/crl -rR
	rm -f $BACKDIR/crl-full $BACKDIR/crl-incr
}

function crl_count
{
	zstream dump -v $BACKDIR/crl-incr | awk -v old="$old" '
	    BEGIN {
		split(old, o)
		for (i in o) { s[o[i]]; s[o[i] + 1] }
	    }
	    $1 == "CLONE" && $13 == $16 && ($19 in s) {
		n++
		if (!ref || $19 < ref)
			ref = $19
		if (!($4 in s))
			r++
	    }
	    END { print n + 0, r + 0, ref + 0 }'
}

log_assert "a clone of a deferred write receives its data"
log_onexit cleanup

log_must save_tunable RECV_DEFER_BATCH_SIZE
log_must set_tunable32 RECV_DEFER_BATCH_SIZE $((1024 * 1024 * 1024))

typeset src=$POOL/crl
typeset dst=$POOL2/crl

log_must zfs create -o recordsize=128k -o dnodesize=1k $src
typeset mnt=$(get_prop mountpoint $src)
log_must mk_files 100 262144 0 $src
log_must zfs snapshot $src@a
log_must eval "zfs send $src@a > $BACKDIR/crl-full"
log_must eval "zfs recv $dst < $BACKDIR/crl-full"
typeset old=$(ls -i $mnt | awk '{printf "%s ", $1}')

log_must rm $mnt/*
log_must zfs unmount $src
log_must zfs set dnodesize=legacy $src
log_must zfs mount $src
log_must mk_files 100 262144 0 $src
log_must sync_pool $POOL
for f in $(ls $mnt); do
	log_must clonefile -f $mnt/$f $mnt/$f.c
	log_must clonefile -f $mnt/$f $mnt/$f.d
done
log_must sync_pool $POOL
log_must zfs snapshot $src@b

typeset -i i=0 n r ref obj
log_must eval "zfs send -k -i $src@a $src@b > $BACKDIR/crl-incr"
read n r ref <<< "$(crl_count)"
if ((n > 0 && r == 0)); then
	typeset f=$(ls -i $mnt | awk -v o=$ref '$1 == o { print $2 }')
	for ((i = 1; i <= 1024; i++)); do
		log_must clonefile -f $mnt/$f $mnt/$f.$i
		obj=$(ls -i $mnt/$f.$i | awk '{ print $1 }')
		[[ " $old " == *" $obj "* ||
		    " $old " == *" $((obj - 1)) "* ]] && continue
		((obj > ref)) && break
		log_must rm $mnt/$f.$i
	done
	log_must zfs destroy $src@b
	log_must sync_pool $POOL
	log_must zfs snapshot $src@b
	log_must eval "zfs send -k -i $src@a $src@b >" \
	    "$BACKDIR/crl-incr"
	read n r ref <<< "$(crl_count)"
fi
log_note "clones of deferred objects: $n, from outside them: $r," \
    "extra copies: $i"
if ((r == 0)); then
	log_note "old 1k dnodes: $old"
	ls -i $mnt | sort -n
fi
log_must [ "$n" -gt 0 ]
log_must [ "$r" -gt 0 ]
log_must eval "zfs recv $dst < $BACKDIR/crl-incr"

typeset dmnt=$(get_prop mountpoint $dst)
for f in $(ls $mnt); do
	log_must have_same_content $mnt/$f $dmnt/$f
done
log_must zdb -b $POOL2

log_pass "a clone of a deferred write receives its data"
