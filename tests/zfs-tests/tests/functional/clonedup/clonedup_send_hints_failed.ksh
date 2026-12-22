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
#	send_hints counts the hints a send wrote into its stream.  A
#	send that fails counts none of the hints its read thread found
#	ahead of what it wrote.
#
# STRATEGY:
#	1. Write 32 blocks to hsrc/a, clone them into out/a, snapshot
#	   hsrc and run, so the table names hsrc@s for out/a's blocks.
#	   Snapshot out.
#	2. Send out@1 -k to a file.  send_hints must grow by 8 or
#	   more.
#	3. Take a record boundary next to a quarter of that stream,
#	   and count the hint records before it with zstream dump.
#	4. Send it -k again to a file that ulimit -f ends at that
#	   boundary.  Zeros ahead of the stream put the boundary on a
#	   512-byte block.  The send must fail, the file must hold the
#	   stream up to the boundary, and send_hints must grow by the
#	   count from step 3.  On Linux, libzfs_core writes the stream
#	   to a file through a 16-page pipe of its own, so the send
#	   can write one pipeful past the boundary.  The count is
#	   exact only if that cannot finish the 128K record after the
#	   boundary, so with pages over 8K the test is unsupported.
#	   The send runs without ZFS_SET_PIPE_MAX, which would grow
#	   the pipe.  FreeBSD writes straight to the file.
#

verify_runnable "global"

typeset -r SH_BASE=$TEST_BASE_DIR/clonedup_sh

function cleanup
{
	rm -f $SH_BASE.*
	clonedup_cleanup
}

# The header and payload bytes of the records zstream dump reads from
# the first n bytes of the whole stream.  A record the cut splits
# counts in full or not at all, so this is a record boundary, and it
# is n only when n is one.
function sh_records # n
{
	head -c $1 $SH_BASE.full | zstream dump 2>/dev/null | awk '
	    /Total payload size =/ { p = $5 }
	    /Total header overhead =/ { h = $5 }
	    END { print h + p }'
}

# The hint records in the first n bytes of the whole stream.
function sh_hints # n
{
	head -c $1 $SH_BASE.full | zstream dump -v 2>/dev/null |
	    grep -c '^ *hint refguid'
}

if is_linux; then
	typeset -i pipe
	((pipe = 16 * $(getconf PAGESIZE)))
	(( pipe <= CD_BS )) || log_unsupported "libzfs_core's pipe" \
	    "of $pipe bytes can hold a whole hint record"
fi

log_assert "a failed send counts only the hints it wrote"
log_onexit cleanup

clonedup_pool_create -o clonedup_table=on
log_must zfs create $TESTPOOL/hsrc
log_must zfs create $TESTPOOL/out
clonedup_write /$TESTPOOL/hsrc/a 32
clonedup_sync
log_must clonefile -f /$TESTPOOL/hsrc/a /$TESTPOOL/out/a 0 0 \
    $((32 * CD_BS))
clonedup_sync
log_must zfs snapshot $TESTPOOL/hsrc@s
clonedup_run
log_must zfs snapshot $TESTPOOL/out@1

typeset -i h0=$(clonedup_kstat send_hints)
log_must eval "zfs send -k $TESTPOOL/out@1 > $SH_BASE.full"
typeset -i h1=$(clonedup_kstat send_hints)
log_note "a whole send counted $((h1 - h0)) hints"
log_must [ $((h1 - h0)) -ge 8 ]

typeset -i whole=$(wc -c < $SH_BASE.full)
typeset -i cut=$(sh_records $((whole / 4)))
typeset -i bound=$(sh_hints $cut)
log_note "$bound hint records end by byte $cut of $whole"
log_must [ $(sh_records $cut) -eq $cut ]
log_must [ $bound -ge 1 ]
log_must [ $bound -lt $((h1 - h0)) ]

typeset -i pad
((pad = 512 - cut % 512))
(
	trap '' XFSZ
	unset ZFS_SET_PIPE_MAX
	ulimit -f $(((pad + cut) / 512))
	{
		head -c $pad /dev/zero
		zfs send -k $TESTPOOL/out@1
		echo $? > $SH_BASE.rc
	} > $SH_BASE.part
)
typeset -i h2=$(clonedup_kstat send_hints)
log_note "the send exited $(<$SH_BASE.rc) and counted" \
    "$((h2 - h1)) hints"
log_mustnot [ "$(<$SH_BASE.rc)" = "0" ]
log_must [ $(wc -c < $SH_BASE.part) -eq $((pad + cut)) ]
typeset got=$(tail -c +$((pad + 1)) $SH_BASE.part | cksum)
typeset want=$(head -c $cut $SH_BASE.full | cksum)
log_must [ "$got" = "$want" ]
log_must [ $((h2 - h1)) -eq $bound ]

log_pass "a failed send counts only the hints it wrote"
