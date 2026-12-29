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
. $STF_SUITE/tests/functional/direct/dio.kshlib

#
# DESCRIPTION:
#	When an O_DIRECT write starts in the middle of a block, and the part
#	that is written directly fails, write(2) returns the length of the
#	part before it, which went through the ARC.  That part must be in the
#	file, and be logged by fsync(2).
#
# STRATEGY:
#	1. Write and sync a file that ends with a whole block, and one that
#	   ends in the middle of a block.
#	2. Make device writes fail, and write to both with O_DIRECT from the
#	   middle of their last block to beyond its end.  Each write must
#	   return the length up to the end of that block.
#	3. The files must have the size and the contents of the part that was
#	   written, and a new mtime.
#	4. fsync(2) the files, and copy the vdev before the TXG syncs, as a
#	   crash would leave it.
#	5. Check the files again after an export and import, and in the copy,
#	   whose import replays the ZIL.
#

verify_runnable "global"

typeset -i BS=131072
typeset -i HALF=65536
typeset DPOOL=testpool_dio_error
typeset WORK=$TEST_BASE_DIR/dio_unaligned_write_error
typeset MNT=$WORK/mnt

function cleanup
{
	zinject -c all >/dev/null 2>&1
	poolexists $DPOOL && destroy_pool $DPOOL
	restore_tunable TXG_TIMEOUT
	restore_tunable TXG_HISTORY
	rm -rf $WORK
}

function open_txg
{
	kstat_pool $DPOOL txgs | awk '$3 == "O" { t = $1 } END { print t }'
}

function mtime
{
	if is_freebsd; then
		stat -f %Fm $1
	else
		stat -c %.Y $1
	fi
}

function check_files # when
{
	typeset f

	for f in overwrite extend; do
		log_note "$1: checking $f"
		# cmp(1) fails if the sizes differ
		cat $MNT/$f | cmp - $WORK/expect || \
		    log_fail "$1: $f has lost what write(2) reported"
	done
}

log_assert "The part of an O_DIRECT write that was written is kept"
log_onexit cleanup

log_must save_tunable TXG_TIMEOUT
log_must save_tunable TXG_HISTORY
log_must set_tunable64 TXG_TIMEOUT 600
log_must set_tunable32 TXG_HISTORY 100

log_must mkdir -p $WORK/vdev $WORK/crash
log_must dd if=/dev/urandom of=$WORK/A bs=$HALF count=4
log_must dd if=/dev/urandom of=$WORK/B bs=$HALF count=7

# What both files hold after the write: 3 half blocks of A, then 1 of B.
log_must dd if=$WORK/A of=$WORK/expect bs=$HALF count=3
log_must dd if=$WORK/B of=$WORK/expect bs=$HALF count=1 seek=3 conv=notrunc

log_must truncate -s 512M $WORK/vdev/file
log_must zpool create -o cachefile=none -O recordsize=128k -O atime=off \
    -O compression=off -O direct=standard -O mountpoint=$MNT $DPOOL \
    $WORK/vdev/file
# The first fsync(2) creates the ZIL, which syncs the TXG, so do it here.
log_must dd if=$WORK/A of=$MNT/overwrite bs=$HALF count=4 conv=fsync
log_must dd if=$WORK/A of=$MNT/extend bs=$HALF count=3 conv=fsync
log_must zpool sync $DPOOL

typeset -i txg=$(open_txg)
typeset mtime1=$(mtime $MNT/overwrite) mtime2=$(mtime $MNT/extend)
sleep 1
log_must zinject -d $WORK/vdev/file -e io -T write $DPOOL
for f in overwrite extend; do
	stride_dd -i $WORK/B -o $MNT/$f -b $((HALF * 7)) -c 1 \
	    -K -k $((HALF * 3)) -D 2>$WORK/err
	log_must grep "short write, wrote $HALF bytes" $WORK/err
done
log_must zinject -c all

check_files "After the write"
log_must test "$mtime1" != "$(mtime $MNT/overwrite)"
log_must test "$mtime2" != "$(mtime $MNT/extend)"

# fsync(2) without writing
for f in overwrite extend; do
	log_must dd if=/dev/null of=$MNT/$f conv=notrunc,fsync
done
log_must cp $WORK/vdev/file $WORK/crash/file
log_must test $txg -eq $(open_txg)

log_must zpool export $DPOOL
log_must zpool import -o cachefile=none -d $WORK/vdev $DPOOL
check_files "After the import"
log_must zpool export $DPOOL
log_must zpool import -o cachefile=none -d $WORK/crash $DPOOL
check_files "After a crash and ZIL replay"

log_pass "The part of an O_DIRECT write that was written is kept"
