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
# DESCRIPTION:
#	'zinject -d DEV -A pause' holds each matching I/O to the device at
#	a ZINJECT_POINT_HOLD() point (zio:vdev_io_start by default), without
#	blocking the thread that issued it, until the handler is cleared;
#	the I/O then completes normally.  -T and -Q pick the I/O by type and
#	priority, and -Q goes with the other device handlers too.
#
# STRATEGY:
#	1. Create a pool on a file, write a file, and export and import the
#	   pool so that nothing of the file is cached.  Disable prefetch.
#	2. Check that the pool can't be exported while a hold handler is in
#	   place, with one that can't match any I/O here.  Then hold sync
#	   reads to the vdev, read a block of the file, and check that the
#	   read is held, and that the device has not started it: a delay
#	   handler for the same reads, which acts when the device starts an
#	   I/O, has matched none.
#	3. Clear the handler, and check that the read completes, reaching
#	   the device, and that the file is intact.
#	4. Hold all writes to the vdev, write a file and sync the pool, and
#	   check that several writes are held and the sync waits; clear the
#	   handler, and check that the sync completes and the file is
#	   intact after an export and import.
#	5. Fail only async reads to the vdev (-e io -Q async_read), and
#	   check that a demand read succeeds.
#	6. Check that a hold point can be named with -n, and that a handler
#	   for another point leaves reads alone.
#	7. Hold a read while zpool add, which holds the pool namespace lock,
#	   waits for it, with another handler bound to the pool before the
#	   hold, and check that 'zinject -c all' returns and the add and
#	   the read complete.
#	8. Check that a hold named after a function that panic handlers
#	   (-p) use is not taken for one.
#	9. Check that '-A pause' with -d rejects -e, -D, -L and another
#	   action, that -Q requires -d and rejects -L and '-A degrade',
#	   that -n with -d requires '-A pause', and that a bad priority is
#	   rejected.
#

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"
verify_inject_points

typeset VDEV=$TEST_BASE_DIR/zinject_device_hold.dat
typeset VDEV2=$TEST_BASE_DIR/zinject_device_hold2.dat
typeset VDEV3=$TEST_BASE_DIR/zinject_device_hold3.dat
typeset addpid=""
typeset POOL=zinject_device_hold
typeset POINT=zio:vdev_io_start
typeset pid=""

function cleanup
{
	zinject -c all
	[[ -n "$pid" ]] && wait $pid
	[[ -n "$addpid" ]] && wait $addpid
	restore_tunable PREFETCH_DISABLE
	poolexists $POOL || zpool import -d $TEST_BASE_DIR $POOL
	destroy_pool $POOL
	rm -f $VDEV $VDEV2 $VDEV3
}

# How many I/Os delay handler $1 has matched.
function delay_matches # id
{
	zinject | awk -v id="$1" '
	    $1 == "ID" && $4 == "DELAY" { t = 1; next }
	    /^$/ { t = 0 }
	    t && $1 == id { print $7 }'
}

function cold_import
{
	log_must zpool export $POOL
	log_must zpool import -d $TEST_BASE_DIR $POOL
}

log_onexit cleanup

log_assert "zinject -d -A pause holds I/O before it reaches the device"

log_must save_tunable PREFETCH_DISABLE
log_must set_tunable32 PREFETCH_DISABLE 1

log_must truncate -s $MINVDEVSIZE $VDEV
log_must zpool create -O compression=off $POOL $VDEV
log_must file_write -b 131072 -c 64 -o create -d R -f /$POOL/file
typeset sum=$(xxh128digest /$POOL/file)
log_must test -n "$sum"
cold_import

#
# A hold handler holds the pool, so an export is refused.  This handler
# holds only rebuild reads, which this pool never issues: a handler that
# held a read the sync thread needs, or a read from a mounted file system
# (on FreeBSD), would make the export's unmount wait until it is cleared.
# The export unmounts the file systems before it is refused, so mount them
# again.
#
typeset id=$(zinject -q -d $VDEV -T read -Q rebuild -A pause $POOL)
log_must test -n "$id"
typeset out
out=$(zpool export $POOL 2>&1) && log_fail "the pool was exported"
[[ "$out" == *"pool is busy"* ]] || log_fail "unexpected error: $out"
log_must poolexists $POOL
log_must zinject -c $id
log_must zfs mount -a

#
# A demand read of the cold file needs sync reads from the vdev, so it is
# held there.  The thread that issued the I/O is not blocked: the reader
# waits for the I/O, as it would for a slow disk.
#
id=$(zinject -q -d $VDEV -T read -Q sync_read -A pause $POOL)
log_must test -n "$id"
log_must test "$(inject_point_field $id POINT)" = "$POINT"
log_must test "$(inject_point_field $id PRIORITY)" = "sync_read"
typeset probe=$(zinject -q -d $VDEV -T read -Q sync_read -D 1:1 $POOL)
log_must test -n "$probe"
log_must test "$(delay_matches $probe)" = "0"

dd if=/$POOL/file of=/dev/null bs=128k count=1 skip=8 2>/dev/null &
pid=$!
wait_inject_point $id 1 60 || log_fail "no read reached $POINT"
log_must sleep 3
kill -0 $pid 2>/dev/null || log_fail "the read was not held"
log_must test "$(delay_matches $probe)" = "0"

log_must zinject -c $id
wait $pid || log_fail "the held read failed"
pid=""
(( $(delay_matches $probe) > 0 )) ||
    log_fail "the read did not reach the device"
log_must zinject -c $probe
log_must test "$(xxh128digest /$POOL/file)" = "$sum"
log_must check_pool_status $POOL "errors" "No known data errors"

#
# Writes are held too, and one clear lets every held I/O go: the sync
# writes the file's blocks and the metadata above them, all of them held.
# Sync first, so that no earlier txg is left to sync: its few writes would
# be held, and the txg of the file would wait behind it.
#
log_must zpool sync $POOL
id=$(zinject -q -d $VDEV -T write -A pause $POOL)
log_must test -n "$id"
log_must file_write -b 131072 -c 16 -o create -d R -f /$POOL/wfile
typeset wsum=$(xxh128digest /$POOL/wfile)
log_must test -n "$wsum"
zpool sync $POOL &
pid=$!
wait_inject_point $id 8 60 || log_fail "fewer than 8 writes were held"
log_must sleep 3
kill -0 $pid 2>/dev/null || log_fail "the sync did not wait for the writes"
log_must zinject -c $id
wait $pid || log_fail "the sync failed"
pid=""
cold_import
log_must test "$(xxh128digest /$POOL/wfile)" = "$wsum"

#
# -Q picks the I/O for an error handler too: failing async reads leaves a
# demand read alone.
#
cold_import
id=$(zinject -q -d $VDEV -T read -Q async_read -e io $POOL)
log_must test -n "$id"
log_must dd if=/$POOL/file of=/dev/null bs=128k count=1 skip=16
log_must zinject -c $id

id=$(zinject -q -d $VDEV -n $POINT -A pause $POOL)
log_must test -n "$id"
log_must test "$(inject_point_field $id POINT)" = "$POINT"
log_must zinject -c $id

cold_import
id=$(zinject -q -d $VDEV -n zio:no_such_point -A pause $POOL)
log_must test -n "$id"
log_must test "$(inject_point_field $id POINT)" = "zio:no_such_point"
log_must timeout 60 dd if=/$POOL/file of=/dev/null bs=128k count=1 skip=24
log_must test "$(inject_point_field $id INJECT)" = "0"
log_must zinject -c $id

#
# Clearing handlers doesn't wait for a thread that holds the pool namespace
# lock.  zpool add holds it while it waits for the held read, and the error
# handler, which holds the pool too and matches nothing here, comes before
# the hold, so 'zinject -c all' clears it first.
#
cold_import
typeset idle=$(zinject -q -d $VDEV -T read -Q rebuild -e io $POOL)
log_must test -n "$idle"
id=$(zinject -q -d $VDEV -T read -A pause $POOL)
log_must test -n "$id"
dd if=/$POOL/file of=/dev/null bs=128k count=1 skip=32 2>/dev/null &
pid=$!
wait_inject_point $id 1 60 || log_fail "no read reached $POINT"
log_must truncate -s $MINVDEVSIZE $VDEV2
zpool add -f $POOL $VDEV2 &
addpid=$!
log_must sleep 3
kill -0 $addpid || log_fail "zpool add did not wait for the held read"
zinject -c all &
typeset clrpid=$!
typeset -i i=0
while kill -0 $clrpid 2>/dev/null && ((i++ < 60)); do
	sleep 1
done
if kill -0 $clrpid 2>/dev/null; then
	zinject -c $id
	wait $clrpid
	log_fail "'zinject -c all' waited for the thread the hold blocked"
fi
wait $clrpid || log_fail "'zinject -c all' failed"
wait $addpid || log_fail "zpool add failed"
addpid=""
wait $pid || log_fail "the held read failed"
pid=""
log_must test "$(xxh128digest /$POOL/file)" = "$sum"

#
# A hold names its point in the same field as a panic handler (-p) names
# its function.  spa_vdev_exit() looks for panic handlers when a vdev is
# added; a hold named after it must not be taken for one.
#
id=$(zinject -q -d $VDEV -n spa_vdev_exit -A pause $POOL)
log_must test -n "$id"
log_must truncate -s $MINVDEVSIZE $VDEV3
log_must zpool add -f $POOL $VDEV3
log_must test "$(inject_point_field $id INJECT)" = "0"
log_must zinject -c $id

log_mustnot zinject -d $VDEV -A pause -e io $POOL
log_mustnot zinject -d $VDEV -A pause -D 10 $POOL
log_mustnot zinject -d $VDEV -A pause -L uber $POOL
log_mustnot zinject -d $VDEV -L uber -Q scrub $POOL
log_mustnot zinject -n $POINT -Q sync_read -A pause $POOL
log_mustnot zinject -n $POINT -d $VDEV -e io $POOL
log_mustnot zinject -d $VDEV -A pause -Q bogus $POOL
log_mustnot zinject -d $VDEV -A pause -A degrade $POOL
log_mustnot zinject -d $VDEV -A degrade -Q scrub $POOL
[[ "$(zinject)" == "No handlers registered."* ]] ||
    log_fail "a rejected handler was registered"
log_must check_pool_status $POOL "state" "ONLINE"

log_pass "zinject -d -A pause holds I/O before it reaches the device"
