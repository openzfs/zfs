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
#	'zinject -w STATE' waits until an injection event occurs: with
#	'-W MSECS' for at most that long, and without '-W' for as long as
#	it takes.
#
# STRATEGY:
#	1. Create a pool on a file and get a state with 'zinject -w 0'.
#	2. Check that 'zinject -w STATE -W 2000' with no event times out
#	   after about 2 seconds with "wait timeout".
#	3. Start 'zinject -w STATE' without -W, and check that it is still
#	   waiting after 5 seconds.
#	4. Add a handler, and check that the wait then returns a newer
#	   state.
#	5. Check that a wait on the old state returns at once, since an
#	   event occurred after it.
#

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"

typeset VDEV=$TEST_BASE_DIR/zinject_wait.dat
typeset POOL=zinject_wait
typeset OUT=$TEST_BASE_DIR/zinject_wait.out
typeset -i pid=0

function cleanup
{
	((pid != 0)) && kill $pid && wait $pid
	zinject -c all
	destroy_pool $POOL
	rm -f $VDEV $OUT
}

log_onexit cleanup

log_assert "zinject -w waits until an injection event, with or without -W"

log_must truncate -s $MINVDEVSIZE $VDEV
log_must zpool create $POOL $VDEV

typeset state=$(zinject -w 0)
[[ $state == +([0-9]) ]] || log_fail "zinject -w 0 printed '$state'"

typeset -i start=$SECONDS
typeset out
out=$(zinject -w $state -W 2000)
typeset -i status=$?
((status != 0)) || log_fail "zinject -w -W 2000 succeeded with no event"
[[ $out == "wait timeout" ]] ||
    log_fail "zinject -w -W 2000 printed '$out', not 'wait timeout'"
((SECONDS - start >= 1)) ||
    log_fail "zinject -w -W 2000 timed out after less than a second"

zinject -w $state >$OUT 2>&1 &
pid=$!
sleep 5
kill -0 $pid 2>/dev/null ||
    log_fail "zinject -w without -W returned with no event: $(<$OUT)"

log_must zinject -d $VDEV -e io -T read $POOL
typeset -i deadline=$((SECONDS + 30))
while kill -0 $pid 2>/dev/null && ((SECONDS < deadline)); do
	sleep 0.5
done
kill -0 $pid 2>/dev/null && log_fail "zinject -w did not return on an event"
wait $pid
status=$?
pid=0
out=$(<$OUT)
((status == 0)) || log_fail "zinject -w failed after an event: $out"
[[ $out == +([0-9]) ]] && ((out > state)) ||
    log_fail "zinject -w printed '$out' after an event, not a state > $state"

out=$(timeout 10 zinject -w $state)
status=$?
((status == 0)) && [[ $out == +([0-9]) ]] ||
    log_fail "a wait on a state before the event did not return at once"

log_pass "zinject -w waits until an injection event, with or without -W"
