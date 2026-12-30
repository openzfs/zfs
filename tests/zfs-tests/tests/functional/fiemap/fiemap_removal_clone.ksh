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
# Copyright (c) 2026 by the OpenZFS project.  All rights reserved.
#

. $STF_SUITE/tests/functional/fiemap/fiemap.kshlib

#
# DESCRIPTION:
#	After a device removal FIEMAP reports the new address of moved
#	blocks when there are clones nearby, and of every copy.
#
# STRATEGY:
#	The BRT can tell only for a region of a vdev whether it holds
#	cloned blocks.  A few moved blocks can be split, and are UNKNOWN.
#
#	1. Write three files in turns across two disks, so that every
#	   region has blocks of each: one that is cloned afterwards, one
#	   that is not, and one with copies=2.
#	2. Remove the second disk.
#	3. At least 7 of 8 blocks that were on it have an address now, in
#	   each file, and for copies=2 in the map with all copies.
#	4. Blocks read back with zdb from the address reported hold the
#	   data of the file.
#

verify_runnable "global"

claim="FIEMAP reports the address of moved blocks near a clone."
log_assert $claim

typeset tmp=$TEST_BASE_DIR/fiemap_removal_clone.$$

function cleanup
{
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
	rm -f $tmp.moved $tmp.after $tmp.disk $tmp.file
}
log_onexit cleanup

set -A d $DISKS
if (( ${#d[@]} < 2 )); then
	log_unsupported "Needs at least two disks"
fi

log_must zpool create -O recordsize=128k -O compression=off \
    $TESTPOOL ${d[0]} ${d[1]}
log_must zfs create -o copies=2 $TESTPOOL/two

typeset vdev1=9223372036854775808
typeset cloned=/$TESTPOOL/cloned plain=/$TESTPOOL/plain
typeset copies=/$TESTPOOL/two/copies

typeset -i i
for (( i = 0; i < 8; i++ )); do
	for f in $cloned $plain $copies; do
		log_must dd if=/dev/urandom of=$f bs=1M count=2 \
		    seek=$((i * 2)) conv=notrunc status=none
	done
	log_must sync_pool $TESTPOOL
done
log_must clonefile -r $cloned /$TESTPOOL/clone 0 0 16777216
log_must sync_pool $TESTPOOL

# Count the blocks on the second disk, in each file.
function on_vdev1
{
	fiemap -N "$@" | awk -v vdev1=$vdev1 \
	    '$1 == "ext" && $3 >= vdev1 { n++ } END { print n + 0 }'
}
function nr_blocks
{
	fiemap -N "$@" | grep -c '^ext '
}
typeset -i all_cloned=$(nr_blocks $cloned)
typeset -i all_plain=$(nr_blocks $plain)
typeset -i all_copies=$(nr_blocks -C $copies)
log_must test $all_cloned -eq 128 -a $all_plain -eq 128 -a $all_copies -eq 256
typeset -i n_cloned=$(on_vdev1 $cloned)
typeset -i n_plain=$(on_vdev1 $plain)
typeset -i n_copies=$(on_vdev1 -C $copies)
log_note "on the second disk: $n_cloned, $n_plain, $n_copies blocks"
log_must test $n_cloned -ge 16 -a $n_plain -ge 16 -a $n_copies -ge 32
fiemap -N $plain | awk -v vdev1=$vdev1 \
    '$1 == "ext" && $3 >= vdev1 { print $2 }' >$tmp.moved

if ! zpool remove $TESTPOOL ${d[1]} 2>/dev/null; then
	log_unsupported "Pool layout does not support device removal"
fi
log_must zpool wait -t remove $TESTPOOL
log_must sync_pool $TESTPOOL

typeset -i failed=0
function check_unknown # blocks, blocks that moved, fiemap arguments
{
	typeset -i all=$1 moved=$2
	shift 2
	log_must test $(nr_blocks "$@") -eq $all
	typeset -i unknown=$(fiemap -N "$@" | grep '^ext ' | grep -cw unknown)
	log_note "fiemap $*: $unknown of $moved moved blocks unknown"
	(( unknown * 8 <= moved )) || (( failed++ ))
	log_must test $(on_vdev1 "$@") -eq 0
}
check_unknown $all_plain $n_plain $plain
check_unknown $all_cloned $n_cloned $cloned
check_unknown $all_copies $n_copies -C $copies
(( failed == 0 )) || log_fail "Moved blocks have no address in $failed files"

# Read some of the moved blocks from the address reported.
fiemap -N $plain | grep '^ext ' | grep -vw unknown | awk '
    NR == FNR { moved[$1] = 1; next }
    $2 in moved { print $2, $3 }' $tmp.moved - >$tmp.after
typeset -i checked=0
while read -r logical physical; do
	(( checked++ % 4 == 0 )) || continue
	log_must eval "zdb -R $TESTPOOL \
	    0:$(printf %x $physical):20000:r >$tmp.disk 2>/dev/null"
	log_must dd if=$plain of=$tmp.file bs=128k count=1 \
	    skip=$((logical / 131072)) status=none
	log_must cmp $tmp.disk $tmp.file
done <$tmp.after
log_must test $checked -ge 14

log_must eval "zpool status -x $TESTPOOL | grep -q 'is healthy'"
log_pass $claim
