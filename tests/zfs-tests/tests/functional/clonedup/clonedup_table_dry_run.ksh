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
#	A dry run leaves the clonedup table as it found it, though a
#	run that keeps the table has work to do on it.  The dry run
#	reads the table, which may move table_lookups and
#	table_loaded.  It writes nothing to the MOS, and neither the
#	table zdb prints nor the other table counters change.  Under
#	scope dups a dry run never counts and never prunes.  When its
#	index needs several partitions, each partition runs its own
#	matching walk, and the dry run writes no spill.
#
# STRATEGY:
#	1. Write a file and a byte copy in one dataset and run, which
#	   seeds the table.
#	2. Remove the first file, and write a file and a byte copy in
#	   a new dataset.  A run that keeps the table now changes
#	   entries and adds a lineage.
#	3. With free_bpobj_enabled off, wait until the MOS root stops
#	   moving.  Record it, the table and the table counters but
#	   table_lookups and table_loaded, and run -n.  The dry run
#	   would clone the new pair, and all three records are as they
#	   were.
#	4. Run.  The table and its counters change, so the records
#	   show a change when there is one.
#	5. Write o in 8K blocks and run, then write u, a byte copy of
#	   o.  Cap the index at 144 KiB, so u needs several
#	   partitions, and set zfs_clonedup_table_prune_pct to 0, so
#	   a prune would be due.  Wait for the MOS root as in step 3
#	   and run -n.  The dry run would clone u.  Each partition it
#	   indexes takes a matching walk.  It takes no counting walk
#	   and no table walk and writes no spill.  The MOS root and
#	   the table are as they were.
#

verify_runnable "global"

# At 144 KiB the index gets 18 KiB, so u's 256 blocks need about
# four partitions under dups.
typeset -ri cap=$((144 * 1024))
typeset -ri bs=8192
typeset -ri nblk=256
typeset mos=""

# The birth of the MOS root block pointer, which moves with every
# write to the MOS.
function cd_mos_birth
{
	zdb -u $TESTPOOL | awk '$1 == "bp" &&
	    match($0, /birth=[0-9]+L/) {
		print substr($0, RSTART + 6, RLENGTH - 7)
	}'
}

# The lines zdb -ddddd prints for the table under the pool
# directory, the entry's own line and every line indented below it.
function cd_table
{
	typeset out
	typeset -i i

	for ((i = 0; i < 5; i++)); do
		out=$(zdb -ddddd $TESTPOOL 1 2>/dev/null) && break
		sleep 1
	done
	print -r -- "$out" | awk '
	    /org.openzfs:clonedup_table = / { rec = 1; print; next }
	    rec && /^\t\t\t/ { print; next }
	    rec { exit }'
}

#
# Each table counter of the clonedup kstat that a dry run leaves
# alone, as "name value".  A dry run's LOOKUP may move table_lookups,
# table_loaded, table_matches and table_match_stale.
#
function cd_counters
{
	typeset n

	for n in walks added dropped rehome_set rehome_moved spilled \
	    no_entry bytes sync_max_us damaged abandoned freed stuck \
	    copies send_bytes recv_bytes appends append_lost \
	    append_run_lost merges folds rewrites bg_merges behind \
	    prunes_deferred takeovers takeovers_dropped churn; do
		print "table_$n $(clonedup_kstat table_$n)"
	done
}

#
# Turn free_bpobj_enabled off and wait until the MOS root stops
# moving, and keep its birth in mos.  In every txg a scan runs in,
# dsl_process_async_destroys() dirties the free bpobj, empty or not,
# and that writes the MOS for any scan.  With it off, only a write
# of the dry run's own moves the MOS root.
#
function cd_quiet
{
	typeset now
	typeset -i i

	log_must set_tunable32 FREE_BPOBJ_ENABLED 0
	mos=$(cd_mos_birth)
	for ((i = 0; i < 10; i++)); do
		log_must zpool sync $TESTPOOL
		now=$(cd_mos_birth)
		[[ $now == "$mos" ]] && break
		mos=$now
	done
	clonedup_assert_counts "$mos"
	log_must [ "$now" = "$mos" ]
}

# Fail unless what reads the same before and after the dry run.
function cd_same # what before after
{
	[[ "$3" == "$2" ]] && return
	log_note "$1 before the dry run:"
	log_note "$2"
	log_note "and after it:"
	log_note "$3"
	log_fail "the dry run changed $1"
}

function cleanup
{
	log_must restore_tunable FREE_BPOBJ_ENABLED
	log_must restore_tunable CLONEDUP_SCAN_MEM_MAX
	log_must restore_tunable CLONEDUP_TABLE_PRUNE_PCT
	log_must restore_tunable TXG_TIMEOUT
	clonedup_cleanup
}

log_assert "a dry run leaves the clonedup table as it found it"
log_onexit cleanup
log_must save_tunable FREE_BPOBJ_ENABLED
log_must save_tunable CLONEDUP_SCAN_MEM_MAX
log_must save_tunable CLONEDUP_TABLE_PRUNE_PCT
log_must save_tunable TXG_TIMEOUT
typeset -r fbe=$(get_tunable FREE_BPOBJ_ENABLED)
# the table phases of a run wait for txgs to turn over
log_must set_tunable32 TXG_TIMEOUT 1

clonedup_pool_create -o clonedup_table=on
log_must zfs create $TESTPOOL/a
clonedup_write /$TESTPOOL/a/f
clonedup_dup /$TESTPOOL/a/f /$TESTPOOL/a/g
clonedup_sync
clonedup_run
clonedup_table_is seeded 1
clonedup_table_is shared_entries $CD_BLOCKS

log_must rm /$TESTPOOL/a/f
log_must zfs create $TESTPOOL/b
clonedup_write /$TESTPOOL/b/f
clonedup_dup /$TESTPOOL/b/f /$TESTPOOL/b/g
clonedup_sync

cd_quiet
typeset t0=$(cd_table)
typeset c0=$(cd_counters)
[[ -n $t0 ]] || log_fail "zdb shows no clonedup table"

clonedup_run -n
log_must [ "$(clonedup_jstat clonedup_candidates)" -eq $CD_BLOCKS ]
log_must [ "$(clonedup_jstat clonedup_applied)" -eq $CD_BLOCKS ]

log_must zpool sync $TESTPOOL
log_must [ "$(cd_mos_birth)" = "$mos" ]
log_must set_tunable32 FREE_BPOBJ_ENABLED $fbe
cd_same "the clonedup table" "$t0" "$(cd_table)"
cd_same "the table counters" "$c0" "$(cd_counters)"

clonedup_run
typeset t2=$(cd_table)
typeset c2=$(cd_counters)
log_note "the table after the run:"
log_note "$t2"
log_must [ "$t2" != "$t0" ]
log_must [ "$c2" != "$c0" ]
log_must cmp /$TESTPOOL/b/f /$TESTPOOL/b/g

# 5. A dry run whose index needs several partitions.
log_must zfs create -o recordsize=8k $TESTPOOL/c
clonedup_write /$TESTPOOL/c/o $nblk $bs
clonedup_sync
clonedup_run
clonedup_dup /$TESTPOOL/c/o /$TESTPOOL/c/u
clonedup_sync
log_must set_tunable64 CLONEDUP_SCAN_MEM_MAX $cap
log_must set_tunable32 CLONEDUP_TABLE_PRUNE_PCT 0

cd_quiet
typeset t5=$(cd_table)
typeset w=$(clonedup_walks)
typeset s=$(clonedup_kstat spill_bytes)
clonedup_run -n
typeset p=$(clonedup_jstat clonedup_partitions)
clonedup_assert_counts "$p"
log_note "the dry run took $p partitions"
log_must [ $p -ge 2 ]
typeset -a wb=($w) wa=($(clonedup_walks))
typeset -i v=$((wa[0] - wb[0]))
log_note "the dry run took $v index walks"
log_must [ $v -ge 2 -a $v -le $p ]
clonedup_walks_moved "$w" $v $v $v 0 0
clonedup_kstat_is spill_bytes $s
clonedup_jstat_is clonedup_applied $nblk

log_must zpool sync $TESTPOOL
log_must [ "$(cd_mos_birth)" = "$mos" ]
log_must set_tunable32 FREE_BPOBJ_ENABLED $fbe
cd_same "the clonedup table" "$t5" "$(cd_table)"

clonedup_leakcheck

log_pass "a dry run leaves the clonedup table as it found it"
