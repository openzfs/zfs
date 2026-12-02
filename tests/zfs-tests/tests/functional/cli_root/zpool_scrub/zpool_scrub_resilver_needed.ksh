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
#	A scrub requested while a device still needs a healing resilver
#	covers the txgs it was asked for, not only those the device lacks,
#	and repairs the device.  It posts scrub events and records the txg
#	it was set up in as last_scrubbed_txg.  A scrub of a txg range also
#	starts no later than the first txg the device lacks, as completing
#	it marks all of the device's earlier txgs as repaired.
#
#	The device is brought back while a sequential resilver of another
#	top-level vdev is held with zfs_scan_suspend_progress, so that its
#	healing resilver request is dropped and the scrub is reliably set
#	up while the device lacks data.
#
# STRATEGY:
#	1. Take a mirror child out, write a file, bring the child back with
#	   its resilver dropped, and scrub.  Verify that the scrub was set
#	   up for all txgs, posted scrub_start and scrub_finish and no
#	   resilver_start, recorded the txg it was set up in, and repaired
#	   the child: a following scrub repairs nothing.
#	2. Take a mirror child out, write a file, scrub, which leaves the
#	   offline child's DTL alone, write another file, bring the child
#	   back with its resilver dropped, and scrub with -C.  Verify that
#	   the scrub started before last_scrubbed_txg, where the child's DTL
#	   starts, ran up to the txg it was set up in, recorded that txg,
#	   and repaired the child: a following scrub repairs nothing.
#

verify_runnable "global"

typeset VDEV_PREFIX="$TEST_BASE_DIR/zpool_scrub_resilver_needed.vdev"
typeset REF_FILE1="$TEST_BASE_DIR/zpool_scrub_resilver_needed.ref1"
typeset REF_FILE2="$TEST_BASE_DIR/zpool_scrub_resilver_needed.ref2"
typeset ORIG_SCAN_SUSPEND_PROGRESS=$(get_tunable SCAN_SUSPEND_PROGRESS)
typeset ORIG_REBUILD_SCRUB_ENABLED=$(get_tunable REBUILD_SCRUB_ENABLED)
set -A VDEVS

function cleanup
{
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS \
	    $ORIG_SCAN_SUSPEND_PROGRESS
	log_must set_tunable32 REBUILD_SCRUB_ENABLED \
	    $ORIG_REBUILD_SCRUB_ENABLED
	poolexists $TESTPOOL1 && destroy_pool $TESTPOOL1
	rm -f $REF_FILE1 $REF_FILE2 ${VDEV_PREFIX}.*
}

#
# Create a pool of two mirrors and write the first file.  The child to
# bring back is VDEVS[1]; the sequential resilver is held on the second
# mirror.
#
function create_pool
{
	typeset -i i=0

	while (( i < 5 )); do
		VDEVS[$i]="${VDEV_PREFIX}.$i"
		log_must truncate -s $MINVDEVSIZE ${VDEVS[$i]}
		(( i += 1 ))
	done
	log_must zpool create -O compression=off $TESTPOOL1 \
	    mirror ${VDEVS[0]} ${VDEVS[1]} mirror ${VDEVS[2]} ${VDEVS[3]}
	log_must cp $REF_FILE1 /$TESTPOOL1/file1
	sync_pool $TESTPOOL1
}

function scan_setups # pool [func]
{
	zpool history -i $1 | grep -c " scan setup func=${2:-[0-9]*} "
}

#
# Print the last "scan setup" record of the pool's history.
#
function last_scan_setup # pool
{
	zpool history -i $1 | awk '/ scan setup / { line = $0 } END {
	    print line }'
}

#
# Print a field of a "scan setup" record: txg, func, mintxg or maxtxg.
#
function setup_field # record field
{
	if [[ $2 == "txg" ]]; then
		echo "$1" | sed -n 's/.*\[txg:\([0-9]*\)\].*/\1/p'
	else
		echo "$1" | sed -n "s/.* $2=\([0-9]*\).*/\1/p"
	fi
}

#
# Bring VDEVS[1] back while a sequential resilver of the second mirror is
# held.  Its healing resilver is requested asynchronously, and dropped
# while the sequential resilver is active: give the request time to be
# processed, let the sequential resilver finish, and check that no scan
# was set up meanwhile.
#
function bring_back
{
	typeset -i setups

	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 1
	log_must zpool attach -s $TESTPOOL1 ${VDEVS[2]} ${VDEVS[4]}
	log_must is_pool_resilvering $TESTPOOL1
	setups=$(scan_setups $TESTPOOL1)

	log_must zpool online $TESTPOOL1 ${VDEVS[1]}
	log_must check_vdev_state $TESTPOOL1 ${VDEVS[1]} "ONLINE"
	sync_pool $TESTPOOL1
	sleep 2

	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
	log_must zpool wait -t resilver $TESTPOOL1
	sync_pool $TESTPOOL1
	if (( $(scan_setups $TESTPOOL1) != setups )); then
		log_must zpool history -i $TESTPOOL1
		log_fail "A scan started before the scrub request"
	fi
}

function verify_repaired
{
	log_must zpool scrub -w $TESTPOOL1
	log_must check_pool_status $TESTPOOL1 "scan" "repaired 0B"
	log_must check_pool_status $TESTPOOL1 "scan" "with 0 errors"
	log_must cmp $REF_FILE1 /$TESTPOOL1/file1
	log_must cmp $REF_FILE2 /$TESTPOOL1/file2
}

log_onexit cleanup

log_assert "A scrub requested while a resilver is needed covers the txgs " \
    "it was asked for and repairs the device"

# Keep the end of the sequential resilver from starting a scrub itself.
log_must set_tunable32 REBUILD_SCRUB_ENABLED 0

log_must dd if=/dev/urandom of=$REF_FILE1 bs=1M count=32
log_must dd if=/dev/urandom of=$REF_FILE2 bs=1M count=32

#
# 1. A scrub of all txgs.
#
create_pool
log_must zpool offline $TESTPOOL1 ${VDEVS[1]}
log_must cp $REF_FILE2 /$TESTPOOL1/file2
sync_pool $TESTPOOL1
bring_back

log_must zpool events -c
log_must zpool scrub -w $TESTPOOL1

record=$(last_scan_setup $TESTPOOL1)
log_note "$record"
typeset -i txg=$(setup_field "$record" txg)
if [[ $(setup_field "$record" func) != 1 ||
    $(setup_field "$record" mintxg) != 0 ||
    $(setup_field "$record" maxtxg) != $txg ]]; then
	log_fail "The scrub was not set up for all txgs: $record"
fi

typeset -i last=$(zpool get -Hp -o value last_scrubbed_txg $TESTPOOL1)
if (( last != txg )); then
	log_fail "last_scrubbed_txg is $last, the scrub was set up in $txg"
fi

for event in scrub_start scrub_finish; do
	typeset -i i=0
	until zpool events -H $TESTPOOL1 |
	    grep -q "sysevent\.fs\.zfs\.$event"; do
		if (( i++ == 10 )); then
			log_must zpool events $TESTPOOL1
			log_fail "No $event event for the scrub"
		fi
		sleep 1
	done
done
events=$(zpool events -H $TESTPOOL1)
log_note "$events"
if echo "$events" | grep -q "sysevent\.fs\.zfs\.resilver_start"; then
	log_fail "The scrub posted a resilver_start event"
fi

# The scrub repaired the child, so no resilver is needed.
verify_repaired
if (( $(scan_setups $TESTPOOL1 2) != 0 )); then
	log_must zpool history -i $TESTPOOL1
	log_fail "A resilver was needed after the scrub of all txgs"
fi

log_must destroy_pool $TESTPOOL1
log_must rm -f ${VDEV_PREFIX}.*

#
# 2. A scrub from the last scrubbed txg, after the child's DTL starts.
#
create_pool
log_must zpool offline $TESTPOOL1 ${VDEVS[1]}
log_must cp $REF_FILE2 /$TESTPOOL1/file2
sync_pool $TESTPOOL1
log_must zpool scrub -w $TESTPOOL1
typeset -i from=$(zpool get -Hp -o value last_scrubbed_txg $TESTPOOL1)
log_must cp $REF_FILE1 /$TESTPOOL1/file3
sync_pool $TESTPOOL1
bring_back

log_must zpool scrub -w -C $TESTPOOL1

record=$(last_scan_setup $TESTPOOL1)
log_note "$record"
typeset -i txg=$(setup_field "$record" txg)
typeset -i min=$(setup_field "$record" mintxg)
if [[ $(setup_field "$record" func) != 1 ]] || (( min >= from )) ||
    [[ $(setup_field "$record" maxtxg) != $txg ]]; then
	log_fail "The scrub was not set up from the child's DTL, before" \
	    "txg $from, up to the txg it was set up in: $record"
fi

typeset -i last=$(zpool get -Hp -o value last_scrubbed_txg $TESTPOOL1)
if (( last != txg )); then
	log_fail "last_scrubbed_txg is $last, the scrub was set up in $txg"
fi

# The scrub repaired the child, so no resilver is needed.
verify_repaired
log_must cmp $REF_FILE1 /$TESTPOOL1/file3
if (( $(scan_setups $TESTPOOL1 2) != 0 )); then
	log_must zpool history -i $TESTPOOL1
	log_fail "A resilver was needed after the scrub with -C"
fi

log_pass "A scrub requested while a resilver is needed covers the txgs " \
    "it was asked for and repairs the device"
