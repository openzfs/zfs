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
#	A run with nothing new walks nothing old under either scope of
#	the clonedup table, even straight after -f and with a
#	clonedup=off dataset that has entries.  It makes one index
#	walk from the window.  The walk counters show each walk a run
#	makes.
#
# STRATEGY:
#	Under scope dups and then all, on a pool of 8K records:
#	1. Write files into datasets p and q, and a byte copy of each
#	   file beside it.  With the index capped, -f takes 8 index
#	   walks or more, and the table has an entry for each key.
#	2. With the index capped at 144 KiB, set clonedup=off on q and
#	   run with nothing written: one index walk and no other, no
#	   place kept for -f's clones, and the table keeps q's
#	   entries.
#	3. With prune_pct 0, run with nothing written: one walk from
#	   txg 0 and one table walk, both the prune's, whose records
#	   go to the spill.  The table keeps every entry, q's too,
#	   whose places the prune cannot name.
#	4. With the default cap and prune_pct 10, run -f with q still
#	   off, which leaves q indexed from txg 0, and then run with
#	   nothing written: one index walk and none from txg 0.
#	5. With prune_pct 0, -q makes no walk from txg 0 and no table
#	   walk.  Then -f: its walks from txg 0 are its index and
#	   counting walks.
#

verify_runnable "global"

#
# A table run's index gets an eighth of a cap below 448 KiB.  -f's
# 1024 blocks take about 6 times that at capon under dups, and at
# capall under all, whose seeding places take room in the index
# too, so -f makes 8 partitions.  At cap each half of the prune's
# spill holds 512 of its 1024 records.
#
typeset -ri cap=$((144 * 1024))
typeset -ri capon=$((192 * 1024))
typeset -ri capall=$((288 * 1024))
typeset -ri bs=8192
typeset -ri nfile=2
typeset -ri nblk=128
typeset -ri nkeys=$((2 * nfile * nblk))

function cleanup
{
	log_must restore_tunable CLONEDUP_SCAN_MEM_MAX
	log_must restore_tunable CLONEDUP_TABLE_PRUNE_PCT
	log_must restore_tunable TXG_TIMEOUT
	clonedup_cleanup
}

# The shared and unshared entry counts of the table are the pool's
# keys and 0.
function cd_entries
{
	clonedup_table_is shared_entries $nkeys
	clonedup_table_is unshared_entries 0
}

log_assert "a run with nothing new walks nothing old"
log_onexit cleanup
log_must save_tunable CLONEDUP_SCAN_MEM_MAX
log_must save_tunable CLONEDUP_TABLE_PRUNE_PCT
log_must save_tunable TXG_TIMEOUT
# the table phases of a run wait for txgs to turn over
log_must set_tunable32 TXG_TIMEOUT 1

typeset scope ds w sp sb
typeset -i i capf
typeset -a a b

for scope in on all; do
	log_note "clonedup_table=$scope"
	capf=$capon
	[[ $scope == all ]] && capf=$capall
	log_must set_tunable64 CLONEDUP_SCAN_MEM_MAX $capf
	log_must set_tunable32 CLONEDUP_TABLE_PRUNE_PCT 10
	clonedup_pool_create -O recordsize=8k -o clonedup_table=$scope
	for ds in p q; do
		log_must zfs create $TESTPOOL/$ds
		for ((i = 0; i < nfile; i++)); do
			clonedup_write /$TESTPOOL/$ds/f$i $nblk $bs
			clonedup_dup /$TESTPOOL/$ds/f$i \
			    /$TESTPOOL/$ds/c$i
		done
	done
	clonedup_sync

	# 1. -f indexes in 8 partitions or more.
	w=$(clonedup_walks)
	clonedup_run -f
	clonedup_sync
	clonedup_walks_moved "$w" 8+ - - - -
	cd_entries

	# 2. The run after -f, with q off and nothing written.
	log_must set_tunable64 CLONEDUP_SCAN_MEM_MAX $cap
	log_must zfs set clonedup=off $TESTPOOL/q
	w=$(clonedup_walks)
	sp=$(clonedup_kstat table_spilled)
	clonedup_run
	clonedup_walks_moved "$w" 1 0 0 0 0
	clonedup_kstat_is table_spilled $sp
	cd_entries

	# 3. A prune with nothing written.
	log_must set_tunable32 CLONEDUP_TABLE_PRUNE_PCT 0
	w=$(clonedup_walks)
	sb=$(clonedup_kstat spill_bytes)
	clonedup_run
	clonedup_walks_moved "$w" 1 1 0 0 1
	clonedup_kstat_gt spill_bytes $sb
	cd_entries

	# 4. -f leaves q's lineage from txg 0, and the next run's
	# floor leaves q out.
	log_must set_tunable64 CLONEDUP_SCAN_MEM_MAX 0
	log_must set_tunable32 CLONEDUP_TABLE_PRUNE_PCT 10
	clonedup_run -f
	clonedup_sync
	w=$(clonedup_walks)
	clonedup_run
	clonedup_walks_moved "$w" 1 0 0 0 0

	# 5. -q prunes nothing, and -f's walks are all from txg 0.
	log_must set_tunable32 CLONEDUP_TABLE_PRUNE_PCT 0
	w=$(clonedup_walks)
	clonedup_run -q
	clonedup_walks_moved "$w" - 0 - - 0
	w=$(clonedup_walks)
	clonedup_run -f
	a=($w)
	b=($(clonedup_walks))
	clonedup_assert_counts "${a[@]}" "${b[@]}"
	log_note "-f: index walks $((b[0] - a[0])), counting walks" \
	    "$((b[3] - a[3])), full walks $((b[1] - a[1]))"
	log_must [ $((b[0] - a[0])) -gt 0 ]
	log_must [ $((b[1] - a[1])) -eq \
	    $((b[0] - a[0] + b[3] - a[3])) ]

	for ds in p q; do
		for ((i = 0; i < nfile; i++)); do
			log_must cmp /$TESTPOOL/$ds/f$i \
			    /$TESTPOOL/$ds/c$i
		done
	done
	clonedup_leakcheck
	destroy_pool $TESTPOOL
done

log_pass "a run with nothing new walks nothing old"
