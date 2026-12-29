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
#	Replay must refuse a TX_WRITE log record whose lr_length doesn't
#	fit the data it carries, rather than take lr_length from the log as
#	it is and write other memory into the file or clear past the end of
#	the replay buffer, and zdb must print such a record.
#
# STRATEGY:
#	For each case: create a pool with a slog, freeze it, log one write,
#	and export it.  Change that record's lr_length on the slog and
#	recompute the log block's checksum, so the block is still valid.
#	Check that zdb shows the changed record, then import the pool,
#	which replays the log.  Replay must stop at the record with EINVAL,
#	leaving the file or volume as it was before the freeze:
#	1. a WR_COPIED file write whose length is 1M, with 4K of data;
#	2. a WR_NEED_COPY file write whose length is 1M, with 4K of data;
#	3. a WR_INDIRECT zvol write whose length is two blocks;
#	4. a WR_INDIRECT file write of a hole whose length is 20M, more
#	   than the largest block.
#

verify_runnable "global"

function cleanup_wrlen
{
	cleanup
	rm -f $CRAFT $TEST_BASE_DIR/wrlen.*.$$
}

typeset CRAFT=$TEST_BASE_DIR/wrlen.craft.py.$$
typeset OUT=$TEST_BASE_DIR/wrlen.out.$$
typeset FS=$TESTPOOL/$TESTFS
typeset MNT=/$FS
typeset VOL=$TESTPOOL/$TESTVOL
typeset VOLDEV=$ZVOL_DEVDIR/$VOL
typeset sum obj

#
# craft DEV FOID OFFSET LENGTH: in the log blocks on DEV, find the newest
# TX_WRITE record for object FOID at OFFSET, set its lr_length to LENGTH,
# and update the block's embedded
# fletcher4 checksum.  The checksum is linear in the block's 32-bit
# words, so it is updated for the changed words alone: the checksum
# verifier, which isn't on the device, doesn't need to be known.
#
cat >$CRAFT <<'EOF'
import struct, sys

dev, foid, offset, value = sys.argv[1:]
txtype, foid, offset, value = 9, int(foid), int(offset), int(value)
LENGTH = 48     # lr_length in lr_write_t
MAGIC = struct.pack('<Q', 0x210da7ab10c7a11)    # ZEC_MAGIC
M64 = (1 << 64) - 1
OBJ = (1 << 48) - 1
data = bytearray(open(dev, 'rb').read())
hits = []
pos = data.find(MAGIC)
while pos >= 0:
    blk = pos - 144     # zil_chain_t: zc_eck.zec_magic at 144, records at 184
    if blk >= 0 and blk % 512 == 0:
        nused = struct.unpack_from('<Q', data, blk + 136)[0]
        rec = blk + 184
        while nused <= len(data) - blk and rec + 56 <= blk + nused:
            t, reclen = struct.unpack_from('<QQ', data, rec)
            if reclen < 32 or rec + reclen > blk + nused:
                break
            f, o = struct.unpack_from('<QQ', data, rec + 32)
            if (t & 0xff) == txtype and (f & OBJ) == foid and o == offset:
                seq = struct.unpack_from('<Q', data, rec + 24)[0]
                hits.append((seq, blk, nused, rec))
            rec += reclen
    pos = data.find(MAGIC, pos + 1)
if not hits:
    sys.exit('no TX_WRITE for object %d at %d' % (foid, offset))
seq, blk, nused, rec = max(hits)
at = rec + LENGTH
old = struct.unpack_from('<Q', data, at)[0]
size = (nused + 4095) // 4096 * 4096     # checksummed: ZIL_MIN_BLKSZ
words = size // 4
ck = list(struct.unpack_from('<4Q', data, blk + 152))
oldw = struct.unpack_from('<2I', data, at)
struct.pack_into('<Q', data, at, value)
neww = struct.unpack_from('<2I', data, at)
for k in range(2):
    m = words - (at - blk) // 4 - k
    d = (neww[k] - oldw[k]) & M64
    for i, mult in enumerate((1, m, m * (m + 1) // 2,
                              m * (m + 1) * (m + 2) // 6)):
        ck[i] = (ck[i] + d * mult) & M64
struct.pack_into('<4Q', data, blk + 152, *ck)
with open(dev, 'r+b') as fd:
    fd.seek(blk)
    fd.write(data[blk:blk + size])
print('TX_WRITE object %d at %d, seq %d (block at %d): length %d -> %d' %
      (foid, offset, seq, blk, old, value))
EOF

#
# Pool with a slog, so that writes are logged with their data, and the log
# is only on $SDEV, which starts out zeroed: the only record that craft
# finds is the one logged after the freeze.  The file system's log is
# started (a log header needs a txg sync), then logging is off until
# start_log, so that setting up the case logs nothing.
#
function new_pool
{
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	log_must truncate -s 0 $SDEV
	log_must truncate -s $MINVDEVSIZE $SDEV
	log_must zpool create -f $TESTPOOL $VDEV log $SDEV
	log_must zfs create -o compression=off -o sync=always $FS
	log_must dd if=/dev/zero of=$MNT/sync conv=fsync bs=4k count=1
	log_must zfs set sync=disabled $FS
}

function start_log # dataset [sync]
{
	log_must zpool sync $TESTPOOL
	log_must zfs set sync=${2:-always} $1
	log_must zpool freeze $TESTPOOL
}

function objid # path
{
	ls -i $1 | awk '{print $1}'
}

#
# craft_and_replay DS FOID OFFSET LENGTH ROOM: export, change the record's
# length, check that zdb sees the change (the block's checksum is good)
# and prints the log without failing, then import (replay) and check that
# replay refused the record.  ROOM is the most the record or its block
# holds, as zdb prints it.
#
function craft_and_replay
{
	typeset ds=$1 foid=$2 offset=$3 length=$4 room=$5
	typeset hex=$(printf "%x" $length)
	typeset before after

	log_must_busy zpool export $TESTPOOL
	log_must python3 $CRAFT $SDEV $foid $offset $length
	log_must eval "zdb -e -p $VDIR -ivvv $ds >$OUT 2>&1"
	log_must grep -q "foid $foid, offset $(printf %x $offset), length $hex" \
	    $OUT
	log_must eval "zdb -e -p $VDIR -ivvvvv $ds >$OUT 2>&1"
	log_must grep -q "bad length 0x$hex, record or block holds $room" $OUT
	before=$(dmesg | grep -c "replay transaction error 22, dataset $ds,")
	log_must zpool import -f -d $VDIR $TESTPOOL
	after=$(dmesg | grep -c "replay transaction error 22, dataset $ds,")
	log_note "replay errors for $ds in the kernel log: $before -> $after"
	log_must test $after -gt $before
	log_must eval "zpool status -x $TESTPOOL | grep -q healthy"
}

log_assert "Replay refuses a TX_WRITE whose lr_length doesn't fit its data."
log_onexit cleanup_wrlen
log_must setup

#
# 1. and 2. A WR_COPIED (sync=always) and a WR_NEED_COPY (an fsync after
#    the write) record whose length is past the end of its data.
#
for sync in always standard; do
	new_pool
	log_must dd if=/dev/urandom of=$MNT/f bs=8k count=1
	sum=$(xxh128digest $MNT/f)
	obj=$(objid $MNT/f)
	start_log $FS $sync
	log_must dd if=/dev/urandom of=$MNT/f bs=4k count=1 conv=notrunc,fsync
	craft_and_replay $FS $obj 0 $((1024 * 1024)) 0x1000
	log_must test $(stat_size $MNT/f) -eq 8192
	log_must test "$(xxh128digest $MNT/f)" = "$sum"
done

#
# 3. A zvol WR_INDIRECT write whose length is two of its blocks: the block
#    after it must not be written.
#
new_pool
log_must zfs create -V 1m -o volblocksize=16k -o compression=off \
    -o sync=disabled -o logbias=throughput $VOL
block_device_wait $VOLDEV
log_must dd if=/dev/urandom of=$VOLDEV bs=16k count=4
# 16k writes: O_DIRECT, from stride_dd's aligned buffer (see
# slog_replay_volume_split_write).  The first, to block 3, starts the log.
log_must dd if=/dev/urandom of=$TEST_BASE_DIR/wrlen.new.$$ bs=16k count=1
log_must zfs set sync=always $VOL
log_must stride_dd -i $TEST_BASE_DIR/wrlen.new.$$ -o $VOLDEV -b 16384 \
    -c 1 -k 3 -D
log_must zpool sync $TESTPOOL
log_must eval "dd if=$VOLDEV of=$TEST_BASE_DIR/wrlen.vol.$$ bs=16k count=4"
log_must zpool freeze $TESTPOOL
log_must stride_dd -i $TEST_BASE_DIR/wrlen.new.$$ -o $VOLDEV -b 16384 \
    -c 1 -k 1 -D
craft_and_replay $VOL 1 16384 32768 0x4000
block_device_wait $VOLDEV
log_must eval "dd if=$VOLDEV of=$TEST_BASE_DIR/wrlen.got.$$ bs=16k count=4"
log_must cmp $TEST_BASE_DIR/wrlen.vol.$$ $TEST_BASE_DIR/wrlen.got.$$

#
# 4. A WR_INDIRECT write of zeros, which compression makes a hole, whose
#    length is 20M: more than any block holds.  Replay clears that much
#    of its buffer and writes it to the file.
#
new_pool
log_must zfs set compression=lz4 logbias=throughput recordsize=128k $FS
log_must dd if=/dev/urandom of=$MNT/f bs=128k count=2
sum=$(xxh128digest $MNT/f)
obj=$(objid $MNT/f)
start_log $FS
log_must dd if=/dev/zero of=$MNT/f bs=128k count=1 conv=notrunc
craft_and_replay $FS $obj 0 $((20 * 1024 * 1024)) 0x1000000
log_must test $(stat_size $MNT/f) -eq 262144
log_must test "$(xxh128digest $MNT/f)" = "$sum"

log_pass "Replay refuses a TX_WRITE whose lr_length doesn't fit its data."
