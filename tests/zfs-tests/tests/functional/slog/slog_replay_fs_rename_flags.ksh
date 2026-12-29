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
#	A rename puts the renamed file's pending writes in the intent
#	log ahead of the rename record, so a crash after the rename is
#	committed never leaves the new name on data older than the
#	rename.  renameat2(2) with RENAME_EXCHANGE (both files move) and
#	RENAME_WHITEOUT must do the same.
#
# STRATEGY:
#	1. Create a pool with a slog and two file systems with files
#	   holding old data, sync it, and freeze it.
#	2. On each file system, rewrite files without fsync(2), then
#	   - rename(2) one over another (the case that already works),
#	   - exchange two rewritten files with RENAME_EXCHANGE,
#	   - rename one over another with RENAME_WHITEOUT (Linux),
#	   and commit the log without fsync(2) of those files: fsync(2)
#	   of another file on the first file system, of the directory on
#	   the second (Linux).
#	3. Copy the pool's devices while it is still imported: with the
#	   pool frozen only log blocks reach them after the freeze, so the
#	   copy is the pool as a crash right after the fsync(2) leaves it.
#	   An unmount or export would write every record to the log.
#	4. Export the pool and import the copy, which replays the log.
#	5. Every name must hold the data it had at the fsync(2); check
#	   again after an export and import.
#

verify_runnable "global"

log_assert "Replay keeps the data of files moved by renameat2(2) flags."
log_onexit cleanup
log_must setup

log_must zpool create $TESTPOOL $VDEV log mirror $LDEV
log_must zfs create -o compression=off $TESTPOOL/other
log_must zfs create -o compression=off $TESTPOOL/dir

#
# Linux supports both flags.  FreeBSD has no RENAME_WHITEOUT, a kernel that
# predates AT_RENAME_EXCHANGE (15.1) rejects that flag with EINVAL, and one
# without renameat2(2) (14) fails with ENOSYS.
#
typeset exchange=true whiteout=false out
if is_linux ; then
	whiteout=true
else
	log_must touch /$TESTPOOL/other/probe
	if ! out=$(renameat2 -x /$TESTPOOL/other/probe{,} 2>&1) ; then
		[[ "$out" == *"Invalid argument"* ||
		    "$out" == *"Function not implemented"* ]] || \
		    log_fail "exchange failed with \"$out\"," \
		    "expected EINVAL or ENOSYS"
		log_note "RENAME_EXCHANGE is not supported on this kernel"
		exchange=false
	fi
	log_must rm -f /$TESTPOOL/other/probe
fi

typeset fs f
typeset names="ren-src ren-tgt xchg-a xchg-b wo-src wo-tgt"
for fs in other dir; do
	for f in $names sync; do
		log_must dd if=/dev/urandom of=/$TESTPOOL/$fs/$f bs=4k count=1
	done
	# A ZIL header must exist before the freeze.
	log_must dd if=/dev/zero of=/$TESTPOOL/$fs/sync \
	    conv=fdatasync,fsync bs=1 count=1
done
log_must zpool sync $TESTPOOL
log_must zpool freeze $TESTPOOL

#
# New contents, written without fsync(2).  $VDIR/exp-FS-NAME is what
# NAME must hold after the replay.
#
for fs in other dir; do
	typeset d=/$TESTPOOL/$fs
	for f in ren-src xchg-a xchg-b wo-src; do
		log_must dd if=/dev/urandom of=$VDIR/new-$fs-$f bs=128k count=1
		log_must cp $VDIR/new-$fs-$f $d/$f
	done

	log_must mv $d/ren-src $d/ren-tgt
	log_must cp $VDIR/new-$fs-ren-src $VDIR/exp-$fs-ren-tgt

	if $exchange ; then
		log_must renameat2 -x $d/xchg-a $d/xchg-b
		log_must cp $VDIR/new-$fs-xchg-a $VDIR/exp-$fs-xchg-b
		log_must cp $VDIR/new-$fs-xchg-b $VDIR/exp-$fs-xchg-a
	fi

	if $whiteout ; then
		log_must renameat2 -w $d/wo-src $d/wo-tgt
		log_must cp $VDIR/new-$fs-wo-src $VDIR/exp-$fs-wo-tgt
	fi
done

# Commit the log: fsync(2) of an unrelated file, then of a directory.
log_must dd if=/dev/zero of=/$TESTPOOL/other/sync conv=notrunc,fsync \
    bs=1 count=1
if is_linux ; then
	# sync(1) with an operand calls fsync(2) on it.
	log_must sync /$TESTPOOL/dir
else
	log_must dd if=/dev/zero of=/$TESTPOOL/dir/sync conv=notrunc,fsync \
	    bs=1 count=1
fi

# The crash image.
for dev in $VDEV $LDEV; do
	log_must cp $dev $VDIR2/
done
log_must zpool export $TESTPOOL

function check_contents
{
	typeset fs exp name bad=0

	for fs in other dir; do
		for exp in $VDIR/exp-$fs-*; do
			name=${exp#$VDIR/exp-$fs-}
			if ! cmp -s $exp /$TESTPOOL/$fs/$name ; then
				log_note "$fs/$name differs after replay ($1)"
				bad=1
			fi
		done
		if $whiteout && [[ ! -c /$TESTPOOL/$fs/wo-src ]] ; then
			log_note "$fs/wo-src is not a whiteout ($1)"
			bad=1
		fi
	done
	(( bad == 0 )) || log_fail "data written before the rename lost ($1)"
}

log_must zpool import -f -d $VDIR2 $TESTPOOL
check_contents "replay"
log_must zpool export $TESTPOOL
log_must zpool import -d $VDIR2 $TESTPOOL
check_contents "reimport"

log_pass "Replay keeps the data of files moved by renameat2(2) flags."
