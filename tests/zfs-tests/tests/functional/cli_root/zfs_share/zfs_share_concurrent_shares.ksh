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
# Copyright (c) 2020 by Delphix. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
# Verify that 'zfs set sharenfs=on', 'zfs share', and 'zfs unshare' can
# run concurrently. The test creates 50 filesystem and 50 threads.
# Each thread will run through the test strategy in parallel.
#
# STRATEGY:
# 1. Verify that the file system is not shared.
# 2. Enable the 'sharenfs' property
# 3. Invoke 'zfs unshare' and verify filesystem is no longer shared
# 4. Invoke 'zfs share'.
# 4. Verify that the file system is shared.
# 5. Verify that a shared filesystem cannot be shared again.
# 6. Verify that share -a succeeds.
#

verify_runnable "global"

function cleanup
{
	wait
	for fs in {0..50}
	do
		for pfs in $TESTFS1 $TESTFS2 $TESTFS3
		do
			log_must zfs set sharenfs=off $TESTPOOL/$pfs/$fs
			unshare_fs $TESTPOOL/$pfs/$fs

			if mounted $TESTPOOL/$pfs/$fs; then
				log_must zfs unmount $TESTPOOL/$pfs/$fs
			fi

			datasetexists $TESTPOOL/$pfs/$fs && \
				destroy_dataset $TESTPOOL/$pfs/$fs -f
		done
	done

	# zfs create -p made the parents too.
	for pfs in $TESTFS1 $TESTFS2 $TESTFS3; do
		datasetexists $TESTPOOL/$pfs && \
			destroy_dataset $TESTPOOL/$pfs -f
	done

	log_must zfs share -a
}

function create_filesystems
{
	for fs in {0..50}
	do
		log_must zfs create -p $TESTPOOL/$TESTFS1/$fs
		log_must zfs create -p $TESTPOOL/$TESTFS2/$fs
		log_must zfs create -p $TESTPOOL/$TESTFS3/$fs
	done
}

function sub_fail
{
	log_note $$: "$@"
	exit 1
}

#
# libzfs updates the exports file before 'zfs share', 'zfs unshare' or
# 'zfs set sharenfs' returns, so is_exported must agree with it at once.
# The NFS server applies the file on its own time: on FreeBSD, libzfs
# only sends SIGHUP to mountd(8), and mountd answers 'showmount -E' from
# its old list until it reloads, which it delays while another reload
# (from any of the concurrent shares) ran less than 250 ms ago.  So wait
# up to 10 seconds for is_shared to agree.
#
function check_shared # filesystem mountpoint yes|no step
{
	typeset filesystem=$1 mntp=$2 want=$3 step=$4

	if [[ $want == yes ]]; then
		is_exported $mntp || sub_fail "File system $filesystem" \
		    "is not in the exports file ($step)."
	else
		is_exported $mntp && sub_fail "File system $filesystem" \
		    "is still in the exports file ($step)."
	fi

	for retry in $(seq 1 10); do
		if [[ $want == yes ]]; then
			is_shared $mntp && return 0
		else
			not_shared $mntp && return 0
		fi

		log_note "Wait $retry / 10 for shared=$want $mntp ($step)"
		sleep 1
	done

	if [[ $want == yes ]]; then
		sub_fail "File system $filesystem is not shared ($step)."
	else
		sub_fail "File system $filesystem is still shared ($step)."
	fi
}

#
# Main test routine.
#
# Given a file system this routine will attempt
# share the mountpoint and then verify it has been shared.
#
function test_share # filesystem
{
	typeset filesystem=$1
	typeset mntp=$(get_prop mountpoint $filesystem)

	not_shared $mntp || \
	    sub_fail "File system $filesystem is already shared."

	zfs set sharenfs=on $filesystem || \
	    sub_fail "zfs set sharenfs=on $filesystem failed."
	check_shared $filesystem $mntp yes "set sharenfs"

	#
	# Verify 'zfs unshare' works as well.
	#
	zfs unshare $filesystem || \
	    sub_fail "zfs unshare $filesystem failed."
	check_shared $filesystem $mntp no "zfs unshare"

	zfs share $filesystem || \
	    sub_fail "zfs share $filesystem failed."
	check_shared $filesystem $mntp yes "zfs share"

	#log_note "Sharing a shared file system fails."
	zfs share $filesystem && \
	    sub_fail "zfs share $filesystem did not fail"

	return 0
}

function unshare_fs_nolog
{
	typeset fs=$1

	if is_shared $fs || is_shared_smb $fs; then
		zfs unshare $fs ||
		    sub_fail "zfs unshare $fs: $?"
	fi
}

#
# Set the main process id so that we know to capture
# failures from child processes and allow the parent process
# to report the failure.
#
set_main_pid $$
log_assert "Verify that 'zfs share' succeeds as root."
log_onexit cleanup

create_filesystems

child_pids=()
for fs in {0..50}
do
	for pfs in $TESTFS1 $TESTFS2 $TESTFS3
	do
		test_share $TESTPOOL/$pfs/$fs &
		child_pids+=($!)
		log_note "$TESTPOOL/$pfs/$fs ==> $!"
	done
done
log_must wait_for_children "${child_pids[@]}"

log_note "Verify 'zfs share -a' succeeds."

#
# Unshare each of the file systems.
#
child_pids=()
for fs in {0..50}
do
	for pfs in $TESTFS1 $TESTFS2 $TESTFS3
	do
		unshare_fs_nolog $TESTPOOL/$pfs/$fs &
		child_pids+=($!)
		log_note "$TESTPOOL/$pfs/$fs (unshare) ==> $!"
	done
done
log_must wait_for_children "${child_pids[@]}"

#
# Try a zfs share -a and verify all file systems are shared.
#
log_must zfs share -a

#
# We need to unset __ZFS_POOL_EXCLUDE so that we include all file systems
# in the os-specific zfs exports file. This will be reset by the next test.
#
unset __ZFS_POOL_EXCLUDE

for fs in {0..50}
do
	for pfs in $TESTFS1 $TESTFS2 $TESTFS3
	do
		log_must is_exported $TESTPOOL/$pfs/$fs
	done
done

# As in check_shared(): the NFS server may lag the exports file.
typeset -i deadline=$((SECONDS + 10))
for fs in {0..50}
do
	for pfs in $TESTFS1 $TESTFS2 $TESTFS3
	do
		typeset ds=$TESTPOOL/$pfs/$fs
		until is_shared $ds; do
			((SECONDS > deadline)) && \
			    log_fail "$ds is not shared after zfs share -a"
			log_note "Wait for is_shared $ds (zfs share -a)"
			sleep 1
		done
	done
done

log_pass "'zfs share [-a] <filesystem>' succeeds as root."
