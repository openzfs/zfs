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
# A write that fails is reexecuted with new blocks.  The new blocks must
# not be the ones that failed, or a block that cannot be written fails
# forever and the txg never syncs.
#
# STRATEGY:
# 1. Create a pool on a dm-linear device and write a file.
# 2. In each metaslab that holds the file, map 1 MiB right after the
#    file's last block to the dm error target.  The allocator picks the
#    next blocks there.
# 3. Write one more block and sync the pool.
# 4. Verify that the sync finishes, that writes failed, and that the new
#    file is intact before and after an export and import.
#

verify_runnable "global"

if ! command -v dmsetup > /dev/null; then
	log_unsupported "dmsetup is not installed"
fi

VDEV=$TEST_BASE_DIR/write_reexecute_bad_vdev
SRC=$TEST_BASE_DIR/write_reexecute_bad_src
TABLE=$TEST_BASE_DIR/write_reexecute_bad_table
DM=write_reexecute_bad
DMDEV=/dev/mapper/$DM
typeset loopdev=""
typeset -i sectors=0

function cleanup
{
	# Let the writes succeed, so that the pool can be destroyed.
	if (( sectors > 0 )) && dmsetup info $DM > /dev/null 2>&1; then
		echo "0 $sectors linear $loopdev 0" > $TABLE
		dmsetup suspend $DM
		dmsetup reload $DM $TABLE
		dmsetup resume $DM
	fi
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	dmsetup remove $DM > /dev/null 2>&1
	[[ -n "$loopdev" ]] && losetup -d $loopdev
	log_must rm -f $VDEV $SRC $TABLE
}

# Replace the table of the dm device with the table in $TABLE.
function dm_load
{
	log_must cat $TABLE
	log_must dmsetup suspend $DM
	log_must dmsetup reload $DM $TABLE
	log_must dmsetup resume $DM
}

function dm_linear
{
	echo "0 $sectors linear $loopdev 0" > $TABLE
	dm_load
}

log_assert "a write that fails is reexecuted with blocks that did not fail"
log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $VDEV
loopdev=$(losetup -f --show $VDEV)
[[ -n "$loopdev" ]] || log_fail "no loop device for $VDEV"
sectors=$(blockdev --getsz $loopdev)
log_must dmsetup create $DM --table "0 $sectors linear $loopdev 0"
block_device_wait $DMDEV

log_must zpool create -f -o ashift=12 -O compression=off -O recordsize=128k \
    $TESTPOOL $DMDEV
log_must dd if=/dev/urandom of=/$TESTPOOL/file1 bs=128k count=64
log_must zpool sync $TESTPOOL

#
# The end of the last block of file1 in each metaslab, as an offset on the
# device: the vdev labels and the boot area take the first 4 MiB.
#
typeset -i ms_shift=$(zdb -C $TESTPOOL | awk '/metaslab_shift:/ {print $2; exit}')
typeset obj=$(get_objnum /$TESTPOOL/file1)
typeset -A ends
typeset -i off size ms
for dva in $(zdb -dddddd $TESTPOOL/ $obj | awk '$2 == "L0" {print $3}'); do
	off=16#$(echo $dva | cut -d: -f2)
	size=16#$(echo $dva | cut -d: -f3)
	ms=$((off >> ms_shift))
	(( off + size > ${ends[$ms]:-0} )) && ends[$ms]=$((off + size))
done
(( ${#ends[@]} > 0 )) || log_fail "no blocks of file1 found"

typeset e
typeset -i pos=0 start
for e in $(printf "%s\n" "${ends[@]}" | sort -n); do
	start=$(((e + 4 * 1024 * 1024) / 512))
	(( start > pos )) && echo "$pos $((start - pos)) linear $loopdev $pos"
	echo "$start 2048 error"
	pos=$((start + 2048))
done > $TABLE
echo "$pos $((sectors - pos)) linear $loopdev $pos" >> $TABLE
dm_load

log_must dd if=/dev/urandom of=$SRC bs=128k count=1
log_must cp $SRC /$TESTPOOL/file2
zpool sync $TESTPOOL &
typeset -i pid=$! i=0
while kill -0 $pid 2> /dev/null; do
	if (( i++ >= 60 )); then
		# Let the writes succeed, so that zpool sync returns.
		dm_linear
		wait $pid
		log_fail "zpool sync did not finish in 60 seconds"
	fi
	sleep 1
done
wait $pid || log_fail "zpool sync failed"
log_note "zpool sync finished after about $i seconds"

typeset -i errors=$(zpool status -p $TESTPOOL | awk -v d=$DM '$1 == d {print $4}')
(( errors > 0 )) || log_fail "no write to $DMDEV failed"
log_note "$errors writes to $DMDEV failed"

dm_linear
log_must cmp $SRC /$TESTPOOL/file2
log_must check_pool_status $TESTPOOL "errors" "No known data errors"
log_must zpool export $TESTPOOL
log_must zpool import -d /dev/mapper $TESTPOOL
log_must cmp $SRC /$TESTPOOL/file2
log_must check_pool_status $TESTPOOL "errors" "No known data errors"

log_pass "a write that fails is reexecuted with blocks that did not fail"
