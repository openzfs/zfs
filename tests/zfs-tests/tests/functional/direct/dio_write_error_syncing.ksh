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
#	After a Direct I/O write to a block failed, the block can be read and
#	partly overwritten while a write to it from the previous TXG is still
#	being synced.
#
# STRATEGY:
#	1. Write and sync a file with contents A.
#	2. Overwrite all of it with B, slow down the vdev's writes, and start
#	   syncing the TXG.  The vdev queue issues only a few of the writes
#	   at a time, so the last block has a block pointer, but isn't
#	   written yet.
#	3. In the next TXG, make device writes fail and overwrite the last
#	   block with Direct I/O, which must fail.
#	4. While the TXG is still syncing, read the block and overwrite the
#	   start of it.  The block must hold B, except for its start.
#	5. The same must hold after the sync and after an export and import,
#	   and the pool must not have found checksum errors.
#

verify_runnable "global"

typeset -i BS=131072
typeset -i LAST=63
typeset DPOOL=testpool_dio_error
typeset WORK=$TEST_BASE_DIR/dio_write_error_syncing
typeset MNT=$WORK/mnt
typeset FILE=$MNT/file
typeset SYNC_PID=

function cleanup
{
	zinject -c all >/dev/null 2>&1
	[[ -n $SYNC_PID ]] && wait $SYNC_PID
	poolexists $DPOOL && destroy_pool $DPOOL
	restore_tunable TXG_TIMEOUT
	restore_tunable TXG_HISTORY
	rm -rf $WORK
}

function open_txg
{
	kstat_pool $DPOOL txgs | awk '$3 == "O" { t = $1 } END { print t }'
}

function txg_state # txg
{
	kstat_pool $DPOOL txgs | awk -v t=$1 '$1 == t { print $3 }'
}

log_assert "A block can be used after a failed Direct I/O write while an" \
    "older write to it is syncing"
log_onexit cleanup

log_must save_tunable TXG_TIMEOUT
log_must save_tunable TXG_HISTORY
log_must set_tunable64 TXG_TIMEOUT 600
log_must set_tunable32 TXG_HISTORY 100

log_must mkdir -p $WORK/vdev
for f in A B C; do
	log_must dd if=/dev/urandom of=$WORK/$f bs=$BS count=$((LAST + 1))
done
log_must truncate -s 512M $WORK/vdev/file
log_must zpool create -o cachefile=none -O recordsize=128k -O atime=off \
    -O compression=off -O direct=standard -O mountpoint=$MNT $DPOOL \
    $WORK/vdev/file
log_must dd if=$WORK/A of=$FILE bs=$BS
log_must zpool sync $DPOOL

typeset -i txg=$(open_txg)
log_must dd if=$WORK/B of=$FILE bs=$BS conv=notrunc
log_must test $txg -eq $(open_txg)

log_must zinject -d $WORK/vdev/file -D 10000:1 -T write $DPOOL
zpool sync $DPOOL &
SYNC_PID=$!
for i in {1..100}; do
	[[ $(txg_state $txg) == S ]] && break
	sleep 0.1
done
log_must test "$(txg_state $txg)" == S
# Let the sync issue its first writes, whose delay is then set.
sleep 1
log_must zinject -c all

# Reinstate the fault only for the Direct I/O write.
log_must zinject -d $WORK/vdev/file -e io -T write $DPOOL
typeset -i before=$(kstat_pool $DPOOL iostats.direct_write_count)
stride_dd -i $WORK/C -o $FILE -b $BS -c 1 -k $LAST -D 2>$WORK/err
typeset -i rc=$?
log_must zinject -c all
log_must test $rc -ne 0
log_must grep -E "Input/output error|I/O error" $WORK/err
log_must test $(kstat_pool $DPOOL iostats.direct_write_count) -eq $((before + 1))

typeset -i read_rc=0 write_rc=0
cmp $WORK/B $FILE || read_rc=1
dd if=$WORK/A of=$FILE bs=4096 count=1 seek=$((LAST * 32)) conv=notrunc ||
    write_rc=1
typeset state=$(txg_state $txg)
log_must cp $WORK/B $WORK/expect
log_must dd if=$WORK/A of=$WORK/expect bs=4096 count=1 seek=$((LAST * 32)) \
    conv=notrunc

log_must wait $SYNC_PID
SYNC_PID=

log_must zpool status -v $DPOOL
log_must test "$state" == S
(( read_rc == 0 )) || log_fail "The block could not be read, or was not B"
(( write_rc == 0 )) || log_fail "The block could not be overwritten"

log_must cmp $WORK/expect $FILE
log_must zpool sync $DPOOL
log_must cmp $WORK/expect $FILE
typeset cksum=$(zpool get -Hpo value checksum_errors $DPOOL $WORK/vdev/file)
log_must test "$cksum" == 0
log_must zpool export $DPOOL
log_must zpool import -o cachefile=none -d $WORK/vdev $DPOOL
log_must cmp $WORK/expect $FILE

log_pass "A block can be used after a failed Direct I/O write while an" \
    "older write to it is syncing"
