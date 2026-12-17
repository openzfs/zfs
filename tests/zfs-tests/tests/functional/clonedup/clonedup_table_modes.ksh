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
#	clonedup_table places the table's entry blocks.  data,sparse
#	keeps them off the special vdev with one copy, and
#	special,full puts them on it with more than one.  zpool
#	clonedup -f rebuilds the table without reading the old one,
#	and -q adds its groups to the table without a table walk.
#
# STRATEGY:
#	1. Create a pool with a special vdev and clonedup_table=on,
#	   write a file and a byte copy, and run.  Every block of the
#	   shared sub-table's base segment has one copy, off the
#	   special vdev.
#	2. Set clonedup_table=special,full and run -f.  Every block
#	   of the base segment has more than one copy, all on the
#	   special vdev.  The run loads no entry, and the table still
#	   names every block.
#	3. Write a second pair and run -q.  table_walks does not move,
#	   and the table names the second pair's blocks too.
#

verify_runnable "global"

function cleanup
{
	log_must restore_tunable TXG_TIMEOUT
	clonedup_cleanup
}

#
# The top-level vdev id of the pool's special vdev.  zpool status -g
# lists it by guid under "special", and zdb -C pairs guids with ids.
#
function tm_special_vdev
{
	typeset guid=$(zpool status -g $TESTPOOL | awk '
	    $1 == "special" { s = 1; next }
	    s && $1 ~ /^[0-9]+$/ { print $1; exit }')

	[[ -n $guid ]] || return 0
	zdb -C $TESTPOOL | awk -v g=$guid '
	    $1 == "id:" { id = $2 }
	    $1 == "guid:" && $2 == g { print id; exit }'
}

#
# For each level 0 block of MOS object seg, its number of copies and
# the vdev of each, as "n v0 v1 ...".
#
function tm_seg_blocks # seg
{
	zdb -dddddd $TESTPOOL $1 | awk '
	    $2 == "L0" {
		n = 0; v = ""
		for (i = 3; i <= NF; i++) {
			if ($i !~ /^[0-9]+:[0-9a-f]+:[0-9a-f]+G?$/)
				break
			split($i, d, ":"); n++; v = v " " d[1]
		}
		print n v
	    }'
}

# Fail unless every block of the base segment has copies that fit
# want (one, or more) and lie on the special vdev or off it.
function tm_check_seg # one|more special|normal
{
	typeset seg=$(clonedup_table_segment shared)
	typeset out
	typeset -i n=0 bad=0 c
	typeset line v

	[[ $seg == +([0-9]) ]] || log_fail "no shared base segment"
	log_note "shared base segment: object $seg"
	out=$(mktemp)
	tm_seg_blocks $seg > $out
	while read c line; do
		log_note "segment block: $c copies, vdevs $line"
		((n += 1))
		if [[ $1 == one ]]; then
			((c == 1)) || ((bad += 1))
		else
			((c > 1)) || ((bad += 1))
		fi
		for v in $line; do
			if [[ $2 == special ]]; then
				[[ $v == $special ]] || ((bad += 1))
			else
				[[ $v != $special ]] || ((bad += 1))
			fi
		done
	done < $out
	rm -f $out
	log_note "$n segment blocks, $bad not $1 copy and $2"
	log_must [ $n -gt 0 -a $bad -eq 0 ]
}

log_assert "clonedup_table places the entry blocks, -f rebuilds" \
    "the table and -q adds to it without a walk"
log_onexit cleanup
log_must save_tunable TXG_TIMEOUT
# the table phases of a run wait for txgs to turn over
log_must set_tunable32 TXG_TIMEOUT 1

typeset -a disks=($(clonedup_disks))
(( ${#disks[@]} >= 2 )) || log_unsupported "needs two disks"
typeset all="$(clonedup_all_blocks)"

log_must zpool create -f -o feature@clonedup=enabled \
    -o clonedup_table=on -O recordsize=128k -O compression=off \
    $TESTPOOL ${disks[0]} special ${disks[1]}
typeset special=$(tm_special_vdev)
log_note "special vdev id: '$special'"
[[ $special == +([0-9]) ]] || log_fail "no special vdev id"

clonedup_write /$TESTPOOL/a
clonedup_dup /$TESTPOOL/a /$TESTPOOL/b
clonedup_sync
clonedup_run
clonedup_table_is shared_entries $CD_BLOCKS
tm_check_seg one normal

log_must zpool set clonedup_table=special,full $TESTPOOL
typeset -i l0=$(clonedup_kstat table_loaded)
clonedup_run -f
tm_check_seg more special
clonedup_kstat_is table_loaded $l0
clonedup_table_is shared_entries $CD_BLOCKS
clonedup_check_shared $TESTPOOL a $TESTPOOL b "$all"

clonedup_write /$TESTPOOL/c
clonedup_dup /$TESTPOOL/c /$TESTPOOL/d
clonedup_sync
typeset -i w0=$(clonedup_kstat table_walks)
clonedup_run -q
clonedup_kstat_is table_walks $w0
clonedup_table_is shared_entries $((2 * CD_BLOCKS))
clonedup_check_shared $TESTPOOL c $TESTPOOL d "$all"
log_must cmp /$TESTPOOL/a /$TESTPOOL/b
log_must cmp /$TESTPOOL/c /$TESTPOOL/d
clonedup_leakcheck

log_pass "clonedup_table places the entry blocks, -f rebuilds" \
    "the table and -q adds to it without a walk"
