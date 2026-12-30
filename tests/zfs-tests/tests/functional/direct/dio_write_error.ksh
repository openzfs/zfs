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
#	A Direct I/O write that fails leaves the blocks as they were,
#	including changes made to them earlier in the same TXG.
#
# STRATEGY:
#	1. Write and sync files with contents A.
#	2. In one TXG, change a block of each file in a different way:
#	   buffered write, Direct I/O write, block clone, hole punch, and a
#	   buffered write to a new file, some followed by fsync(2).
#	3. In the same TXG, make device writes fail and overwrite these
#	   blocks with Direct I/O.  Each write must fail with EIO.
#	4. The files must have the contents of step 2 at once, after the TXG
#	   synced, and after an export and import.
#	5. Copy the vdev before the TXG syncs, as a crash would leave it.
#	   Importing the copy replays the ZIL, and the files that were
#	   fsynced must have the contents of step 2.
#	6. Without the fault, the Direct I/O writes succeed.
#	7. Overwrite many blocks with one Direct I/O write, failing the writes
#	   to one of two vdevs.  None of the blocks may change.
#	   Append to a file in the same way.  When the file is extended later,
#	   the blocks of the failed write must read as zeros.
#	8. zdb finds no leaked blocks.
#

verify_runnable "global"

typeset -i BS=131072
typeset DPOOL=testpool_dio_error
typeset WORK=$TEST_BASE_DIR/dio_write_error
typeset MNT=$WORK/mnt
typeset -i failures=0

function cleanup
{
	zinject -c all >/dev/null 2>&1
	poolexists $DPOOL && destroy_pool $DPOOL
	restore_tunable TXG_TIMEOUT
	restore_tunable TXG_HISTORY
	restore_tunable BCLONE_ENABLED
	rm -rf $WORK
}

function open_txg
{
	kstat_pool $DPOOL txgs | awk '$3 == "O" { t = $1 } END { print t }'
}

function write_blocks # file block count source [dd conv]
{
	log_must dd if=$4 of=$1 bs=$BS seek=$2 count=$3 conv=notrunc${5:+,$5}
}

# Overwrite blocks with a single Direct I/O write, which must fail.
function direct_write_fails # file count
{
	typeset -i before after
	typeset err=$WORK/err

	before=$(kstat_pool $DPOOL iostats.direct_write_count)
	stride_dd -i $WORK/C -o $1 -b $((BS * $2)) -c 1 -K -k $BS -D 2>$err
	typeset -i rc=$?
	after=$(kstat_pool $DPOOL iostats.direct_write_count)
	(( rc != 0 )) || log_fail "Direct I/O write to $1 did not fail"
	# The second text is the one of musl.
	grep -qE "Input/output error|I/O error" $err ||
	    log_fail "Not EIO: $(<$err)"
	(( after - before == $2 )) ||
	    log_fail "Not a Direct I/O write: $before to $after"
}

# cmp(1) on FreeBSD maps its files, and Direct I/O is not used for a file with
# mapped pages, so let it read the file under test from a pipe.
function same # expected file
{
	cat $2 | cmp $1 -
}

# Compare files with what they should hold.  Go on after a mismatch, so that
# the log shows every affected case.
function check_files # when file...
{
	typeset when=$1 f
	shift

	for f in "$@"; do
		if same $WORK/expect/$f $MNT/$f; then
			log_note "$when: $f is right"
		else
			log_note "ERROR: $when: $f has lost its last change"
			((failures += 1))
		fi
	done
}

function check_leaks # vdev directory
{
	log_must zpool export $DPOOL
	log_must zdb -e -p $1 -b $DPOOL
}

log_assert "A failed Direct I/O write leaves the blocks as they were"
log_onexit cleanup

log_must save_tunable TXG_TIMEOUT
log_must save_tunable TXG_HISTORY
log_must save_tunable BCLONE_ENABLED
log_must set_tunable64 TXG_TIMEOUT 600
log_must set_tunable32 TXG_HISTORY 100
log_must set_tunable32 BCLONE_ENABLED 1

log_must mkdir -p $WORK/vdev $WORK/vdev2 $WORK/crash $WORK/expect
for f in A B C; do
	log_must dd if=/dev/urandom of=$WORK/$f bs=$BS count=65
done
log_must dd if=/dev/zero of=$WORK/zero bs=$BS count=1

log_must truncate -s 512M $WORK/vdev/file
log_must zpool create -o cachefile=none -O recordsize=128k -O atime=off \
    -O compression=off -O direct=standard -O mountpoint=$MNT $DPOOL \
    $WORK/vdev/file

typeset old="none buffered buffered_fsync late_fsync direct direct_fsync"
old="$old clone hole"
typeset new="new new_fsync"
typeset fsynced="buffered_fsync late_fsync direct_fsync new_fsync"

for f in $old; do
	write_blocks $MNT/$f 0 3 $WORK/A
	write_blocks $WORK/expect/$f 0 3 $WORK/A
done
# The first fsync(2) creates the ZIL, which syncs the TXG, so do it here.
write_blocks $MNT/source 0 1 $WORK/B fsync
log_must zpool sync $DPOOL

# The changes to block 1 of each file.
typeset -i txg1=$(open_txg)
write_blocks $MNT/buffered 1 1 $WORK/B
write_blocks $MNT/buffered_fsync 1 1 $WORK/B fsync
write_blocks $MNT/late_fsync 1 1 $WORK/B
log_must stride_dd -i $WORK/B -o $MNT/direct -b $BS -c 1 -k 1 -D
log_must stride_dd -i $WORK/B -o $MNT/direct_fsync -b $BS -c 1 -k 1 -D
write_blocks $MNT/direct_fsync 0 1 $WORK/A fsync
log_must clonefile -f $MNT/source $MNT/clone 0 $BS $BS
log_must punch_hole $BS $BS $MNT/hole
write_blocks $MNT/new 0 3 $WORK/B
write_blocks $MNT/new_fsync 0 3 $WORK/B fsync

for f in $old; do
	[[ $f == none || $f == hole ]] || \
	    write_blocks $WORK/expect/$f 1 1 $WORK/B
done
write_blocks $WORK/expect/hole 1 1 $WORK/zero
for f in $new; do
	write_blocks $WORK/expect/$f 0 3 $WORK/B
done
check_files "Before the failed writes" $old $new
(( failures == 0 )) || log_fail "The files are wrong before the test"

log_must zinject -d $WORK/vdev/file -e io -T write $DPOOL
for f in $old $new; do
	direct_write_fails $MNT/$f 1
done
log_must zinject -c all

check_files "After the failed writes" $old $new

# An fsync(2) now must log what the file holds now.
write_blocks $MNT/late_fsync 2 1 $WORK/B fsync
write_blocks $WORK/expect/late_fsync 2 1 $WORK/B

typeset -i txg2=$(open_txg)
log_must test $txg1 -gt 0
log_must test $txg1 -eq $txg2
log_must cp $WORK/vdev/file $WORK/crash/file
log_must test $txg1 -eq $(open_txg)

log_must zpool sync $DPOOL
check_files "After the sync" $old $new

log_must zpool export $DPOOL
log_must zpool import -o cachefile=none -d $WORK/vdev $DPOOL
check_files "After the import" $old $new
# The failed writes were logged as errors; a scrub finds nothing wrong.
log_must zpool scrub -w $DPOOL
log_must check_pool_status $DPOOL "errors" "No known data errors"

# Without the fault the write works.
for f in $old $new; do
	log_must stride_dd -i $WORK/C -o $MNT/$f -b $BS -c 1 -k 1 -D
	log_must cp $WORK/expect/$f $WORK/expect/$f.retry
	write_blocks $WORK/expect/$f.retry 1 1 $WORK/C
	log_must same $WORK/expect/$f.retry $MNT/$f
done
check_leaks $WORK/vdev

log_must zpool import -o cachefile=none -d $WORK/crash $DPOOL
check_files "After a crash and ZIL replay" $fsynced
check_leaks $WORK/crash

# One write of many blocks, some of which are written.
log_must truncate -s 512M $WORK/vdev2/file1 $WORK/vdev2/file2
log_must zpool create -o cachefile=none -O recordsize=128k -O atime=off \
    -O compression=off -O direct=standard -O mountpoint=$MNT $DPOOL \
    $WORK/vdev2/file1 $WORK/vdev2/file2
write_blocks $MNT/partial 0 65 $WORK/A fsync
write_blocks $MNT/append 0 1 $WORK/A
log_must zpool sync $DPOOL
txg1=$(open_txg)
write_blocks $MNT/partial 0 65 $WORK/B fsync
write_blocks $WORK/expect/partial 0 65 $WORK/B
write_blocks $WORK/expect/append 0 1 $WORK/A
log_must truncate -s $((65 * BS)) $WORK/expect/append

typeset -i bytes1=$(zpool get -Hpo value write_bytes $DPOOL $WORK/vdev2/file1)
log_must zinject -d $WORK/vdev2/file2 -e io -T write $DPOOL
direct_write_fails $MNT/partial 64
direct_write_fails $MNT/append 64
log_must zinject -c all
log_must test $(stat_size $MNT/append) -eq $BS
log_must truncate -s $((65 * BS)) $MNT/append
typeset -i bytes2=$(zpool get -Hpo value write_bytes $DPOOL $WORK/vdev2/file1)
log_note "The failed write wrote $((bytes2 - bytes1)) bytes to the good vdev"
# Each vdev gets about 64 of the 128 blocks.  A vdev whose writes fail is also
# probed, which writes 24K to it each time, so one block would prove nothing.
log_must test $((bytes2 - bytes1)) -ge $((32 * BS))

check_files "After a partly failed write" partial append
log_must test $txg1 -eq $(open_txg)
log_must zpool export $DPOOL
log_must zpool import -o cachefile=none -d $WORK/vdev2 $DPOOL
check_files "After a partly failed write and an import" partial append
check_leaks $WORK/vdev2

(( failures == 0 )) || log_fail "$failures files have lost their last change"

log_pass "A failed Direct I/O write leaves the blocks as they were"
