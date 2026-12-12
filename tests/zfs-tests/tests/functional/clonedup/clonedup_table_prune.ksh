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
#	The clonedup table's prune walk runs only once the churn since
#	the last prune reaches zfs_clonedup_table_prune_pct percent of
#	what the pool held then.  The churn sums what each run freed.
#	n, the new data a run's walk finds, counts the data of
#	clonedup=off datasets and of blocks that only clones hold.  f,
#	what a run's apply frees, keeps the copies the apply clones
#	from counting as churn.  A new copy takes a stale entry over
#	and joins the old copy at the next prune.  Under scope dups a
#	due prune rides the run's matching walk.
#
# STRATEGY:
#	Under scope all, write four files of 16 MiB and a byte copy
#	of two of them, run -f, cap the index at 144 KiB, and prune
#	with prune_pct 0.  prune_alloc is then the unique data, and
#	every percentage below is of it.  prune_pct is 10 from here
#	on unless a step says otherwise.
#	1. Cut 5% from a file with no copy and run: no table walk,
#	   and table_churn from 4 to 6 percent.
#	2. Write 6% into a clonedup=off dataset and 7% into x, clone x
#	   to y and z, remove x and cut 8% more.  The churn reaches 13
#	   percent, so the run prunes: one walk from txg 0 and one
#	   table walk, whose records go to the spill.  The table loses
#	   the cut blocks' entries, and table_churn reads 0.
#	3. Write 20% as copies of old data, clone a block of every
#	   MiB of them to side files, and run twice.  The first run
#	   clones the copies, with BRT lookups for f, and neither
#	   run prunes.
#	4. Write f and run, clone f to f2 and run, so the entry names
#	   f.  Remove f.  g, a copy of f2, takes the stale entry over
#	   and stays apart.  A prune then clones g and f2 together and
#	   leaves no takeover list.
#	5. Under scope dups at the default cap, set up the same way,
#	   cut 11%, write u, x and x2, a byte copy of x, and run.  The
#	   prune rides the matching walk: one walk from txg 0, and the
#	   table keeps x's new entries.
#

verify_runnable "global"

#
# At the small cap a prune's records pass a half of its spill.  The
# 7% of step 2 fit S, about 120 blocks there.
#
typeset -ri cap=$((144 * 1024))
typeset -ri rs=$((128 * 1024))
typeset -ri fblk=128
typeset -ri nsmall=4
typeset -r fall="$(clonedup_all_blocks $fblk)"
typeset -r sall="$(clonedup_all_blocks $nsmall)"
typeset -i pa=0 u=0 k1=0

function cleanup
{
	log_must restore_tunable CLONEDUP_SCAN_MEM_MAX
	log_must restore_tunable CLONEDUP_TABLE_PRUNE_PCT
	log_must restore_tunable TXG_TIMEOUT
	clonedup_cleanup
}

function cp_bcloneused
{
	zpool get -Hpo value bcloneused $TESTPOOL
}

# Sync the frees of a delete before the next run.
function cp_settle
{
	clonedup_sync
	log_must zpool wait -t free $TESTPOOL
	clonedup_sync
}

# Read prune_alloc from the table's root into pa.
function cp_alloc
{
	typeset v=$(clonedup_table_field prune_alloc)

	clonedup_assert_counts "$v"
	log_note "prune_alloc $v bytes"
	log_must [ "$v" -gt 0 ]
	pa=$v
}

# The blocks that make pct percent of pa, rounded up.
function cp_blocks # pct
{
	print -r -- $(( (pa * $1 + 100 * rs - 1) / (100 * rs) ))
}

#
# The BRT lookups for f of the last apply since mark, from its
# message "f is ... after the apply of partition ..., with N BRT
# lookups".
#
function cp_lookups # mark
{
	clonedup_dbgmsg_new "after the apply of partition" $1 |
	    tail -1 | awk '{
		for (i = 2; i <= NF; i++)
			if ($i == "BRT") print $(i - 1)
	    }'
}

# Leave the first keep blocks of a file.
function cp_cut # file keep
{
	log_must truncate -s $(($2 * rs)) $1
}

# A pool for scope and cap, filled, -f, and pruned.
function cp_setup # scope mem
{
	typeset i

	log_note "clonedup_table=$1, scan_mem_max $2"
	# -f indexes in one partition at the default cap
	log_must set_tunable64 CLONEDUP_SCAN_MEM_MAX 0
	log_must set_tunable32 CLONEDUP_TABLE_PRUNE_PCT 10
	clonedup_pool_create -o clonedup_table=$1
	for i in 0 1; do
		clonedup_write /$TESTPOOL/h$i $fblk $rs
		clonedup_dup /$TESTPOOL/h$i /$TESTPOOL/c$i
		clonedup_write /$TESTPOOL/s$i $fblk $rs
	done
	clonedup_sync
	clonedup_run -f
	clonedup_sync
	log_must set_tunable64 CLONEDUP_SCAN_MEM_MAX $2
	for i in 0 1; do
		clonedup_check_shared $TESTPOOL h$i $TESTPOOL c$i \
		    "$fall"
	done
	# no run before step 1 leaves churn, whatever -f's f was
	log_must set_tunable32 CLONEDUP_TABLE_PRUNE_PCT 0
	clonedup_run
	log_must set_tunable32 CLONEDUP_TABLE_PRUNE_PCT 10
	cp_alloc
}

# 1. 5% cut is churn below the threshold.
function cp_step1
{
	typeset w ch v

	k1=$(cp_blocks 5)
	v=$(clonedup_table_field unshared_entries)
	clonedup_assert_counts "$v"
	u=$v
	cp_cut /$TESTPOOL/s0 $((fblk - k1))
	cp_settle
	w=$(clonedup_walks)
	clonedup_run
	clonedup_walks_moved "$w" 1 0 0 0 0
	ch=$(clonedup_kstat table_churn)
	clonedup_assert_counts "$ch"
	log_note "table_churn $ch bytes, $((ch * 100 / pa)) percent"
	log_must [ $((ch * 100)) -ge $((4 * pa)) ]
	log_must [ $((ch * 100)) -le $((6 * pa)) ]
}

# 2. n counts the off dataset and the blocks only clones hold.
function cp_step2
{
	typeset w sb
	typeset -i koff=$(cp_blocks 6) kx=$(cp_blocks 7)
	typeset -i k2=$(cp_blocks 8)

	log_must zfs create -o clonedup=off $TESTPOOL/off
	clonedup_write /$TESTPOOL/off/n $koff $rs
	log_must zfs create $TESTPOOL/x
	clonedup_write /$TESTPOOL/x/x $kx $rs
	clonedup_sync
	log_must clonefile -f /$TESTPOOL/x/x /$TESTPOOL/x/y
	log_must clonefile -f /$TESTPOOL/x/x /$TESTPOOL/x/z
	clonedup_sync
	log_must rm /$TESTPOOL/x/x
	cp_cut /$TESTPOOL/s1 $((fblk - k2))
	cp_settle
	clonedup_check_shared $TESTPOOL/x y $TESTPOOL/x z \
	    "$(clonedup_all_blocks $kx)"

	w=$(clonedup_walks)
	sb=$(clonedup_kstat spill_bytes)
	clonedup_run
	clonedup_walks_moved "$w" - 1 - - 1
	clonedup_kstat_gt spill_bytes $sb
	clonedup_table_is unshared_entries $((u - k1 - k2))
	clonedup_kstat_is table_churn 0
}

#
# 3. f keeps the copies the first run clones from counting.  A clone
# of a block from every MiB of the copies puts a BRT entry in each
# 16 MiB range they fill, so f reads the BRT for each copy's block.
#
function cp_step3
{
	typeset w b mark lk
	typeset -i k i j n left
	typeset -a nb

	cp_alloc
	k=$(cp_blocks 20)
	for ((i = 0, left = k; left > 0; i++, left -= n)); do
		((n = left < fblk ? left : fblk))
		nb[i]=$n
		log_must dd if=/$TESTPOOL/h$i of=/$TESTPOOL/d$i \
		    bs=$rs count=$n status=none
	done
	clonedup_sync
	b=$(cp_bcloneused)
	for ((i = 0; i < ${#nb[@]}; i++)); do
		for ((j = 0; j < nb[i]; j += 8)); do
			log_must clonefile -f /$TESTPOOL/d$i \
			    /$TESTPOOL/e$i $((j * rs)) \
			    $((j / 8 * rs)) $rs
		done
	done
	clonedup_sync
	log_must [ $(cp_bcloneused) -gt $b ]

	mark=$(clonedup_dbgmsg_mark)
	w=$(clonedup_walks)
	clonedup_run
	lk=$(cp_lookups $mark)
	log_note "the apply's BRT lookups: '$lk'"
	clonedup_assert_counts "$lk"
	log_must [ "$lk" -gt 0 ]
	for ((i = 0; i < ${#nb[@]}; i++)); do
		clonedup_check_shared $TESTPOOL h$i $TESTPOOL d$i \
		    "$(clonedup_all_blocks ${nb[i]})"
	done
	clonedup_run
	clonedup_walks_moved "$w" - - - - 0
}

# 4. Under all, g takes a stale entry over and joins f2 at the prune.
function cp_step4
{
	typeset e tk b

	clonedup_write /$TESTPOOL/f $nsmall $rs
	clonedup_sync
	clonedup_run
	e=$(clonedup_table_field shared_entries)
	clonedup_assert_counts "$e"
	log_must clonefile -f /$TESTPOOL/f /$TESTPOOL/f2
	clonedup_sync
	clonedup_run
	clonedup_table_is shared_entries $((e + nsmall))
	log_must rm /$TESTPOOL/f
	cp_settle

	clonedup_dup /$TESTPOOL/f2 /$TESTPOOL/g
	clonedup_sync
	tk=$(clonedup_kstat table_takeovers)
	clonedup_run
	clonedup_kstat_gt table_takeovers $tk
	clonedup_check_shared $TESTPOOL f2 $TESTPOOL g ""

	log_must set_tunable32 CLONEDUP_TABLE_PRUNE_PCT 0
	b=$(cp_bcloneused)
	clonedup_run
	log_must set_tunable32 CLONEDUP_TABLE_PRUNE_PCT 10
	log_must [ $(cp_bcloneused) -gt $b ]
	clonedup_check_shared $TESTPOOL f2 $TESTPOOL g "$sall"
	clonedup_table_is takeover_count 0
	log_must cmp /$TESTPOOL/f2 /$TESTPOOL/g
}

# 5. Under dups, a due prune rides the run's matching walk.
function cp_step5
{
	typeset w e
	typeset -i k=$(cp_blocks 11)

	cp_cut /$TESTPOOL/s0 $((fblk - k))
	clonedup_write /$TESTPOOL/u $nsmall $rs
	clonedup_write /$TESTPOOL/x $nsmall $rs
	clonedup_dup /$TESTPOOL/x /$TESTPOOL/x2
	cp_settle
	e=$(clonedup_table_field shared_entries)
	clonedup_assert_counts "$e"
	w=$(clonedup_walks)
	clonedup_run
	clonedup_walks_moved "$w" 1 1 1 0 1
	clonedup_table_is shared_entries $((e + nsmall))
	clonedup_check_shared $TESTPOOL x $TESTPOOL x2 "$sall"
	log_must cmp /$TESTPOOL/x /$TESTPOOL/x2
}

log_assert "the clonedup table prunes only past its threshold"
log_onexit cleanup
log_must save_tunable CLONEDUP_SCAN_MEM_MAX
log_must save_tunable CLONEDUP_TABLE_PRUNE_PCT
log_must save_tunable TXG_TIMEOUT
# the table phases of a run wait for txgs to turn over
log_must set_tunable32 TXG_TIMEOUT 1

cp_setup all $cap
cp_step1
cp_step2
cp_step3
cp_step4
clonedup_leakcheck
destroy_pool $TESTPOOL

cp_setup on 0
cp_step5
clonedup_leakcheck
destroy_pool $TESTPOOL

log_pass "the clonedup table prunes only past its threshold"
