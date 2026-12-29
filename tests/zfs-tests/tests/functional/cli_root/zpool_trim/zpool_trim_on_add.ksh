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
. $STF_SUITE/tests/functional/cli_root/zpool_trim/zpool_trim.kshlib

#
# DESCRIPTION:
#	The free space of leaf vdevs added by pool creation, 'zpool add',
#	'zpool attach' and 'zpool replace' is trimmed in the background,
#	unless zfs_trim_on_add is disabled.  Existing leaves are left alone.
#
# STRATEGY:
#	1. Create a mirror pool and verify that both leaves get trimmed.
#	2. Add a mirror and verify that only its leaves get trimmed.
#	3. Attach a leaf and verify that it gets trimmed.
#	4. Create a raidz pool with zfs_trim_on_add disabled and verify
#	   that its leaves are not trimmed.
#	5. Replace a leaf with zfs_trim_on_add enabled and verify that only
#	   the new leaf gets trimmed.
#

function cleanup
{
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	[[ -d "$TESTDIR" ]] && rm -rf "$TESTDIR"
	log_must set_tunable32 TRIM_ON_ADD $trim_on_add
}

#
# Verify that each given leaf has completed a TRIM started at the given
# time, or was trimmed at all if no time is given.
#
function check_trimmed # time disk...
{
	typeset time=$1
	shift

	for disk in "$@"; do
		typeset line="$(trim_prog_line $TESTPOOL $disk)"
		[[ "$line" == *"100% trimmed, completed"* ]] || \
		    log_fail "$disk not trimmed: $line"
		[[ -z "$time" || "$line" == *"$time"* ]] || \
		    log_fail "$disk trimmed again: $line"
	done
}

function check_untrimmed # disk...
{
	for disk in "$@"; do
		zpool status -t $TESTPOOL | grep "$disk " | grep -q untrimmed || \
		    log_fail "$disk trimmed: $(zpool status -t $TESTPOOL | \
		    grep "$disk ")"
	done
}

function trim_time # disk
{
	trim_prog_line $TESTPOOL $1 | sed 's/.*ed at \(.*\)).*/\1/g'
}

typeset trim_on_add=$(get_tunable TRIM_ON_ADD)
log_onexit cleanup

log_must mkdir "$TESTDIR"
for i in {1..8}; do
	log_must truncate -s $MINVDEVSIZE "$TESTDIR/dev$i"
done
DEV=$TESTDIR/dev

log_must set_tunable32 TRIM_ON_ADD 1
log_must zpool create -f $TESTPOOL mirror ${DEV}1 ${DEV}2
log_must zpool wait -t trim $TESTPOOL
check_trimmed "" ${DEV}1 ${DEV}2
typeset time1=$(trim_time ${DEV}1)
typeset time2=$(trim_time ${DEV}2)

log_must zpool add -f $TESTPOOL mirror ${DEV}3 ${DEV}4
log_must zpool wait -t trim $TESTPOOL
check_trimmed "" ${DEV}3 ${DEV}4
check_trimmed "$time1" ${DEV}1
check_trimmed "$time2" ${DEV}2

log_must zpool attach -w $TESTPOOL ${DEV}1 ${DEV}5
log_must zpool wait -t trim $TESTPOOL
check_trimmed "" ${DEV}5
check_trimmed "$time1" ${DEV}1
check_trimmed "$time2" ${DEV}2

log_must zpool destroy $TESTPOOL

log_must set_tunable32 TRIM_ON_ADD 0
log_must zpool create -f $TESTPOOL raidz1 ${DEV}1 ${DEV}2 ${DEV}3
check_untrimmed ${DEV}1 ${DEV}2 ${DEV}3

log_must set_tunable32 TRIM_ON_ADD 1
log_must zpool replace -w $TESTPOOL ${DEV}2 ${DEV}6
log_must zpool wait -t trim $TESTPOOL
check_trimmed "" ${DEV}6
check_untrimmed ${DEV}1 ${DEV}3

log_pass "New leaf vdevs are trimmed as expected"
