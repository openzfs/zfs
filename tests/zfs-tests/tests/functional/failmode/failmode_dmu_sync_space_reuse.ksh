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
# A dmu_sync() write that fails must not give its space back before its txg
# syncs.  The log block that points to the write can already be on disk (it
# waits only for the write to be ready), so a block allocated in the same
# space in the same txg is then referenced twice by the intent log, and a
# crash before the txg syncs can replay the wrong data or drop an
# acknowledged write.
#
# STRATEGY:
# 1. Create a pool with one data disk, one log disk and one allocator, and
#    two file systems that log 128K writes indirectly (logbias=throughput).
# 2. Delay the log disk, so that the commits below stay in flight.
# 3. Make writes to the data disk fail and overwrite a block of a file in
#    the first file system with O_SYNC.  Its dmu_sync() write fails.
# 4. Let writes succeed and overwrite a block of a file in the second file
#    system with O_SYNC.  Its dmu_sync() write succeeds.
# 5. Make data writes fail again, so that the txg can't sync, and wait for
#    the second write to be committed.
# 6. Check with zdb that the two log records point to different blocks.
#

verify_runnable "global"

typeset zdbout="$TEST_BASE_DIR/zdb.$$"
typeset pid1=""
typeset pid2=""
typeset wid=""

function cleanup
{
	#
	# Writes that failed while errors were injected are marked as retried
	# and still in flight; turning injection off under them trips a debug
	# assertion.  Remove only the write errors first, keeping the log
	# disk's delay, and let those writes and the txg finish.
	#
	[[ -n $wid ]] && zinject -c $wid >/dev/null 2>&1
	zpool clear $TESTPOOL >/dev/null 2>&1
	[[ -n $pid1 ]] && wait $pid1
	[[ -n $pid2 ]] && wait $pid2
	poolexists $TESTPOOL && zpool sync $TESTPOOL
	zinject -c all >/dev/null 2>&1
	destroy_pool $TESTPOOL
	rm -f $zdbout
	restore_tunable SPA_NUM_ALLOCATORS
	restore_tunable TXG_TIMEOUT
}

# zinject_count <handler id>: how many errors the handler has injected
function zinject_count
{
	zinject | awk -v id=$1 '$1 == id { print $NF }'
}

# log_dvas <fs>: the DVAs on the data disk of the TX_WRITE records in fs's log
function log_dvas
{
	awk -v ds="$TESTPOOL/$1" '
	    /^Dataset / { mine = ($2 == ds) }
	    mine && /DVA\[0\]=<0:/ { sub(/.*DVA\[0\]=</, ""); sub(/>.*/, "");
		print }' $zdbout
}

log_assert "A failed dmu_sync() write's space isn't reused in its txg"
log_onexit cleanup

read -r DISK1 DISK2 _ <<<"$DISKS"

# One allocator, so that both writes allocate from the same metaslab, and no
# txg syncs on its own while the writes are in flight.
log_must save_tunable SPA_NUM_ALLOCATORS
log_must set_tunable32 SPA_NUM_ALLOCATORS 1
log_must save_tunable TXG_TIMEOUT
log_must set_tunable32 TXG_TIMEOUT 600

log_must zpool create -f -o failmode=wait $TESTPOOL $DISK1 log $DISK2
for fs in fs1 fs2; do
	log_must zfs create -o recordsize=128k -o compression=off \
	    -o logbias=throughput $TESTPOOL/$fs
	log_must dd if=/dev/urandom of=/$TESTPOOL/$fs/file bs=128k count=1
	# Create the log now: its first commit waits for a txg sync.
	log_must dd if=/dev/urandom of=/$TESTPOOL/$fs/warm bs=4k count=1 \
	    oflag=sync
done
log_must zpool sync $TESTPOOL

log_must zinject -d $DISK2 -D 5000:8 $TESTPOOL

wid=$(zinject -d $DISK1 -e io -T write $TESTPOOL | \
    awk '/Added handler/ { print $3 }')
[[ -n $wid ]] || log_fail "couldn't inject write errors"
dd if=/dev/urandom of=/$TESTPOOL/fs1/file bs=128k count=1 oflag=sync \
    conv=notrunc 2>/dev/null &
pid1=$!
typeset -i i=0
while (( $(zinject_count $wid) == 0 )); do
	(( i++ < 100 )) || log_fail "the first write's dmu_sync() didn't fail"
	sleep 0.1
done
log_must zinject -c $wid
wid=""

dd if=/dev/urandom of=/$TESTPOOL/fs2/file bs=128k count=1 oflag=sync \
    conv=notrunc 2>/dev/null &
pid2=$!
sleep 1
wid=$(zinject -d $DISK1 -e io -T write $TESTPOOL | \
    awk '/Added handler/ { print $3 }')
[[ -n $wid ]] || log_fail "couldn't inject write errors"

i=0
while kill -0 $pid2 2>/dev/null; do
	(( i++ < 60 )) || log_fail "the second write wasn't committed"
	sleep 1
done
wait $pid2 || log_fail "the second write failed"
pid2=""

# The first write's commit failed, so it waits for the txg to sync.
kill -0 $pid1 2>/dev/null || log_fail "the first write's commit didn't fail"

log_must eval "zdb -ivvvv $TESTPOOL > $zdbout 2>&1"
typeset dva1=$(log_dvas fs1)
typeset dva2=$(log_dvas fs2)
log_note "fs1 log record: ${dva1:-none}, fs2 log record: ${dva2:-none}"
[[ -n $dva1 && -n $dva2 ]] || \
    log_fail "expected a log record in each file system: $(cat $zdbout)"
for dva in $dva1; do
	grep -qxF "$dva" <<<"$dva2" && \
	    log_fail "both log records point to $dva"
done

log_pass "A failed dmu_sync() write's space isn't reused in its txg"
