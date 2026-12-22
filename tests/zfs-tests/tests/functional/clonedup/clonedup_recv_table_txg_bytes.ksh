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
#	One receive's table write puts at most
#	zfs_clonedup_table_txg_bytes into a txg.  A write that needs
#	more waits for the txg to turn over on its own and goes on in
#	the next one, and every entry still goes in.
#
# STRATEGY:
#	1. Set zfs_txg_timeout to 1 and zfs_clonedup_table_txg_bytes
#	   to 32 KiB, two blocks of table entries.
#	2. Receive with -k a stream of a file of 2048 4K blocks and a
#	   byte copy, so the write is 2048 entries, four blocks and a
#	   fence, into a pool whose table is empty.
#	3. The debug log says the write waited for at least two txgs
#	   to turn over and put at most 32 KiB and one more block
#	   into one.  The table has 2048 entries, table_appends has
#	   gone up by one and table_append_lost has not moved.
#

verify_runnable "global"

typeset stream=$TEST_BASE_DIR/cd_txgbytes.$$
typeset -i nblk=2048 limit=32768

function cleanup
{
	log_must restore_tunable CLONEDUP_TABLE_TXG_BYTES
	log_must restore_tunable TXG_TIMEOUT
	rm -f $stream
	clonedup_cleanup
}

log_assert "a receive's table write takes at most its share of a txg"
log_onexit cleanup
log_must save_tunable CLONEDUP_TABLE_TXG_BYTES
log_must save_tunable TXG_TIMEOUT
log_must set_tunable32 TXG_TIMEOUT 1

clonedup_pool_create -o clonedup_table=on
log_must zfs create -o recordsize=4k $TESTPOOL/src
clonedup_write /$TESTPOOL/src/f $nblk 4096
log_must dd if=/$TESTPOOL/src/f of=/$TESTPOOL/src/f2 bs=4k status=none
clonedup_sync
log_must zfs snapshot $TESTPOOL/src@1
log_must eval "zfs send $TESTPOOL/src@1 > $stream"
log_must zfs destroy -r $TESTPOOL/src
clonedup_table_exists && log_fail "the pool has a table already"

typeset pat="a receive's table write of"
typeset n0=$(clonedup_dbgmsg_mark)
typeset -i a0=$(clonedup_kstat table_appends)
typeset -i l0=$(clonedup_kstat table_append_lost)
log_must set_tunable64 CLONEDUP_TABLE_TXG_BYTES $limit
log_must eval "zfs recv -k $TESTPOOL/dst < $stream"
clonedup_sync

typeset msg=$(clonedup_dbgmsg_new "$pat" $n0 | tail -1)
[[ -n $msg ]] || log_fail "the write never waited for a txg"
log_note "$msg"
typeset waits=${msg##*waited for }
waits=${waits%% txgs*}
typeset most=${msg##*at most }
most=${most%% bytes*}
clonedup_assert_counts "$waits" "$most"
(( waits >= 2 )) || log_fail "the write waited for $waits txgs"
(( most <= limit + 16384 )) ||
    log_fail "one txg took $most bytes of the write"

clonedup_table_is shared_entries $nblk
clonedup_kstat_is table_appends $((a0 + 1))
clonedup_kstat_is table_append_lost $l0
log_must cmp /$TESTPOOL/dst/f /$TESTPOOL/dst/f2
log_must set_tunable32 TXG_TIMEOUT 5
clonedup_leakcheck

log_pass "a receive's table write takes at most its share of a txg"
