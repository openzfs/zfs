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
# Description:
# Verify that every copy of a gang child allocates only the space its
# data needs, even when its copies got different amounts of space.
#
# Strategy:
# 1. Create a pool on file vdevs with ashift=12, and a dataset with
#    copies=2 and compression off.
# 2. Force 128K blocks to gang, so that the second copy of each block's
#    first gang child gets less space than the first copy.
# 3. Write a file and, for each of its gang blocks, read the gang header.
# 4. Verify that the asize of every copy of every gang child equals its
#    psize.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/gang_blocks/gang_blocks.kshlib

verify_runnable "global"

log_assert "Every copy of a gang child allocates only the space it needs."

log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $FILE_VDEVS
log_must zpool create -f -o ashift=12 \
	-o feature@dynamic_gang_header=disabled $TESTPOOL $FILE_VDEVS
log_must zfs create -o recordsize=128k -o compression=off -o copies=2 \
	$TESTPOOL/$TESTFS
mountpoint=$(get_prop mountpoint $TESTPOOL/$TESTFS)

#
# Gang every 128K block. With 3-pointer gang headers (dynamic gang
# headers are disabled), its first gang child is allocated with a size
# range of 44K (a third of 128K, rounded up) to 128K. 44K is below the
# 64K+1 threshold, so the child isn't ganged itself; forced ganging
# halves each copy's range instead, to no less than the threshold. The
# first copy gets 88K (86K rounded up to whole sectors), and the second,
# whose range ends there, gets 68K. The child's psize is then 68K.
#
log_must set_tunable64 METASLAB_FORCE_GANGING 65537
log_must set_tunable32 METASLAB_FORCE_GANGING_PCT 100

log_must dd if=/dev/urandom of=$mountpoint/file bs=128k count=16
log_must zpool sync $TESTPOOL

typeset -i ganged=0 checked=0
for dva in $(get_blocks_filter $TESTPOOL/$TESTFS file L0 | \
    sed 's/.*L0 \([^ ]*\).*/\1/' | grep 'G$'); do
	ganged=$((ganged + 1))
	read_gang_header $TESTPOOL $dva 1000 | grep -v HOLE | \
	    grep 'DVA\[1\]' | grep -v gang | while read -r child; do
		checked=$((checked + 1))
		psize=$(echo "$child" | \
		    sed 's/.* size=[0-9a-f]*L\/\([0-9a-f]*\)P.*/\1/')
		for asize in $(echo "$child" | \
		    grep -o 'DVA\[[0-9]\]=<[0-9]*:[0-9a-f]*:[0-9a-f]*>' | \
		    sed 's/.*:\([0-9a-f]*\)>/\1/'); do
			[[ "$asize" == "$psize" ]] || log_fail \
			    "gang child asize $asize != psize $psize: $child"
		done
	done
done

(( ganged == 16 )) || log_fail "$ganged of 16 blocks ganged"
(( checked > 0 )) || log_fail "no gang children with two copies"
log_note "checked $checked gang children of $ganged gang blocks"

log_pass "Every copy of a gang child allocates only the space it needs."
