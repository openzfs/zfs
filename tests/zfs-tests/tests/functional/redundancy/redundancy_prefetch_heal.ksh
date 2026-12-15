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
# Copyright (c) 2026, Amazon.com, Inc. or its affiliates.
#

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
#	Explicit prefetches don't repair the damaged copies they find, as
#	their block pointers may have gone stale (ZIO_FLAG_MAYBE_STALE), but
#	reads, and the read-ahead they start, do.
#
# STRATEGY:
#	For a mirror and a raidz1 pool:
#	1. Write files, export the pool, overwrite all but the labels of one
#	   disk with random data, and save the disks.
#	2. Import, look the files up, and scrub: the damaged copies the
#	   scrub finds are the baseline.
#	3. Restore the disks, import, prefetch the files with
#	   POSIX_FADV_WILLNEED and wait for all of them to arrive, read them,
#	   which finds them in the ARC, and scrub: the scrub must find all of
#	   the baseline, as the prefetch repaired nothing.
#	4. Restore the disks, import, read the files, and scrub.  On raidz1,
#	   whose reads read most disks, the reads must have repaired many.
#	   On a mirror, which disk a read reads isn't known, so this is only
#	   noted.
#	5. Verify that the files are intact, with no data errors.
#

verify_runnable "global"

typeset VDIR=$TEST_BASE_DIR/prefetch_heal.$$
typeset SAVED=$TEST_BASE_DIR/prefetch_heal_saved.$$
typeset FS=/$TESTPOOL/fs
typeset -i NFILES=32		# of 1 MiB, in 128K records: 256 blocks
typeset -i ERRORS

function cleanup
{
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	rm -rf $VDIR $SAVED
}

log_assert "Explicit prefetches don't repair damaged copies, reads do"
log_onexit cleanup

function cksum_errors # pool disk
{
	zpool status -p $1 | awk -v d=$2 '$1 == d {print $5}'
}

#
# Set ERRORS to how many checksum errors a scrub of pool finds on disk.
#
function scrub_errors # pool disk
{
	typeset -i before=$(cksum_errors $1 $2)

	log_must zpool scrub -w $1
	ERRORS=$(( $(cksum_errors $1 $2) - before ))
}

#
# Copy disks d1 to dN from one directory to another, keeping them sparse.
#
function copy_disks # from to n
{
	typeset -i i

	for i in $(seq 1 $3); do
		log_must rm -f $2/d$i
		log_must dd if=$1/d$i of=$2/d$i bs=1M conv=sparse status=none
		log_must truncate -s 512M $2/d$i
	done
}

function verify_files
{
	log_must eval \
	    "zpool status -v $TESTPOOL | grep -q 'No known data errors'"
	log_must eval "xxh128sum $FS/f* | cmp -s - $SAVED/sums"
}

#
# Prefetch the files and wait for all of their data to be in the ARC.
#
function prefetch_files
{
	typeset -i start=$(kstat arcstats.data_size) i now

	for i in $(seq 1 $NFILES); do
		log_must file_fadvise -f $FS/f$i -a POSIX_FADV_WILLNEED
	done
	for i in $(seq 1 60); do
		now=$(kstat arcstats.data_size)
		(( now - start >= NFILES * 1024 * 1024 )) && return 0
		sleep 1
	done
	log_fail "the prefetches didn't complete"
}

function test_layout # layout ndisks
{
	typeset layout=$1
	typeset -i ndisks=$2 i base pf ra
	typeset disks="" d

	rm -rf $VDIR $SAVED
	log_must mkdir -p $VDIR $SAVED
	for i in $(seq 1 $ndisks); do
		log_must truncate -s 512M $VDIR/d$i
		disks="$disks $VDIR/d$i"
	done
	log_must zpool create -f -O compression=off -O recordsize=128k \
	    $TESTPOOL $layout $disks
	log_must zfs create $TESTPOOL/fs
	for i in $(seq 1 $NFILES); do
		log_must dd if=/dev/urandom of=$FS/f$i bs=1M count=1 \
		    status=none
	done
	log_must eval "xxh128sum $FS/f* > $SAVED/sums"
	log_must zpool export $TESTPOOL

	# All of the disk but its front and back labels.
	log_must dd if=/dev/urandom of=$VDIR/d1 bs=1M seek=4 count=506 \
	    conv=notrunc status=none
	copy_disks $VDIR $SAVED $ndisks

	log_note "$layout: baseline"
	log_must zpool import -d $VDIR $TESTPOOL
	# Read the metadata that opening the files reads, as prefetching does.
	for i in $(seq 1 $NFILES); do
		log_must stat $FS/f$i > /dev/null
	done
	scrub_errors $TESTPOOL $VDIR/d1
	base=$ERRORS
	verify_files
	log_must zpool export $TESTPOOL
	copy_disks $SAVED $VDIR $ndisks

	log_note "$layout: prefetch, then read"
	log_must zpool import -d $VDIR $TESTPOOL
	prefetch_files
	log_must eval "cat $FS/f* > /dev/null"
	scrub_errors $TESTPOOL $VDIR/d1
	pf=$ERRORS
	verify_files
	log_must zpool export $TESTPOOL
	copy_disks $SAVED $VDIR $ndisks

	log_note "$layout: read"
	log_must zpool import -d $VDIR $TESTPOOL
	log_must eval "cat $FS/f* > /dev/null"
	scrub_errors $TESTPOOL $VDIR/d1
	ra=$ERRORS
	verify_files

	log_note "$layout: the scrub found $base at first, $pf after" \
	    "prefetching, $ra after reading"
	(( base >= NFILES * 4 )) || log_fail "$layout: the damage wasn't found"
	# Both scrubs follow the same file lookups, but metadata that only one
	# phase reads may repair a little; a prefetch would repair over half.
	(( pf >= base - NFILES / 2 )) ||
	    log_fail "$layout: an explicit prefetch repaired what it found"
	if [[ $layout == raidz1 ]]; then
		(( ra <= base - NFILES )) ||
		    log_fail "$layout: reads didn't repair what they found"
	fi
	log_must destroy_pool $TESTPOOL
}

test_layout mirror 2
test_layout raidz1 3

log_pass "Explicit prefetches don't repair damaged copies, reads do"
