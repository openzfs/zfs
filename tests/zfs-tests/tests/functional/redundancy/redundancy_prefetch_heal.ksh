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
#	Prefetches don't repair the damage they find, as their block pointers
#	may be stale, nor keep those blocks in the ARC, so later reads repair
#	them.
#
# STRATEGY:
#	On a mirror and on raidz1:
#	1. Write files, export, overwrite all but the labels of one disk, and
#	   save the disks.
#	2. Import, look the files up, and scrub to count the damaged copies.
#	3. Restore the disks, import, prefetch the files, and scrub: it must
#	   find about as many.
#	4. Repeat step 3, but read the files before the scrub.  On raidz1, it
#	   must find fewer.  On a mirror, the reads may have missed the damaged
#	   disk, so only note the count.
#	5. Restore the disks, import, and with primarycache=metadata, read each
#	   file during its prefetch, so that both share uncached data.
#	Each time, check that the files are intact.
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

log_assert "Prefetches don't repair damaged copies, reads after them do"
log_onexit cleanup

function cksum_errors # pool disk
{
	zpool status -p $1 | awk -v d=$2 '$1 == d {print $5}'
}

#
# Set ERRORS to the checksum errors a scrub finds on disk.
#
function scrub_errors # pool disk
{
	typeset -i before=$(cksum_errors $1 $2)

	log_must zpool scrub -w $1
	ERRORS=$(( $(cksum_errors $1 $2) - before ))
}

#
# Copy disks d1 to dN, keeping them sparse.
#
function copy_disks # from to n
{
	typeset -i i

	for i in $(seq 1 $3); do
		log_must rm -f $2/d$i
		log_must dd if=$1/d$i of=$2/d$i bs=1M conv=sparse status=none
		log_must truncate -s 256M $2/d$i
	done
}

function verify_files
{
	log_must eval \
	    "zpool status -v $TESTPOOL | grep -q 'No known data errors'"
	log_must eval "xxh128sum $FS/f* | cmp -s - $SAVED/sums"
}

function prefetch_done # misses
{
	(( $(kstat arcstats.prefetch_data_misses) >= $1 )) &&
	    [[ -z $(zpool iostat -Hpq $TESTPOOL |
	    awk '$8 + $9 + $12 + $13 > 0') ]]
}

#
# Prefetch the files and wait, as reading a block before its prefetch starts
# would repair it.
#
function prefetch_files
{
	typeset -i start=$(kstat arcstats.prefetch_data_misses) i

	for i in $(seq 1 $NFILES); do
		log_must file_fadvise -f $FS/f$i -a POSIX_FADV_WILLNEED
	done
	wait_for 60 prefetch_done $(( start + NFILES * 8 )) ||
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
		log_must truncate -s 256M $VDIR/d$i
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

	# All but the front and back labels.
	log_must dd if=/dev/urandom of=$VDIR/d1 bs=1M seek=4 count=250 \
	    conv=notrunc status=none
	copy_disks $VDIR $SAVED $ndisks

	log_note "$layout: baseline"
	log_must zpool import -d $VDIR $TESTPOOL
	# Read the same metadata as prefetching does.
	for i in $(seq 1 $NFILES); do
		log_must stat $FS/f$i > /dev/null
	done
	scrub_errors $TESTPOOL $VDIR/d1
	base=$ERRORS
	verify_files
	log_must zpool export $TESTPOOL
	copy_disks $SAVED $VDIR $ndisks

	log_note "$layout: prefetch"
	log_must zpool import -d $VDIR $TESTPOOL
	prefetch_files
	scrub_errors $TESTPOOL $VDIR/d1
	pf=$ERRORS
	verify_files
	log_must zpool export $TESTPOOL
	copy_disks $SAVED $VDIR $ndisks

	log_note "$layout: prefetch, then read"
	log_must zpool import -d $VDIR $TESTPOOL
	prefetch_files
	log_must eval "cat $FS/f* > /dev/null"
	scrub_errors $TESTPOOL $VDIR/d1
	ra=$ERRORS
	verify_files
	log_must zpool export $TESTPOOL
	copy_disks $SAVED $VDIR $ndisks

	log_note "$layout: read while prefetching, uncached"
	log_must zpool import -d $VDIR $TESTPOOL
	log_must zfs set primarycache=metadata $TESTPOOL/fs
	for i in $(seq 1 $NFILES); do
		log_must file_fadvise -f $FS/f$i -a POSIX_FADV_WILLNEED
		log_must eval "cat $FS/f$i > /dev/null"
	done
	verify_files

	log_note "$layout: the scrub found $base at first, $pf after" \
	    "prefetching, $ra after also reading"
	(( base >= NFILES * 4 )) || log_fail "$layout: the damage wasn't found"
	# Metadata reads may repair a few; a prefetch would repair a third.
	(( pf >= base - NFILES / 2 )) ||
	    log_fail "$layout: a prefetch repaired what it found"
	if [[ $layout == raidz1 ]]; then
		(( ra <= base - NFILES )) ||
		    log_fail "$layout: reads didn't repair what prefetches found"
	fi
	log_must destroy_pool $TESTPOOL
}

test_layout mirror 2
test_layout raidz1 3

log_pass "Prefetches don't repair damaged copies, reads after them do"
