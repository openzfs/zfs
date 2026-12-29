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
#	A scrub set up while a device still needs a healing resilver that
#	has not started reads the copies the device is known to lack, from a
#	mirror, or from a spare vdev under raidz or dRAID, which compares the
#	copies of its children.  It must repair them without reporting a
#	checksum error, as nothing is damaged.
#
#	Under dRAID, the copies a distributed spare holds on the device are
#	such copies: when a second device is rebuilt onto a second
#	distributed spare while the first device is out, the columns of the
#	second spare that map to the first device are written through the
#	first spare's spare vdev, to the first spare only.
#
#	Bringing a device back requests its resilver asynchronously, so a
#	scrub requested right after "zpool online" or "zpool clear" can be
#	set up first.  To make that deterministic, the device is brought
#	back while a sequential resilver of another top-level vdev is held
#	with zfs_scan_suspend_progress: the healing resilver request is then
#	dropped, and the scrub that follows the sequential resilver is set
#	up while the device still lacks data.
#
# STRATEGY:
#	For a mirror, a raidz whose device is replaced by a hot spare, a
#	dRAID whose device is replaced by a distributed spare, and a raidz
#	being expanded whose device is replaced by a hot spare:
#	1. Create a pool of that top-level vdev and of a second mirror,
#	   and write a file.  For dRAID, also write enough data that the
#	   second distributed spare has columns on the device of step 2.
#	   For the expanding raidz, then attach a device to it and hold the
#	   expansion at its start, so that the blocks of the file are read
#	   with one aggregated I/O per child.
#	2. Take a device of the first top-level vdev out (offline it, and
#	   replace it with the spare if any), and write a second file,
#	   which that device lacks.  For dRAID, then also fault a second
#	   device and rebuild it onto the second distributed spare.
#	3. Start a sequential resilver of the second mirror and hold it.
#	4. Bring the device back with "zpool online" or "zpool clear".
#	5. Let the sequential resilver finish, and verify that the scan
#	   that follows it is a scrub, not a healing resilver.
#	6. Wait for that scrub.
#	7. Verify that the scrub repaired the device without reporting a
#	   checksum error, and that a following scrub repairs nothing.  For
#	   the expanding raidz, detach the hot spare and let the expansion
#	   complete first.
#

verify_runnable "global"

typeset VDEV_PREFIX="$TEST_BASE_DIR/zpool_scrub_pending_resilver.vdev"
typeset REF_FILE1="$TEST_BASE_DIR/zpool_scrub_pending_resilver.ref1"
typeset REF_FILE2="$TEST_BASE_DIR/zpool_scrub_pending_resilver.ref2"
typeset DSPARE="draid2-0-0"
typeset ORIG_SCAN_SUSPEND_PROGRESS=$(get_tunable SCAN_SUSPEND_PROGRESS)
typeset ORIG_REBUILD_SCRUB_ENABLED=$(get_tunable REBUILD_SCRUB_ENABLED)
typeset ORIG_SCRUB_AFTER_EXPAND=$(get_tunable SCRUB_AFTER_EXPAND)
typeset ORIG_MAX_REFLOW_BYTES=$(get_tunable RAIDZ_EXPAND_MAX_REFLOW_BYTES)
set -A VDEVS

function cleanup
{
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS \
	    $ORIG_SCAN_SUSPEND_PROGRESS
	log_must set_tunable32 REBUILD_SCRUB_ENABLED \
	    $ORIG_REBUILD_SCRUB_ENABLED
	log_must set_tunable32 SCRUB_AFTER_EXPAND $ORIG_SCRUB_AFTER_EXPAND
	log_must set_tunable64 RAIDZ_EXPAND_MAX_REFLOW_BYTES \
	    $ORIG_MAX_REFLOW_BYTES
	poolexists $TESTPOOL1 && destroy_pool $TESTPOOL1
	rm -f $REF_FILE1 $REF_FILE2 ${VDEV_PREFIX}.*
}

#
# Print the sum of the checksum errors of all vdevs of the pool.
#
function pool_cksum_errors # pool
{
	zpool status -p $1 | awk '
	    !NF { isvdev = 0 }
	    isvdev { errors += $5 }
	    /CKSUM$/ { isvdev = 1 }
	    END { print errors + 0 }'
}

log_onexit cleanup

log_assert "A scrub requested while a resilver is pending repairs the " \
    "stale copies without reporting checksum errors"

# Until step 5, keep the end of a sequential resilver from starting a
# scrub itself, and keep the end of an expansion from starting one.
log_must set_tunable32 REBUILD_SCRUB_ENABLED 0
log_must set_tunable32 SCRUB_AFTER_EXPAND 0

log_must dd if=/dev/urandom of=$REF_FILE1 bs=1M count=32
log_must dd if=/dev/urandom of=$REF_FILE2 bs=1M count=32

for layout in "mirror" "raidz" "draid" "raidz-expanding"; do
	log_note "Testing a $layout top-level vdev"

	typeset -i i=0
	while (( i < 10 )); do
		VDEVS[$i]="${VDEV_PREFIX}.$i"
		log_must truncate -s $((2 * MINVDEVSIZE)) ${VDEVS[$i]}
		(( i += 1 ))
	done

	# 1. The device to bring back is in the first top-level vdev, and
	#    the sequential resilver is held on the second one.
	stale=${VDEVS[0]}
	hold=${VDEVS[7]}
	if [[ $layout == "mirror" ]]; then
		log_must zpool create -O compression=off $TESTPOOL1 \
		    mirror ${VDEVS[0]} ${VDEVS[1]} \
		    mirror ${VDEVS[7]} ${VDEVS[8]}
	elif [[ $layout == "raidz" ]]; then
		log_must zpool create -f -O compression=off $TESTPOOL1 \
		    raidz1 ${VDEVS[0]} ${VDEVS[1]} ${VDEVS[2]} ${VDEVS[3]} \
		    mirror ${VDEVS[7]} ${VDEVS[8]} spare ${VDEVS[4]}
	elif [[ $layout == "raidz-expanding" ]]; then
		log_must zpool create -f -O compression=off $TESTPOOL1 \
		    raidz1 ${VDEVS[0]} ${VDEVS[1]} ${VDEVS[2]} \
		    mirror ${VDEVS[7]} ${VDEVS[8]} spare ${VDEVS[4]}
	else
		log_must zpool create -f -O compression=off $TESTPOOL1 \
		    draid2:3d:7c:2s ${VDEVS[0]} ${VDEVS[1]} ${VDEVS[2]} \
		    ${VDEVS[3]} ${VDEVS[4]} ${VDEVS[5]} ${VDEVS[6]} \
		    mirror ${VDEVS[7]} ${VDEVS[8]}
		log_must dd if=/dev/urandom of=/$TESTPOOL1/fill bs=1M count=576
	fi
	log_must cp $REF_FILE1 /$TESTPOOL1/file1
	sync_pool $TESTPOOL1
	if [[ $layout == "raidz-expanding" ]]; then
		log_must set_tunable64 RAIDZ_EXPAND_MAX_REFLOW_BYTES 1
		log_must zpool attach $TESTPOOL1 raidz1-0 ${VDEVS[3]}
		wait_raidz_expand_paused $TESTPOOL1
	fi

	# 2. The device lacks the second file.
	if [[ $layout == "mirror" ]]; then
		log_must zpool offline $TESTPOOL1 $stale
	elif [[ $layout == "raidz" || $layout == "raidz-expanding" ]]; then
		log_must zpool offline $TESTPOOL1 $stale
		log_must zpool replace -w $TESTPOOL1 $stale ${VDEVS[4]}
		log_must check_hotspare_state $TESTPOOL1 ${VDEVS[4]} "INUSE"
	else
		log_must zpool offline -f $TESTPOOL1 $stale
		log_must zpool replace -s -w $TESTPOOL1 $stale $DSPARE
		log_must check_hotspare_state $TESTPOOL1 $DSPARE "INUSE"
	fi
	log_must cp $REF_FILE2 /$TESTPOOL1/file2
	sync_pool $TESTPOOL1
	if [[ $layout == "draid" ]]; then
		log_must zpool offline -f $TESTPOOL1 ${VDEVS[1]}
		log_must zpool replace -s -w $TESTPOOL1 ${VDEVS[1]} draid2-0-1
		log_must zpool detach $TESTPOOL1 ${VDEVS[1]}
		log_must check_hotspare_state $TESTPOOL1 draid2-0-1 "INUSE"
	fi

	# 3. Hold a sequential resilver of the second mirror.
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 1
	log_must zpool attach -s $TESTPOOL1 $hold ${VDEVS[9]}
	log_must is_pool_resilvering $TESTPOOL1
	typeset -i setups=$(zpool history -i $TESTPOOL1 | grep -c "scan setup")

	#
	# 4. Bring the device back.  Its healing resilver is requested
	#    asynchronously, and dropped while the sequential resilver is
	#    active.  Give the request time to be processed.
	#
	if [[ $layout == "draid" ]]; then
		log_must zpool clear $TESTPOOL1 $stale
	else
		log_must zpool online $TESTPOOL1 $stale
	fi
	log_must check_vdev_state $TESTPOOL1 $stale "ONLINE"
	sync_pool $TESTPOOL1
	sleep 2

	#
	# 5. Let the sequential resilver finish.  The scrub it sets up when
	#    it completes is the one under test.
	#
	log_must set_tunable32 REBUILD_SCRUB_ENABLED 1
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
	log_must zpool wait -t resilver $TESTPOOL1
	typeset -i n=0
	while (( $(zpool history -i $TESTPOOL1 | grep -c "scan setup") ==
	    setups )); do
		if (( ++n > 30 )); then
			log_must zpool history -i $TESTPOOL1
			log_fail "No scan followed the sequential resilver"
		fi
		sleep 1
	done
	if zpool history -i $TESTPOOL1 | grep "scan setup" |
	    tail -n +$((setups + 1)) | grep -qv "func=1"; then
		log_must zpool history -i $TESTPOOL1
		log_fail "A healing resilver started instead of the scrub"
	fi

	# 6. Wait for the scrub.
	log_must zpool wait -t scrub $TESTPOOL1
	if [[ $layout == "draid" ]]; then
		log_must wait_hotspare_state $TESTPOOL1 $DSPARE "AVAIL" 60
	fi

	# 7. Nothing is damaged, so nothing may be reported as damaged.
	typeset -i cksum=$(pool_cksum_errors $TESTPOOL1)
	if (( cksum != 0 )); then
		log_must zpool status -v $TESTPOOL1
		log_fail "$layout: $cksum checksum errors reported by the scrub"
	fi
	log_must check_pool_status $TESTPOOL1 "scan" "scrub repaired"
	log_mustnot check_pool_status $TESTPOOL1 "scan" "repaired 0B"

	# The scrub repaired the device: a full scrub finds nothing.
	if [[ $layout == "raidz-expanding" ]]; then
		log_must zpool detach $TESTPOOL1 ${VDEVS[4]}
		log_must set_tunable64 RAIDZ_EXPAND_MAX_REFLOW_BYTES 0
		log_must zpool wait -t raidz_expand $TESTPOOL1
	fi
	log_must zpool scrub -w $TESTPOOL1
	log_must check_pool_status $TESTPOOL1 "scan" "repaired 0B"
	log_must check_pool_status $TESTPOOL1 "scan" "with 0 errors"
	typeset -i cksum=$(pool_cksum_errors $TESTPOOL1)
	if (( cksum != 0 )); then
		log_must zpool status -v $TESTPOOL1
		log_fail "$layout: $cksum checksum errors found by a full scrub"
	fi
	log_must cmp $REF_FILE1 /$TESTPOOL1/file1
	log_must cmp $REF_FILE2 /$TESTPOOL1/file2

	log_must set_tunable32 REBUILD_SCRUB_ENABLED 0
	log_must destroy_pool $TESTPOOL1
	log_must rm -f ${VDEV_PREFIX}.*
done

log_pass "A scrub requested while a resilver is pending repairs the " \
    "stale copies without reporting checksum errors"
