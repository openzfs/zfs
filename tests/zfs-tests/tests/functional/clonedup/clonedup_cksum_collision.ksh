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
#	Two blocks with the same fletcher4 checksum and different data
#	are never cloned.  The apply's compare finds the difference,
#	and the run counts the pair as differing.
#
# STRATEGY:
#	1. Write a file of random blocks and set the five 32-bit words
#	   at CC_OFF in each block to bytes of 0x80.  Copy it byte for
#	   byte, and add 1, -4, 6, -4 and 1 to the first byte of those
#	   words in the copy.  That is a fourth difference, which
#	   changes none of fletcher4's four sums, whether the words
#	   are read little- or big-endian.
#	2. The files differ in five bytes a block, and zdb shows the
#	   same checksum for each block of both.
#	3. A run shares no block, counts every pair as differing and
#	   as a checksum collision, and leaves both files as written.
#

verify_runnable "global"

typeset -ri CC_OFF=65536
typeset -r CC_BASE=$TEST_BASE_DIR/clonedup_cksum_collision
# the three bytes of each word that stay 0x80
typeset -r CC_HI='\x80\x80\x80'

function cleanup
{
	rm -f $CC_BASE.*
	clonedup_cleanup
}

# Write the bytes printf makes of fmt at CC_OFF in every block.
function cc_set # file fmt
{
	typeset -i i

	for ((i = 0; i < CD_BLOCKS; i++)); do
		printf "$2" | dd of=$1 bs=1 \
		    seek=$((i * CD_BS + CC_OFF)) conv=notrunc \
		    status=none || log_fail "cannot write into $1"
	done
}

# The checksums of a file's blocks, one a line in block order.
function cc_cksums # ds file
{
	zdb -vvvvv $1 -O $2 | awk '/ L0 / { print $NF }'
}

log_assert "blocks with equal checksums and different data are" \
    "not cloned"
log_onexit cleanup

clonedup_pool_create -O checksum=fletcher4
clonedup_write /$TESTPOOL/a
cc_set /$TESTPOOL/a \
    "\x80$CC_HI\x80$CC_HI\x80$CC_HI\x80$CC_HI\x80$CC_HI"
clonedup_dup /$TESTPOOL/a /$TESTPOOL/b
cc_set /$TESTPOOL/b \
    "\x81$CC_HI\x7c$CC_HI\x86$CC_HI\x7c$CC_HI\x81$CC_HI"
clonedup_sync
log_must cp /$TESTPOOL/a $CC_BASE.a
log_must cp /$TESTPOOL/b $CC_BASE.b

typeset -i ndiff=$(cmp -l /$TESTPOOL/a /$TESTPOOL/b | wc -l)
log_note "a and b differ in $ndiff bytes"
log_must [ $ndiff -eq $((5 * CD_BLOCKS)) ]
typeset ca=$(cc_cksums $TESTPOOL a)
typeset cb=$(cc_cksums $TESTPOOL b)
log_note "checksums of a: $(echo $ca)"
log_note "checksums of b: $(echo $cb)"
log_must [ $(echo "$ca" | grep -c '^cksum=') -eq $CD_BLOCKS ]
log_must [ "$ca" = "$cb" ]

clonedup_run
clonedup_check_skips 0 0 0 $CD_BLOCKS 0 0
clonedup_jstat_is clonedup_applied 0
clonedup_kstat_is cksum_collisions $CD_BLOCKS
clonedup_check_shared $TESTPOOL a $TESTPOOL b ""
log_must cmp /$TESTPOOL/a $CC_BASE.a
log_must cmp /$TESTPOOL/b $CC_BASE.b
clonedup_leakcheck

log_pass "blocks with equal checksums and different data are" \
    "not cloned"
