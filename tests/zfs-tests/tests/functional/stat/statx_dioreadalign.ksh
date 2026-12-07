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

#
# DESCRIPTION:
#	STATX_DIO_READ_ALIGN reports the page size as the offset alignment
#	for Direct I/O reads, which is smaller than the recordsize alignment
#	that STATX_DIOALIGN reports for writes, and reads with that alignment
#	are serviced as Direct I/O.
#
# STRATEGY:
#	1. Verify that STATX_DIO_READ_ALIGN is not returned when Direct I/O
#	   is disabled, either by tunable or by the direct property.
#	2. With Direct I/O enabled, verify that the read alignment is the
#	   page size and does not exceed the STATX_DIOALIGN offset alignment,
#	   for a single block file and a multi-block file, across a range of
#	   recordsizes.
#	3. With dio_strict set, verify that O_DIRECT reads of the reported
#	   alignment that are not recordsize-aligned succeed and are counted
#	   as Direct I/O reads.
#	4. Verify that O_DIRECT reads smaller than or misaligned to the
#	   reported alignment fail with dio_strict set, so the reported value
#	   is the smallest usable one.
#

verify_runnable "both"

if ! is_linux ; then
	log_unsupported "statx(2) only available on Linux"
fi

if [[ $(linux_version) -lt $(linux_version "6.14") ]] ; then
	log_unsupported "STATX_DIO_READ_ALIGN not available before Linux 6.14"
fi

CLAIM="STATX_DIO_READ_ALIGN returns the Direct I/O read alignment."

TESTDS=${TESTPOOL}/${TESTFS}
TESTFILE=${TESTDIR}/${TESTFILE0}

log_must save_tunable DIO_ENABLED
log_must save_tunable DIO_STRICT
typeset recordsize_saved=$(get_prop recordsize $TESTDS)
typeset direct_saved=$(get_prop direct $TESTDS)

function cleanup
{
	rm -f ${TESTFILE}
	zfs set recordsize=$recordsize_saved $TESTDS
	zfs set direct=$direct_saved $TESTDS
	restore_tunable DIO_ENABLED
	restore_tunable DIO_STRICT
}
log_onexit cleanup

# assert_dioreadalign <file> <readalign>
function assert_dioreadalign
{
	typeset file=$1
	typeset -i readalign=$2

	# Requested on its own.
	typeset -i r=$(statx dioreadalign $file | cut -f2 -d' ')
	log_note "statx dioreadalign returned: $file: read=$r"
	log_must [ $r -eq $readalign ]

	# Requested with STATX_DIOALIGN, the read alignment must not exceed
	# the offset alignment, and must divide it.
	typeset -a v=($(statx dioalign,dioreadalign $file | cut -f2- -d' '))
	log_note "statx dioalign,dioreadalign returned: $file:" \
	    "mem=${v[0]} io=${v[1]} read=${v[2]}"
	log_must [ ${v[0]} -eq $PAGE_SIZE ]
	log_must [ ${v[2]} -eq $readalign ]
	log_must [ ${v[2]} -le ${v[1]} -a $((${v[1]} % ${v[2]})) -eq 0 ]
}

# assert_dioreadalign_failed <file>
function assert_dioreadalign_failed
{
	typeset file=$1
	log_mustnot statx dioreadalign $file
}

# assert_dio_read <file> <bs> <count> <skipbytes>
function assert_dio_read
{
	typeset file=$1
	typeset -i bs=$2
	typeset -i count=$3
	typeset -i skip=$4

	typeset -i prev=$(kstat_pool $TESTPOOL iostats.direct_read_count)
	log_must stride_dd -i $file -o /dev/null -b $bs -c $count \
	    -p $skip -P -d
	typeset -i curr=$(kstat_pool $TESTPOOL iostats.direct_read_count)

	if [[ $((curr - prev)) -lt $count ]] ; then
		kstat_pool -g $TESTPOOL iostats
		log_fail "Direct reads $((curr - prev)) of $count"
	fi
}

log_assert $CLAIM

typeset -i PAGE_SIZE=$(getconf PAGE_SIZE)

log_must zfs set recordsize=128K $TESTDS
log_must rm -f $TESTFILE
log_must stride_dd -i /dev/urandom -o $TESTFILE -b 65536 -c 1
log_must zpool sync

# When DIO is disabled via tunable, the read alignment is not returned.
log_must set_tunable32 DIO_ENABLED 0
for d in disabled standard always ; do
	log_must zfs set direct=$d $TESTDS
	assert_dioreadalign_failed $TESTFILE
done

# When DIO is disabled via property, the read alignment is not returned.
log_must set_tunable32 DIO_ENABLED 1
log_must zfs set direct=disabled $TESTDS
assert_dioreadalign_failed $TESTFILE

# When DIO is enabled, the read alignment is always the page size, whatever
# the recordsize, for a file still in its first block ...
for krs in 4 8 16 32 64 128 256 512 ; do
	log_must zfs set recordsize=$((krs * 1024)) $TESTDS
	for d in standard always ; do
		log_must zfs set direct=$d $TESTDS
		assert_dioreadalign $TESTFILE $PAGE_SIZE
	done
done

# ... and for a file whose block size is fixed.
log_must zfs set recordsize=128K $TESTDS
log_must rm -f $TESTFILE
log_must stride_dd -i /dev/urandom -o $TESTFILE -b 131072 -c 8
log_must zpool sync

for krs in 4 8 16 32 64 128 256 512 ; do
	log_must zfs set recordsize=$((krs * 1024)) $TESTDS
	for d in standard always ; do
		log_must zfs set direct=$d $TESTDS
		assert_dioreadalign $TESTFILE $PAGE_SIZE
	done
done

# With dio_strict set, a misaligned O_DIRECT request fails rather than being
# serviced through the ARC, so successful reads with the reported alignment
# show that it is sufficient.
log_must set_tunable32 DIO_STRICT 1
log_must zfs set recordsize=128K $TESTDS
log_must zfs set direct=standard $TESTDS

typeset -i readalign=$(statx dioreadalign $TESTFILE | cut -f2 -d' ')
log_must [ $readalign -eq $PAGE_SIZE ]

# Page-sized reads at page-aligned offsets inside a block.
assert_dio_read $TESTFILE $readalign 4 $readalign

# A read spanning two blocks, starting and ending mid-block.
assert_dio_read $TESTFILE $((readalign * 2)) 1 $((131072 - readalign))

# Reads smaller than, or offset from, the reported alignment fail, so it is
# also the smallest usable alignment.
log_mustnot stride_dd -i $TESTFILE -o /dev/null -b $((readalign / 2)) -c 1 -d
log_mustnot stride_dd -i $TESTFILE -o /dev/null -b $readalign -c 1 \
    -p $((readalign / 2)) -P -d

log_pass $CLAIM
