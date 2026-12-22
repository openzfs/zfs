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
#	New data matches through the clonedup table without a walk
#	from txg 0.  Under scope all the table serves a copy of a
#	block that is alone in the pool, and under scope dups a copy
#	of a block the pool shares.  An entry LOOKUP finds stale
#	gives way, and an entry in the window, from -q or from a
#	receive, does not hide the older copy.
#
# STRATEGY:
#	Under scope all and then dups, on pools of 8K records, one
#	with the index capped at 144 KiB and one at the default
#	cap, each run once before anything is written:
#	1. Write a, unique, and run.  Under all the table has an
#	   unshared entry for each of a's blocks.
#	2. Write b, a byte copy of a, and run.  Under all LOOKUP
#	   serves b's blocks with no walk from txg 0.  Under dups
#	   a's blocks have no entry, so one matching walk serves
#	   them, from the spill when the index splits.  At the small
#	   cap the run makes a handful of index walks.
#	3. Under dups at the default cap, write c, a byte copy of
#	   a, and run.  The table serves c with no walk from txg 0.
#	4. Under dups at the default cap, write u and run, clone u
#	   to u2 and run.  The index walk keeps a place for each of
#	   u2's blocks, and the table has a shared entry for each of
#	   u's keys.  u3, a byte copy of u, then matches with no walk
#	   from txg 0.
#	5. Under all at the default cap, overwrite a and b in place
#	   and run.  d, a copy of a's first content, finds a's entry
#	   stale and stays apart.  e, another copy, clones onto d,
#	   whose entry took the stale one's place.
#	6. Under all, -f, then o, unique, whose entry goes into an
#	   overlay.  n1 and n2, byte copies of o, go through -q and
#	   then a default run, and end up sharing o's blocks.
#	7. Under all, p, unique, and -f.  A receive with -K of a
#	   stream from another pool that holds a copy of p logs the
#	   received copy's own entry.  The received snapshot goes, and
#	   the next run clones the received copy onto p.
#

verify_runnable "global"

#
# At the small cap a table run's index gets 18 KiB, so b's 256
# blocks need about four partitions in either scope.  Under all
# the second split comes from LOOKUP's sources.  Under dups the
# first walk ends at its split and the run counts, so the run
# makes one index walk more than its partitions.  b's keys are
# hashes of random data, so the first quarter can get more of them
# than 18 KiB holds, and its split makes eight partitions and nine
# index walks.  most bounds step 2's index walks there.  A run
# whose splits free too little makes one for each of hundreds of
# partitions.  With nopct no run prunes, since a prune would need
# churn of many times the pool's data.
#
typeset -ri cap=$((144 * 1024))
typeset -ri most=9
typeset -ri bs=8192
typeset -ri nblk=256
typeset -ri no=16
typeset -ri nopct=1000000
typeset -r stream=$TEST_BASE_DIR/cd_match.$$
typeset -r first=$TEST_BASE_DIR/cd_match_a.$$
typeset -r vdev=$TEST_BASE_DIR/cd_match_vdev.$$
typeset -r all="$(clonedup_all_blocks $nblk)"
typeset -r oall="$(clonedup_all_blocks $no)"

function cleanup
{
	log_must restore_tunable CLONEDUP_SCAN_MEM_MAX
	log_must restore_tunable CLONEDUP_TABLE_PRUNE_PCT
	log_must restore_tunable TXG_TIMEOUT
	poolexists $TESTPOOL1 && destroy_pool $TESTPOOL1
	rm -f $stream $first $vdev
	clonedup_cleanup
}

function cm_bcloneused
{
	zpool get -Hpo value bcloneused $TESTPOOL
}

# Assert a field of the table's root is above value.
function cm_field_gt # field value
{
	typeset got=$(clonedup_table_field $1)

	log_note "clonedup table $1 = '$got' (want > $2)"
	clonedup_assert_counts "$got" "$2"
	log_must [ "$got" -gt "$2" ]
}

#
# Run with -w, and stop the run once it has made more than n index
# walks.  A run whose index splits again and again would otherwise
# not end before the test's timeout.
#
function cm_run_most # n
{
	typeset -i n=$1 rc
	typeset i0 now pid

	i0=$(clonedup_kstat index_walks)
	clonedup_assert_counts "$i0"
	zpool clonedup -w $TESTPOOL &
	pid=$!
	while kill -0 $pid 2>/dev/null; do
		now=$(clonedup_kstat index_walks)
		clonedup_assert_counts "$now"
		if ((now - i0 > n)); then
			zpool clonedup -s $TESTPOOL
			clonedup_reap $pid 60
			log_fail "index_walks moved by" \
			    "$((now - i0)), want $n at most"
		fi
		sleep 1
	done
	wait $pid
	rc=$?
	((rc == 0)) || log_fail "zpool clonedup -w exited $rc"
	now=$(clonedup_kstat index_walks)
	clonedup_assert_counts "$now"
	log_note "index_walks moved by $((now - i0)), want $n at most"
	log_must [ $((now - i0)) -le $n ]
}

# A pool for scope and cap, run once, then steps 1 and 2.
function cm_first # scope mem
{
	typeset w m s u

	log_note "clonedup_table=$1, scan_mem_max $2"
	log_must set_tunable64 CLONEDUP_SCAN_MEM_MAX $2
	clonedup_pool_create -O recordsize=8k -o clonedup_table=$1
	clonedup_run

	# 1. a, unique.
	u=$(clonedup_table_field unshared_entries)
	clonedup_assert_counts "$u"
	clonedup_write /$TESTPOOL/a $nblk $bs
	clonedup_sync
	clonedup_run
	[[ $1 != all ]] ||
	    clonedup_table_is unshared_entries $((u + nblk))

	# 2. b, a byte copy of a.
	clonedup_dup /$TESTPOOL/a /$TESTPOOL/b
	clonedup_sync
	w=$(clonedup_walks)
	m=$(clonedup_kstat table_matches)
	s=$(clonedup_kstat spill_bytes)
	u=$(cm_bcloneused)
	if (($2 != 0)); then
		cm_run_most $most
	else
		clonedup_run
	fi
	if [[ $1 == all ]]; then
		if (($2 != 0)); then
			clonedup_walks_moved "$w" 2+ 0 - - -
		else
			clonedup_walks_moved "$w" 1 0 - - -
		fi
		clonedup_kstat_is table_matches $((m + nblk))
		log_must [ $(cm_bcloneused) -gt $u ]
	else
		if (($2 != 0)); then
			clonedup_walks_moved "$w" 2+ 1 1 1 -
			clonedup_kstat_gt spill_bytes $s
		else
			clonedup_walks_moved "$w" 1 1 1 0 -
		fi
		clonedup_kstat_is table_matches $m
	fi
	clonedup_check_shared $TESTPOOL a $TESTPOOL b "$all"
	log_must cmp /$TESTPOOL/a /$TESTPOOL/b
	clonedup_leakcheck
}

# 3. Under dups, c matches through the pick step 2 wrote.
function cm_step3
{
	typeset w m

	clonedup_dup /$TESTPOOL/a /$TESTPOOL/c
	clonedup_sync
	w=$(clonedup_walks)
	m=$(clonedup_kstat table_matches)
	clonedup_run
	clonedup_walks_moved "$w" - 0 - - -
	clonedup_kstat_is table_matches $((m + nblk))
	clonedup_check_shared $TESTPOOL a $TESTPOOL c "$all"
}

# 4. Under dups, a block cloned since the last run gets its entry.
function cm_step4
{
	typeset w m sp e

	clonedup_write /$TESTPOOL/u $nblk $bs
	clonedup_sync
	clonedup_run
	log_must clonefile -f /$TESTPOOL/u /$TESTPOOL/u2
	clonedup_sync
	sp=$(clonedup_kstat table_spilled)
	e=$(clonedup_table_field shared_entries)
	clonedup_assert_counts "$e"
	clonedup_run
	clonedup_kstat_is table_spilled $((sp + nblk))
	clonedup_table_is shared_entries $((e + nblk))

	clonedup_dup /$TESTPOOL/u /$TESTPOOL/u3
	clonedup_sync
	w=$(clonedup_walks)
	m=$(clonedup_kstat table_matches)
	clonedup_run
	clonedup_walks_moved "$w" - 0 - - -
	clonedup_kstat_is table_matches $((m + nblk))
	clonedup_check_shared $TESTPOOL u $TESTPOOL u3 "$all"
}

#
# 5. Under all, a stale entry.  A run between the overwrite and d
# leaves the new blocks at a's place born at or below d's cut, so
# only the key tells the entry is stale.
#
function cm_step5
{
	typeset f k st b

	log_must dd if=/$TESTPOOL/a of=$first bs=$bs status=none
	for f in a b; do
		log_must dd if=/dev/urandom of=/$TESTPOOL/$f bs=$bs \
		    count=$nblk conv=notrunc status=none
	done
	clonedup_sync
	clonedup_run

	log_must dd if=$first of=/$TESTPOOL/d bs=$bs status=none
	clonedup_sync
	k=$(clonedup_kstat key_collisions)
	st=$(clonedup_kstat table_match_stale)
	b=$(cm_bcloneused)
	clonedup_run
	clonedup_kstat_gt table_match_stale $st
	clonedup_kstat_is key_collisions $k
	log_must [ $(cm_bcloneused) -eq $b ]

	log_must dd if=$first of=/$TESTPOOL/e bs=$bs status=none
	clonedup_sync
	clonedup_run
	clonedup_check_shared $TESTPOOL d $TESTPOOL e "$all"
	log_must cmp $first /$TESTPOOL/e
}

#
# 6. Under all, -q's pick does not replace o's entry.  TABLE writes
# an overlay when the changes and the overlay come to an eighth of
# the base or less, so o is small beside what -f put in the base.
#
function cm_step6
{
	typeset ov

	clonedup_write /$TESTPOOL/w $nblk $bs
	clonedup_sync
	clonedup_run -f
	ov=$(clonedup_table_field overlay_entries)
	clonedup_assert_counts "$ov"
	clonedup_write /$TESTPOOL/o $no $bs
	clonedup_sync
	clonedup_run
	cm_field_gt overlay_entries $ov

	clonedup_dup /$TESTPOOL/o /$TESTPOOL/n1
	clonedup_dup /$TESTPOOL/o /$TESTPOOL/n2
	clonedup_sync
	clonedup_run -q
	clonedup_run
	clonedup_check_shared $TESTPOOL o $TESTPOOL n1 "$oall"
	clonedup_check_shared $TESTPOOL o $TESTPOOL n2 "$oall"
}

#
# 7. Under all, a receive's entry in the window does not hide p's.  A
# head with nothing written since its snapshot is never a
# destination, so the received snapshot goes before the run.
#
function cm_step7
{
	typeset lg

	clonedup_write /$TESTPOOL/p $nblk $bs
	clonedup_sync
	clonedup_run -f

	log_must truncate -s $MINVDEVSIZE $vdev
	log_must zpool create -f -O recordsize=8k -O compression=off \
	    $TESTPOOL1 $vdev
	log_must dd if=/$TESTPOOL/p of=/$TESTPOOL1/p bs=$bs \
	    status=none
	log_must zfs snapshot $TESTPOOL1@s
	log_must eval "zfs send $TESTPOOL1@s > $stream"
	destroy_pool $TESTPOOL1

	lg=$(clonedup_table_field log_unshared_entries)
	clonedup_assert_counts "$lg"
	log_must eval "zfs recv -K $TESTPOOL/rcv < $stream"
	clonedup_sync
	cm_field_gt log_unshared_entries $lg
	log_must zfs destroy $TESTPOOL/rcv@s
	clonedup_sync
	clonedup_run
	clonedup_check_shared $TESTPOOL p $TESTPOOL/rcv p "$all"
	log_must cmp /$TESTPOOL/p /$TESTPOOL/rcv/p
}

log_assert "new data matches through the clonedup table"
log_onexit cleanup
log_must save_tunable CLONEDUP_SCAN_MEM_MAX
log_must save_tunable CLONEDUP_TABLE_PRUNE_PCT
log_must save_tunable TXG_TIMEOUT
log_must set_tunable32 CLONEDUP_TABLE_PRUNE_PCT $nopct
# the table phases of a run wait for txgs to turn over
log_must set_tunable32 TXG_TIMEOUT 1

typeset scope mem

for scope in all on; do
	for mem in $cap 0; do
		cm_first $scope $mem
		if ((mem == 0)) && [[ $scope == all ]]; then
			cm_step5
			cm_step6
			cm_step7
		elif ((mem == 0)); then
			cm_step3
			cm_step4
		fi
		clonedup_leakcheck
		destroy_pool $TESTPOOL
	done
done

log_pass "new data matches through the clonedup table"
