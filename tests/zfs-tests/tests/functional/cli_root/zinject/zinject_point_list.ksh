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
#	'zinject' lists and clears its handlers while an import is paused
#	at spa_load:trusted-config, spa_load:checkpoint or
#	spa_load:uberblock, points that an import reaches holding the
#	namespace lock, and 'zpool list' waits for such an import, as
#	zinject.8 says.  Clearing a handler bound to another pool, which
#	drops a reference on that pool, doesn't wait either.
#
# STRATEGY:
#	1. Create a pool on a file and export it, and create a second
#	   pool that stays imported.
#	2. For each point, add a pause handler there and start an import
#	   in the background; for spa_load:checkpoint and
#	   spa_load:uberblock, take a checkpoint first and rewind to it.
#	3. List the handlers until the listing shows that the import has
#	   reached the point.  Each listing must finish within 10 seconds.
#	4. Check that the import stays paused there, counted once, and
#	   that 'zpool list' is still waiting after 3 seconds.
#	5. Clear a delay handler bound to the second pool, added before the
#	   pause handler, and check that it is cleared within 10 seconds.
#	6. Clear the handler, and check that the import and 'zpool list'
#	   both succeed and the pool is usable.
#

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"
verify_inject_points

typeset VDEV=$TEST_BASE_DIR/zinject_point_list.dat
typeset POOL=zinject_point_list
typeset VDEV2=$TEST_BASE_DIR/zinject_point_list2.dat
typeset POOL2=zinject_point_list2
typeset LISTING=$TEST_BASE_DIR/zinject_point_list.out
typeset POINT=""
typeset id=""

#
# Clear the handler by its ID first: 'zinject -c all' lists the handlers
# to find them, and a listing that waits for the paused import would
# never return.  Clearing it lets every waiting command finish.
#
function cleanup
{
	[[ -n $id ]] && zinject -c $id
	wait
	zinject -c all
	poolexists $POOL || zpool import -d $TEST_BASE_DIR $POOL
	destroy_pool $POOL
	destroy_pool $POOL2
	rm -f $VDEV $VDEV2 $LISTING
}

#
# Set INJECTIONS to how many times handler $1 has acted, from a listing
# that must finish within 10 seconds.  A listing that waits for a lock
# can't be interrupted, so it runs in the background and is left to
# cleanup.
#
typeset INJECTIONS
function count_injections # id
{
	typeset -i lpid deadline=$((SECONDS + 10))

	zinject > $LISTING &
	lpid=$!
	while kill -0 $lpid 2>/dev/null && ((SECONDS < deadline)); do
		sleep 0.1
	done
	kill -0 $lpid 2>/dev/null &&
	    log_fail "zinject blocked while the import was paused at $POINT"
	wait $lpid
	INJECTIONS=$(awk -v id=$1 '
	    $1 == "ID" && $3 == "POINT" {
		for (i = 1; i <= NF; i++)
			col[$i] = i
		t = 1
		next
	    }
	    /^$/ { t = 0 }
	    t && $1 == id { print $col["INJECT"] }' $LISTING)
}

#
# Pause an import (zpool import $2...) at point $1 and check it as above.
#
function pause_import # point import-args...
{
	typeset -i pid lpid cpid status deadline
	typeset bid

	POINT=$1
	shift
	bid=$(zinject -q -d $VDEV2 -T write -D 1:1 $POOL2)
	log_must test -n "$bid"
	id=$(zinject -q -n $POINT -A pause $POOL)
	log_must test -n "$id"

	zpool import "$@" -d $TEST_BASE_DIR $POOL &
	pid=$!

	deadline=$((SECONDS + 60))
	while :; do
		count_injections $id
		[[ $INJECTIONS == 1 ]] && break
		((SECONDS < deadline)) ||
		    log_fail "the import did not reach $POINT"
		sleep 0.5
	done

	sleep 3
	kill -0 $pid || log_fail "the import did not stay paused at $POINT"
	count_injections $id
	[[ $INJECTIONS == 1 ]] ||
	    log_fail "the pause at $POINT was not counted once"

	#
	# The paused import holds the namespace lock, so a command that
	# looks up pools waits for it.  It can't be interrupted while it
	# waits for the lock, so leave it to finish after the pause.
	#
	zpool list > /dev/null &
	lpid=$!
	sleep 3
	kill -0 $lpid ||
	    log_fail "zpool list did not wait for the import paused at $POINT"

	#
	# Clearing a handler drops its reference on the pool it is bound
	# to without the namespace lock, so it doesn't wait for the import.
	#
	zinject -c $bid > /dev/null &
	cpid=$!
	deadline=$((SECONDS + 10))
	while kill -0 $cpid 2>/dev/null && ((SECONDS < deadline)); do
		sleep 0.1
	done
	kill -0 $cpid 2>/dev/null && log_fail "clearing a handler bound" \
	    "to $POOL2 waited for the import paused at $POINT"
	wait $cpid || log_fail "clearing the handler bound to $POOL2 failed"

	log_must zinject -c $id
	id=""
	wait $pid
	status=$?
	((status == 0)) ||
	    log_fail "the import failed after the pause at $POINT: $status"
	wait $lpid || log_fail "zpool list failed after the pause at $POINT"
	log_must poolexists $POOL
	log_must zpool sync $POOL
}

log_onexit cleanup

log_assert "zinject lists handlers while an import holds the namespace lock"

log_must truncate -s $MINVDEVSIZE $VDEV
log_must zpool create $POOL $VDEV
log_must zpool export $POOL
log_must truncate -s $MINVDEVSIZE $VDEV2
log_must zpool create $POOL2 $VDEV2

pause_import spa_load:trusted-config

for point in spa_load:checkpoint spa_load:uberblock; do
	log_must zpool checkpoint $POOL
	log_must zpool export $POOL
	pause_import $point --rewind-to-checkpoint
done

log_pass "zinject lists handlers while an import holds the namespace lock"
