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
# Copyright (c) 2023 Hewlett Packard Enterprise Development LP.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/redundancy/redundancy.kshlib

#
# DESCRIPTION:
#	Verify 'zpool clear' doesn't cause concurrent resilvers
#
# STRATEGY:
#	1. Create N(10) virtual disk files.
#	2. Create draid pool based on the virtual disk files.
#	3. Fill the filesystem with directories and files.
#	4. Force-fault 2 vdevs; the first is replaced by the distributed
#	   spare with a sequential resilver.
#	5. Free the distributed spare by replacing the faulty drive.
#	6. Run zpool clear.  The second vdev's label is gone, so it stays
#	   UNAVAIL and needs no healing resilver.
#	7. As soon as the vdev is UNAVAIL, kick in the distributed spare
#	   for it with a sequential resilver, the same 'zpool replace -s'
#	   the ZED's retire agent issues.  It must not be refused because
#	   of a healing resilver that 'zpool clear' scheduled.
#	8. Verify exactly one resilver started after the clear, and that it
#	   was the sequential one.
#
# The spare is attached here rather than by the ZED, so the test is
# deterministic and also runs on FreeBSD, which has no ZED.
#

verify_runnable "global"

typeset -ir devs=10
typeset -ir nparity=1
typeset -ir ndata=8
typeset -ir dspare=1

function cleanup
{
	poolexists "$TESTPOOL" && destroy_pool "$TESTPOOL"

	for i in {0..$devs}; do
		log_must rm -f "$BASEDIR/vdev$i"
	done

	for dir in $BASEDIR; do
		if [[ -d $dir ]]; then
			log_must rm -rf $dir
		fi
	done
}

log_assert "Verify zpool clear on draid pool doesn't cause concurrent resilvers"
log_onexit cleanup

setup_test_env $TESTPOOL draid${nparity}:${ndata}d:${dspare}s $devs

log_must zpool offline -f $TESTPOOL $BASEDIR/vdev5
log_must zpool replace -s $TESTPOOL $BASEDIR/vdev5 draid1-0-0
log_must zpool wait -t resilver $TESTPOOL
log_must check_hotspare_state $TESTPOOL draid1-0-0 "INUSE"
log_must zpool offline -f $TESTPOOL $BASEDIR/vdev6

log_must zpool labelclear -f $BASEDIR/vdev5
log_must zpool labelclear -f $BASEDIR/vdev6

log_must zpool replace -w $TESTPOOL $BASEDIR/vdev5
log_must wait_hotspare_state $TESTPOOL draid1-0-0 "AVAIL"
sync_pool $TESTPOOL

#
# Kick in the spare the way the ZED does: as soon as 'zpool clear' leaves
# vdev6 UNAVAIL, while the clear may still hold the pool.  A healing
# resilver that the clear scheduled by mistake makes this replace fail
# with "currently resilvering".  Only this window shows it: the async
# thread drops an unneeded resilver request soon after the clear.
#
function replace_when_unavail
{
	typeset -i deadline=$((SECONDS + 120))

	while ! zpool status -P $TESTPOOL | \
	    grep -q "$BASEDIR/vdev6 *UNAVAIL"; do
		((SECONDS > deadline)) && return 2
	done
	zpool replace -s $TESTPOOL $BASEDIR/vdev6 draid1-0-0
}

log_must zpool events -c
replace_when_unavail > $TEST_BASE_DIR/replace.$$ 2>&1 &
typeset replace_pid=$!
log_must zpool clear $TESTPOOL
wait $replace_pid
typeset -i replace_rc=$?
log_note "zpool replace -s vdev6 draid1-0-0 (rc $replace_rc):" \
    "$(cat $TEST_BASE_DIR/replace.$$)"
rm -f $TEST_BASE_DIR/replace.$$
(( replace_rc == 2 )) && log_fail "vdev6 did not become UNAVAIL"
(( replace_rc != 0 )) && \
    log_fail "zpool clear scheduled a resilver; the spare was refused"
log_must check_vdev_state $TESTPOOL $BASEDIR/vdev6 "UNAVAIL"
log_must zpool wait -t resilver $TESTPOOL
log_must zpool wait -t scrub $TESTPOOL
log_must check_hotspare_state $TESTPOOL draid1-0-0 "INUSE"
log_must check_vdev_state $TESTPOOL draid1-0-0 "ONLINE"

log_must eval "zpool events -v $TESTPOOL > $TEST_BASE_DIR/events.$$"
typeset types=$(awk '/class = "sysevent.fs.zfs.resilver_start"/ {s = 1}
    s && /resilver_type = / {print $3; s = 0}' $TEST_BASE_DIR/events.$$)
rm -f $TEST_BASE_DIR/events.$$
log_note "resilver_start types after zpool clear: $(echo $types)"
if [[ "$(echo $types)" != '"sequential"' ]]; then
	log_fail "expected one sequential resilver, got: $(echo $types)"
fi

log_must verify_pool $TESTPOOL
log_pass "zpool clear on draid pool doesn't cause concurrent resilvers"
