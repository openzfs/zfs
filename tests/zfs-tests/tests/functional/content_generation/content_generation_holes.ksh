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
# Copyright (c) 2026, iXsystems, Inc.
#

. $STF_SUITE/tests/functional/content_generation/content_generation.kshlib

#
# DESCRIPTION:
#	A file can have several top-level block pointers: one that is not
#	stored with system attributes (ZPL version 4) in a dnode of 1K or
#	more has three.  A change moves only the birth of the pointer above
#	it, and a pointer that becomes a hole can get birth 0, when the pool
#	does not have hole_birth or when a hole that was never written is
#	cloned over it.  The generation must change even then, when the
#	newest birth of the file does not.
#
# STRATEGY:
#	1. Create a pool with hole_birth disabled.  In it and in the test pool,
#	   create a dataset with ZPL version 4 and dnodesize=1k, and one with
#	   the default layout.  Check with zdb that a three-block file has one
#	   level in the first and two in the second.
#	2. For each dataset, write a three-block file.  In turn, punch the
#	   first block, clone a hole that was never written over it, and
#	   overwrite it with zeros, each time after writing the first block and
#	   then the last one, so that the last block is the newest.  After each
#	   change and a sync the value differs from the one before, and a value
#	   read before comes back only with the same content.
#	3. Repeat with 512-byte records and a 1.5 MiB file, whose top-level
#	   pointers are indirect blocks, changing all of the first one's range.
#

verify_runnable "global"

typeset nohb=$TEST_BASE_DIR/cgen_nohb.img

function cleanup
{
	poolexists $TESTPOOL1 && destroy_pool $TESTPOOL1
	rm -f $nohb
	for ds in legacy legacy512 sa sa512; do
		datasetexists $TESTPOOL/cgen_$ds && \
		    destroy_dataset $TESTPOOL/cgen_$ds -r
	done
}
log_onexit cleanup

# The content digest of every value read.  A value can come back when the
# content does, but never with other content.
typeset -A seen
typeset prev=""

#
# Sync and read the value: each change alters the content, so the value must
# differ from the previous one, and a value seen before must come with the
# content it had then.
#
function expect_new # pool file what
{
	cgen_synced $2 $1
	[[ $CGEN != $prev ]] || log_fail "$2: $3 kept the value $CGEN"
	typeset d=$(xxh128digest $2)
	[[ -z ${seen[$CGEN]} || ${seen[$CGEN]} == $d ]] || \
	    log_fail "$2: $3 repeated the value $CGEN for other content"
	seen[$CGEN]=$d
	prev=$CGEN
}

#
# Write new data over the first range of a file, or over its last block.
#
function write_first # pool file bs blocks
{
	log_must dd if=/dev/urandom of=$2 bs=$3 count=$4 conv=notrunc \
	    status=none
	expect_new $1 $2 "a write of the first range"
}

function write_last # pool file bs blocks
{
	log_must dd if=/dev/urandom of=$2 bs=$3 count=1 seek=$(($4 * 3 - 1)) \
	    conv=notrunc status=none
	expect_new $1 $2 "a write of the last block"
}

#
# Run the changes on a file whose first top-level pointer covers the first
# len bytes, with bs-byte blocks.  Before each hole is made, the first range
# is written and then the last block, so that the hole's pointer is never
# the newest: a hole born at 0 then leaves the newest birth unchanged.
#
function changes # pool dataset file bs len
{
	typeset pool=$1 ds=$2 f=$3 bs=$4 len=$5
	typeset src=$(dirname $f)/hole_src
	typeset -i blocks

	((blocks = len / bs))

	log_must dd if=/dev/urandom of=$f bs=$bs count=$((blocks * 3)) \
	    status=none
	expect_new $pool $f "a new file"
	write_last $pool $f $bs $blocks
	log_must cgen_punch $f 0 $len
	expect_new $pool $f "a punched first range"

	# A sparse source in the same dataset, with holes never written.
	log_must truncate -s $((len * 3)) $src
	write_first $pool $f $bs $blocks
	write_last $pool $f $bs $blocks
	log_must clonefile -r $src $f 0 0 $len
	expect_new $pool $f "a hole cloned over the first range"

	write_first $pool $f $bs $blocks
	write_last $pool $f $bs $blocks
	log_must dd if=/dev/zero of=$f bs=$bs count=$blocks conv=notrunc \
	    status=none
	expect_new $pool $f "zeros over the first range"
	log_must rm -f $src
}

log_assert "The content generation changes under every top-level pointer"

log_must truncate -s 1G $nohb
log_must zpool create -O compression=lz4 -o feature@hole_birth=disabled \
    $TESTPOOL1 $nohb
[[ $(get_pool_prop feature@hole_birth $TESTPOOL1) == disabled ]] || \
    log_fail "hole_birth is not disabled"

for pool in $TESTPOOL $TESTPOOL1; do
	for ds in legacy sa legacy512 sa512; do
		typeset opts="-o compression=lz4 -o atime=off"
		[[ $ds == legacy* ]] && \
		    opts="$opts -o version=4 -o dnodesize=1k"
		[[ $ds == *512 ]] && opts="$opts -o recordsize=512"
		log_must zfs create $opts $pool/cgen_$ds
	done

	# 1. One level for three blocks only with three top-level pointers.
	typeset dir=$(get_prop mountpoint $pool/cgen_legacy)
	log_must dd if=/dev/urandom of=$dir/probe bs=128k count=3 status=none
	log_must zpool sync $pool
	[[ $(cgen_levels $pool/cgen_legacy $dir/probe) == 1 ]] || \
	    log_fail "a version 4 file with 1K dnodes has one top-level pointer"
	log_must rm $dir/probe
	dir=$(get_prop mountpoint $pool/cgen_sa)
	log_must dd if=/dev/urandom of=$dir/probe bs=128k count=3 status=none
	log_must zpool sync $pool
	[[ $(cgen_levels $pool/cgen_sa $dir/probe) == 2 ]] || log_fail \
	    "a file with system attributes has several top-level pointers"
	log_must rm $dir/probe

	# 2. Data blocks as top-level pointers.
	for ds in legacy sa; do
		dir=$(get_prop mountpoint $pool/cgen_$ds)
		changes $pool $pool/cgen_$ds $dir/file 131072 131072
	done

	# 3. Indirect blocks as top-level pointers: each covers 1024 blocks.
	for ds in legacy512 sa512; do
		dir=$(get_prop mountpoint $pool/cgen_$ds)
		changes $pool $pool/cgen_$ds $dir/file 512 524288
		(($(cgen_levels $pool/cgen_$ds $dir/file) >= 2)) || \
		    log_fail "$pool/cgen_$ds: the file has no indirect level"
	done

	for ds in legacy sa legacy512 sa512; do
		destroy_dataset $pool/cgen_$ds -r
	done
done

log_pass "The content generation changes under every top-level pointer"
