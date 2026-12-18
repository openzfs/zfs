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
. $STF_SUITE/tests/functional/l2arc/l2arc.cfg

#
# DESCRIPTION:
#	A cache device that is offline or faulted can be removed, and its
#	pool exported, while the feed thread of the device keeps waiting
#	for it to come back.  The device is written to again once it is
#	added back, or cleared after the pool is imported.
#
# STRATEGY:
#	1. Create a pool with a cache device, create random files in it
#		and random read them, and verify that L2ARC writes happen.
#	2. Offline the cache device and wait long enough for its feed
#		thread to see it, then remove it in the background, and fail
#		if it does not return within 60 seconds.
#	3. Add the cache device back, rewrite the files and random read
#		them, and verify that L2ARC writes happen within 60 seconds.
#	4. Repeat 2 and 3 with zpool offline -f.
#	5. Fault the cache device, wait as in 2, and export the pool in
#		the background, with the same limit.  Import the pool, clear
#		the cache device and verify as in 3.
#

verify_runnable "global"

command -v fio > /dev/null || log_unsupported "fio missing"

log_assert "A dead cache device can be removed and its pool exported."

# Set once a command has not returned: the pool must not be touched then.
typeset hung=""

function cleanup
{
	if [[ -n "$hung" ]]; then
		log_note "Leaving $TESTPOOL alone: $hung did not return"
	elif poolexists $TESTPOOL ; then
		destroy_pool $TESTPOOL
	fi

	log_must set_tunable32 L2ARC_NOPREFETCH $noprefetch
}
log_onexit cleanup

#
# Bytes written to the cache device of this pool.  The L2ARC kstats are
# global, so the feed of another pool's cache device would advance them.
#
function cache_write_bytes
{
	get_vdev_prop write_bytes $TESTPOOL $VDEV_CACHE
}

#
# Wait at most 60 seconds for more than 1 MiB to be written to the cache
# device after $1 bytes.  The margin is for its header, which an L2ARC
# rebuild can write when the device comes back, without the feed thread.
#
function wait_l2arc_writes # bytes
{
	typeset -i target=$(( $1 + 1024 * 1024 ))
	typeset -i tries=0
	while (( $(cache_write_bytes) <= target && tries < 60 )); do
		sleep 1
		(( tries += 1 ))
	done
	(( $(cache_write_bytes) > target ))
}

#
# Rewrite the files, so that their blocks are new buffers, not yet in the
# L2ARC, random read them, and verify that the cache device is written to.
#
function verify_l2arc_writes # when
{
	typeset written=$(cache_write_bytes)

	log_must fio $FIO_SCRIPTS/mkfiles.fio
	log_must fio $FIO_SCRIPTS/random_reads.fio

	wait_l2arc_writes $written || log_fail "Nothing was written to" \
	    "the cache device within 60 seconds $1."
	log_note "$1: write_bytes $written -> $(cache_write_bytes)"
}

#
# Run a command in the background and wait for it for at most 60 seconds.
# A command that does not return then waits in the kernel, where it cannot
# be killed: show where, along with the L2ARC feed threads, and fail.
#
function must_return
{
	typeset -i pid secs=0 limit=60
	typeset p

	log_note "Running in the background: $*"
	"$@" &
	pid=$!
	while kill -0 $pid 2>/dev/null; do
		if (( secs++ == limit )); then
			hung="$*"
			if is_linux; then
				for p in $pid $(pgrep '^l2arc_'); do
					log_note "$(ps -o comm=,wchan= -p $p)"
					cat /proc/$p/stack
				done
			fi
			log_fail "$* did not return in $limit seconds"
		fi
		sleep 1
	done
	wait $pid || log_fail "$* failed"
	log_note "$* returned after about $secs seconds"
}

#
# Take the cache device down, then wait for its feed thread to see it:
# the thread checks its device at least once a second.
#
function kill_cache # offline | fault
{
	if [[ $1 == offline ]]; then
		log_must zpool offline $TESTPOOL $VDEV_CACHE
		log_must check_state $TESTPOOL $VDEV_CACHE "OFFLINE"
	else
		log_must zpool offline -f $TESTPOOL $VDEV_CACHE
		log_must check_state $TESTPOOL $VDEV_CACHE "FAULTED"
	fi
	log_must sleep 2
}

# L2ARC_NOPREFETCH is set to 0 to let L2ARC handle prefetches
typeset noprefetch=$(get_tunable L2ARC_NOPREFETCH)
log_must set_tunable32 L2ARC_NOPREFETCH 0

# Small enough that the files can be rewritten in place in the 1 GiB pool.
typeset fill_mb=200
typeset cache_sz=$(( 1.4 * $fill_mb ))
export FILE_SIZE=$(( floor($fill_mb / $NUMJOBS) ))M
# Short reads are enough, as the test then waits for the writes.
export RUNTIME=2

log_must truncate -s ${cache_sz}M $VDEV_CACHE

log_must zpool create -f $TESTPOOL $VDEV cache $VDEV_CACHE
verify_l2arc_writes "after zpool create"

for state in offline fault; do
	kill_cache $state
	must_return zpool remove $TESTPOOL $VDEV_CACHE
	zpool status -P $TESTPOOL | grep -qF $VDEV_CACHE && \
	    log_fail "$VDEV_CACHE is still in $TESTPOOL after zpool remove"

	log_must zpool add $TESTPOOL cache $VDEV_CACHE
	log_must check_state $TESTPOOL $VDEV_CACHE "ONLINE"
	verify_l2arc_writes "after zpool remove of a $state cache device"
done

kill_cache fault
must_return zpool export $TESTPOOL
log_must zpool import -d $VDIR $TESTPOOL
log_note "After the import: $(zpool status -P $TESTPOOL | grep -F $VDEV_CACHE)"
log_must zpool clear $TESTPOOL $VDEV_CACHE
log_must check_state $TESTPOOL $VDEV_CACHE "ONLINE"
verify_l2arc_writes "after zpool export with a faulted cache device"

log_must zpool destroy -f $TESTPOOL

log_pass "A dead cache device can be removed and its pool exported."
