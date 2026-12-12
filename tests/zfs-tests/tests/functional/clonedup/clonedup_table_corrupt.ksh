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
# Copyright (c) 2026, Patrick Domack. All rights reserved.
#

. $STF_SUITE/tests/functional/clonedup/clonedup.kshlib

#
# DESCRIPTION:
#	A run reads a clonedup table entry block that fails its
#	checksum only once, and logs no permanent error.  zio retries
#	a failed read once, so the device counts two CKSUM errors.
#	The damage makes the next prune due, and that prune writes the
#	part of the table the block held again.  An I/O error on a
#	pool with no redundancy does log a permanent error, which
#	zpool status -v lists until the prune has rebuilt the table
#	and two scrubs have completed.
#
# STRATEGY:
#	1. On a one-disk pool, write a file and a byte copy and run.
#	   The table's shared base is one segment with one block.
#	2. Export and import to drop the caches, inject checksum
#	   errors on that block, write c, a byte copy of a, and run.
#	   The run's LOOKUP reads the block once, zio retries it once,
#	   and the disk counts two CKSUM errors.  zpool status -v
#	   lists no error, table_damaged counts the block, the
#	   matching walk clones c, and the prune is due.  The run's
#	   TABLE installs nothing, so the shared base is still the
#	   segment the injection named.  Clear the injection and run
#	   with nothing written.  That run prunes, and the table has
#	   every entry again, in a new segment.
#	3. Do the same with I/O errors, writing d.  zpool status -v
#	   lists a metadata error after the run with the injection,
#	   and none after the prune and two scrubs.
#

verify_runnable "global"

typeset -r all="$(clonedup_all_blocks)"
# the shared base inject_segment() named
typeset injseg

function cleanup
{
	zinject -c all >/dev/null 2>&1
	log_must restore_tunable TXG_TIMEOUT
	clonedup_cleanup
}

# The CKSUM count of the pool's one disk.
function disk_cksum
{
	zpool status -p $TESTPOOL | awk -v p=$TESTPOOL '
	    f { print $5; exit }
	    $1 == p { f = 1 }'
}

# Fail every read of the shared base's block 0 with error $1.
function inject_segment # error
{
	typeset seg=$(clonedup_table_segment shared)

	clonedup_assert_counts "$seg"
	injseg=$seg
	log_must zpool export $TESTPOOL
	log_must zpool import $TESTPOOL
	log_must zpool clear $TESTPOOL
	log_must zinject -b $(printf "0:%x:0:0" $seg) -e $1 -T read \
	    $TESTPOOL
}

# Write file, a byte copy of a, run with the injection, and clear it.
function copy_run # file
{
	clonedup_dup /$TESTPOOL/a /$TESTPOOL/$1
	clonedup_sync
	clonedup_run
	log_must zinject -c all
}

#
# The run with the injection left the prune due and the shared base
# as it was.  Run with nothing written: the run prunes, and the
# shared base is a new segment with every entry.
#
function prune_run
{
	typeset seg w

	clonedup_table_is prune_due 1
	seg=$(clonedup_table_segment shared)
	clonedup_assert_counts "$seg"
	log_must [ $seg -eq $injseg ]
	w=$(clonedup_walks)
	clonedup_run
	clonedup_walks_moved "$w" - - - - 1
	clonedup_table_is prune_due 0
	clonedup_table_is shared_entries $CD_BLOCKS
	log_must [ $(clonedup_table_segment shared) -ne $seg ]
	clonedup_table_wait freeing 0
}

log_assert "a damaged table block is read once and gets rebuilt"
log_onexit cleanup
log_must save_tunable TXG_TIMEOUT
# the table phases of a run wait for txgs to turn over
log_must set_tunable32 TXG_TIMEOUT 1

CD_VDEV=""
CD_NDISKS=1
clonedup_pool_create -o clonedup_table=on
clonedup_write /$TESTPOOL/a
clonedup_dup /$TESTPOOL/a /$TESTPOOL/b
clonedup_sync
clonedup_run
clonedup_table_is shared_entries $CD_BLOCKS

inject_segment checksum
copy_run c
typeset ck=$(disk_cksum)
clonedup_assert_counts "$ck"
log_note "CKSUM $ck after one bad table block"
# zio_vdev_io_assess() retries a failed read once.
log_must [ $ck -eq 2 ]
log_must eval "zpool status -v $TESTPOOL | grep -q \
    'No known data errors'"
clonedup_kstat_gt table_damaged 0
clonedup_check_shared $TESTPOOL a $TESTPOOL c "$all"
prune_run

inject_segment io
copy_run d
log_must eval "zpool status -v $TESTPOOL | grep -q '<metadata>'"
clonedup_check_shared $TESTPOOL a $TESTPOOL d "$all"
prune_run
log_must zpool scrub -w $TESTPOOL
log_must zpool scrub -w $TESTPOOL
log_must eval "zpool status -v $TESTPOOL | grep -q \
    'No known data errors'"

log_must cmp /$TESTPOOL/a /$TESTPOOL/b
log_must cmp /$TESTPOOL/a /$TESTPOOL/c
log_must cmp /$TESTPOOL/a /$TESTPOOL/d
clonedup_leakcheck

log_pass "a damaged table block is read once and gets rebuilt"
