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
# A dmu_sync() write of a gang block that fails frees exactly the space it
# allocated: the pool has no leaked or doubly freed space afterwards.
#
# STRATEGY:
# 1. Create a pool with a data vdev and a log vdev, and a file system that
#    logs every write indirectly.  Make every data block a gang block.
# 2. Make some of the data vdev's writes fail, and write files for a
#    while, so that some dmu_sync() writes of gang blocks fail.
# 3. Let the writes succeed, and check that some commits fell back to a
#    txg sync because their dmu_sync() write failed.
# 4. Export the pool, and check its space accounting with zdb.
# 5. Import and scrub the pool, and check that it has no errors.
#

verify_runnable "global"

typeset dir="$TEST_BASE_DIR/gang_free.$$"
typeset data="$dir/data"
typeset log="$dir/log"
typeset fs=/$TESTPOOL/$TESTFS
typeset wid=""

function cleanup
{
	[[ -n $wid ]] && zinject -c $wid >/dev/null 2>&1
	poolexists $TESTPOOL && zpool sync $TESTPOOL
	zinject -c all >/dev/null 2>&1
	restore_tunable METASLAB_FORCE_GANGING
	restore_tunable METASLAB_FORCE_GANGING_PCT
	destroy_pool $TESTPOOL
	rm -rf $dir
}

log_assert "A failed dmu_sync() write of a gang block frees its space" \
    "exactly once"
log_onexit cleanup

log_must mkdir $dir
log_must truncate -s 1G $data
log_must truncate -s $MINVDEVSIZE $log
log_must zpool create -f $TESTPOOL $data log $log
log_must zfs create -o recordsize=128k -o compression=off \
    -o logbias=throughput -o sync=always $TESTPOOL/$TESTFS

log_must save_tunable METASLAB_FORCE_GANGING
log_must set_tunable64 METASLAB_FORCE_GANGING 16384
log_must save_tunable METASLAB_FORCE_GANGING_PCT
log_must set_tunable32 METASLAB_FORCE_GANGING_PCT 100

#
# Turning injection off while a failed write is being retried trips a debug
# assertion, so keep a harmless handler until the writes have succeeded.
#
log_must zinject -d $data -D 1:1 $TESTPOOL
wid=$(zinject -d $data -e io -T write -f 5 $TESTPOOL | \
    awk '/Added handler/ { print $3 }')
[[ -n $wid ]] || log_fail "couldn't inject write errors"

typeset -i errs=$(kstat zil.zil_commit_error_count)
typeset -i i=0
typeset -i end=$((SECONDS + 20))
while ((SECONDS < end)); do
	dd if=/dev/urandom of=$fs/f$((i % 20)) bs=128k count=8 2>/dev/null
	((i++))
done
log_must zinject -c $wid
wid=""
log_must zpool sync $TESTPOOL
log_must zinject -c all
log_must restore_tunable METASLAB_FORCE_GANGING
log_must restore_tunable METASLAB_FORCE_GANGING_PCT

errs=$(($(kstat zil.zil_commit_error_count) - errs))
log_note "wrote $i files; $errs commits fell back to a txg sync"
((errs > 0)) || log_fail "no dmu_sync() write failed"

log_must zpool export $TESTPOOL
log_must eval "zdb -e -p $dir -b $TESTPOOL > $dir/zdb.out 2>&1"
log_must cat $dir/zdb.out
log_must grep -q "No leaks" $dir/zdb.out

log_must zpool import -d $dir $TESTPOOL
log_must zpool scrub -w $TESTPOOL
log_must check_pool_status $TESTPOOL "errors" "No known data errors"

log_pass "A failed dmu_sync() write of a gang block frees its space" \
    "exactly once"
