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
#	'zinject -n POINT -A pause' blocks each thread that reaches the
#	point until the handler is cleared, and 'zinject -w' lets a test
#	wait until a thread is there.
#
# STRATEGY:
#	1. Create a pool on a file and export it.
#	2. Add a pause handler at spa_load:vdev-metadata and start an
#	   import in the background.
#	3. Wait for the import to reach the point (wait_inject_point), and
#	   check that it stays blocked there, counted once.
#	4. Clear the handler, and check that the import completes and the
#	   pool is usable.
#	5. Export the pool and add a pause bounded by -D.  Check that the
#	   import goes on by itself once the bound has passed, and that the
#	   handler stays, counting the pause that ran out as an injection.
#	6. Check that -A pause is rejected without -n, and with -e, and that
#	   its bound must be a positive number of milliseconds.
#

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"
verify_inject_points

typeset VDEV=$TEST_BASE_DIR/zinject_point_pause.dat
typeset POOL=zinject_point_pause
typeset POINT=spa_load:vdev-metadata
typeset -i pid=0

function cleanup
{
	zinject -c all
	((pid != 0)) && wait $pid
	poolexists $POOL || zpool import -d $TEST_BASE_DIR $POOL
	destroy_pool $POOL
	rm -f $VDEV
}

log_onexit cleanup

log_assert "zinject -n -A pause holds a thread at an injection point"

log_must truncate -s $MINVDEVSIZE $VDEV
log_must zpool create $POOL $VDEV
log_must zpool export $POOL

typeset id=$(zinject -q -n $POINT -A pause $POOL)
log_must test -n "$id"
log_must test "$(inject_point_field $id ACTION)" = "pause"

zpool import -d $TEST_BASE_DIR $POOL &
pid=$!
wait_inject_point $id 1 60 || log_fail "the import did not reach $POINT"

#
# The paused import is the pool's load thread, so anything that looks the
# pool up (such as zpool list) would wait for it; don't run that until it
# is released.
#
sleep 3
kill -0 $pid || log_fail "the import did not stay paused at $POINT"
log_must test "$(inject_point_field $id MATCH)" = "1"
log_must test "$(inject_point_field $id INJECT)" = "1"

log_must zinject -c $id
wait $pid
typeset -i status=$?
pid=0
((status == 0)) || log_fail "the import failed after the pause: $status"
log_must poolexists $POOL
log_must zpool sync $POOL

#
# A pause bounded by -D ends by itself, and its handler stays.
#
typeset -i bound=3
log_must zpool export $POOL
id=$(zinject -q -n $POINT -A pause -D $((bound * 1000)) $POOL)
log_must test -n "$id"
log_must test "$(inject_point_field $id ACTION)" = "pause<=$((bound * 1000))ms"

typeset -i start=$SECONDS
zpool import -d $TEST_BASE_DIR $POOL &
pid=$!
wait_inject_point $id 1 60 || log_fail "the import did not reach $POINT"
typeset -i deadline=$((SECONDS + 60))
while kill -0 $pid 2>/dev/null && ((SECONDS < deadline)); do
	sleep 0.5
done
kill -0 $pid 2>/dev/null && log_fail "the bounded pause did not end by itself"
wait $pid
status=$?
pid=0
((status == 0)) ||
    log_fail "the import failed after the bounded pause: $status"
((SECONDS - start >= bound)) ||
    log_fail "the import was paused for less than ${bound}s"
log_must poolexists $POOL
log_must test "$(inject_point_field $id MATCH)" = "1"
log_must test "$(inject_point_field $id INJECT)" = "2"
log_must zinject -c $id

log_mustnot zinject -A pause $POOL
log_mustnot zinject -A pause -D 10 $POOL
log_mustnot zinject -n $POINT -A pause -e io $POOL
log_mustnot zinject -n $POINT -A pause -D 10 -e io $POOL
log_mustnot zinject -n $POINT -A pause -D 0 $POOL
log_mustnot zinject -n $POINT -A bogus $POOL
[[ "$(zinject)" == "No handlers registered."* ]] ||
    log_fail "a rejected handler was registered"

log_pass "zinject -n -A pause holds a thread at an injection point"
