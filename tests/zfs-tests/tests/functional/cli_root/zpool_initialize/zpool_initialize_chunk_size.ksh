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
. $STF_SUITE/tests/functional/cli_root/zpool_initialize/zpool_initialize.kshlib

#
# DESCRIPTION:
# Initializing bounds, aligns, and snapshots the initialize chunk size.
#
# STRATEGY:
# 1. Start initializing with zero, a sub-sector value, a greater-than-16 MiB
#    value, and sector-unaligned values below and above the sector size.
#    Verify that initializing reports no errors and writes whole sectors.
# 2. Start with a sector-sized chunk, change the tunable while initializing,
#    and suspend the operation.
# 3. Change the tunable while suspended, resume, change it again while active,
#    and verify the same.
# 4. Attach a second disk to a pool with ashift=12, and initialize the new
#    leaf, whose own ashift can be smaller, with a 512-byte chunk size.
#    Verify that it writes no less than a top-level sector at a time.
#

DISK1="$(echo $DISKS | cut -d' ' -f1)"
DISK2="$(echo $DISKS | cut -d' ' -f2)"

function cleanup
{
	zinject -c all
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	restore_tunable INITIALIZE_CHUNK_SIZE
}
log_onexit cleanup

log_must save_tunable INITIALIZE_CHUNK_SIZE

max_chunk_sz=$((16 * 1024 * 1024))
sector_sz=4096

#
# Initializing must report no write errors and must have written only whole
# sectors.
#
function verify_initialize_healthy
{
	typeset errors bytes

	errors=$(initialize_stat $TESTPOOL $DISK1 init_errors) || \
	    log_fail "Could not read initializing errors"
	bytes=$(initialize_stat $TESTPOOL $DISK1 initialized) || \
	    log_fail "Could not read initialized bytes"
	(( errors == 0 )) || log_fail "Initializing reported $errors errors"
	(( bytes % sector_sz == 0 )) || \
	    log_fail "Initialized $bytes bytes, not a multiple of $sector_sz"
}

#
# Print the number of writes smaller than a sector issued to a leaf, as counted
# by its request size histogram. Initializing writes count as async writes.
#
function small_writes # disk
{
	zpool iostat -pHr $TESTPOOL $1 | \
	    awk -v sz=$sector_sz '$1 ~ /^[0-9]+$/ && $1 < sz { n += $8 }
	    END { print n + 0 }'
}

function start_initialize
{
	log_must zpool initialize $TESTPOOL $DISK1
	[[ -z "$(initialize_progress $TESTPOOL $DISK1)" ]] && \
	    log_fail "Initializing did not start"
}

#
# Wait, for up to 30 seconds, until initializing has written another chunk.
#
function wait_for_write # disk
{
	typeset -i i start bytes

	start=$(initialize_stat $TESTPOOL $1 initialized) || \
	    log_fail "Could not read initialized bytes"
	for i in {1..300}; do
		bytes=$(initialize_stat $TESTPOOL $1 initialized) || \
		    log_fail "Could not read initialized bytes"
		(( bytes > start )) && return
		sleep 0.1
	done
	log_fail "Initializing wrote nothing in 30 seconds"
}

#
# Change the tunable while initializing is active. A completed write means
# that the thread has sampled the tunable, so wait for one before the change.
# Only one write is in flight at a time, and each write is sized before the
# one ahead of it completes, so the third write to complete after the change
# is the first one sized after it. Wait for that write before checking.
#
function change_while_active # chunk_size
{
	typeset i

	wait_for_write $DISK1
	log_must set_tunable64 INITIALIZE_CHUNK_SIZE $1
	for i in 1 2 3; do
		wait_for_write $DISK1
	done
	verify_initialize_healthy
}

function test_chunk_size # chunk_size
{
	log_must set_tunable64 INITIALIZE_CHUNK_SIZE $1
	log_must zpool create -f -m none -o ashift=12 $TESTPOOL $DISK1
	start_initialize
	sleep 1
	verify_initialize_healthy
	log_must zpool destroy -f $TESTPOOL
}

for chunk_size in 0 1 $((sector_sz - 1)) $((sector_sz + 1)) \
    $((max_chunk_sz + 1)); do
	test_chunk_size $chunk_size
done

log_must set_tunable64 INITIALIZE_CHUNK_SIZE $sector_sz
log_must zpool create -f -m none -o ashift=12 $TESTPOOL $DISK1
log_must zinject -d $DISK1 -D 100:1 -T write $TESTPOOL
start_initialize

# Changing the tunable must not invalidate the active thread's allocation and
# write size.
change_while_active $((max_chunk_sz + 1))
log_must zpool initialize -s $TESTPOOL $DISK1
log_must eval "initialize_prog_line $TESTPOOL $DISK1 | grep suspended"

# Resuming starts a new thread, which samples the tunable again and writes
# 8 KiB chunks from where the suspended thread stopped. Changing the tunable
# while that thread is active must not invalidate its allocation or write size.
log_must set_tunable64 INITIALIZE_CHUNK_SIZE $((2 * sector_sz + 1))
start_initialize
log_mustnot eval "initialize_prog_line $TESTPOOL $DISK1 | grep suspended"
change_while_active 0
log_must zinject -c all
log_must zpool destroy -f $TESTPOOL

log_must set_tunable64 INITIALIZE_CHUNK_SIZE 512
log_must zpool create -f -m none -o ashift=12 $TESTPOOL $DISK1
log_must zpool attach -w $TESTPOOL $DISK1 $DISK2
small_before=$(small_writes $DISK2)
log_must zpool initialize $TESTPOOL $DISK2
wait_for_write $DISK2
small=$(( $(small_writes $DISK2) - small_before ))
(( small == 0 )) || \
    log_fail "Initializing issued $small writes smaller than $sector_sz bytes"

log_pass "Initializing bounds, aligns, and snapshots its chunk size"
