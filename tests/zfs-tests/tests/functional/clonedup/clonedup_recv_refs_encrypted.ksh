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
#	zfs receive into an encrypted dataset clones the block a
#	DRR_CLONE record names in the from-snapshot.  Reading a file
#	with indirect blocks decrypts its dnode block through the
#	from-snapshot's key mapping, which the receive creates when
#	it holds the from-snapshot with its key.  Without that
#	mapping the read fails once the ARC has no decrypted copy of
#	the dnode block.
#
# STRATEGY:
#	1. Write o, RE_N blocks, in src with dnodesize=16k, so that
#	   no other object shares o's dnode block.  Snapshot src@s
#	   and receive it as enc/dst, an encrypted dataset.
#	2. Clone o into p, snapshot src@s2 and send -k -i @s @s2.  p
#	   goes out as DRR_CLONE records into the from-snapshot.
#	3. Export and import the pool, so that no decrypted copy of
#	   o's dnode block is cached, and load the key.
#	4. Receive the incremental.  It must succeed, p must read as
#	   in src and share every block with o, and zdb must find no
#	   leak.
#

verify_runnable "global"

typeset -ri RE_N=4
typeset full=$TEST_BASE_DIR/clonedup_recv_refs_encrypted.full
typeset incr=$TEST_BASE_DIR/clonedup_recv_refs_encrypted.incr
typeset pass=password

function cleanup
{
	clonedup_cleanup
	rm -f $full $incr
}

log_assert "an encrypted receive clones from the from-snapshot"
log_onexit cleanup

typeset d nc

clonedup_pool_create
log_must zfs create -o dnodesize=16k $TESTPOOL/src
log_must eval "echo $pass | zfs create -o encryption=on" \
    "-o keyformat=passphrase $TESTPOOL/enc"
clonedup_write /$TESTPOOL/src/o $RE_N
clonedup_sync
log_must zfs snapshot $TESTPOOL/src@s
log_must eval "zfs send $TESTPOOL/src@s > $full"
log_must eval "zfs recv $TESTPOOL/enc/dst < $full"

log_must clonefile -f /$TESTPOOL/src/o /$TESTPOOL/src/p
clonedup_sync
log_must zfs snapshot $TESTPOOL/src@s2
log_must eval "zfs send -k -i @s $TESTPOOL/src@s2 > $incr"
nc=$(zstream dump $incr |
    awk '/Total DRR_CLONE records/ { print $5 }')
log_note "DRR_CLONE records: $nc"
log_must [ "$nc" = $RE_N ]

log_must zpool export $TESTPOOL
log_must zpool import $TESTPOOL
log_must eval "echo $pass | zfs load-key $TESTPOOL/enc"
log_must eval "zfs recv -F $TESTPOOL/enc/dst < $incr"
for d in enc enc/dst; do
	ismounted $TESTPOOL/$d || log_must zfs mount $TESTPOOL/$d
done
log_must cmp /$TESTPOOL/src/p /$TESTPOOL/enc/dst/p
clonedup_check_shared $TESTPOOL/enc/dst o $TESTPOOL/enc/dst p \
    "0 1 2 3" $pass
clonedup_leakcheck

log_pass "an encrypted receive clones from the from-snapshot"
