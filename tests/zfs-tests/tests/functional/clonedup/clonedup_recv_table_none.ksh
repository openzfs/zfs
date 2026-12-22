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
#	Without a clonedup table, zfs receive -K does what -k does.
#	It clones the stream's duplicates onto each other, warns about
#	nothing, walks no snapshot and looks nothing up.
#
# STRATEGY:
#	1. Make a pool with clonedup_table=off, and send a dataset
#	   that holds a file and a byte copy of it.
#	2. Receive with -K. The copies share their blocks, the receive
#	   writes nothing to standard error, match_walks stays where
#	   it was, table_lookups stays 0 and the pool has no table.
#

verify_runnable "global"

typeset stream=$TEST_BASE_DIR/cd_none.$$

function cleanup
{
	rm -f $stream
	clonedup_cleanup
}

log_assert "zfs receive -K without a table does what -k does"
log_onexit cleanup

clonedup_pool_create -o clonedup_table=off
log_must zfs create $TESTPOOL/src
clonedup_write /$TESTPOOL/src/a
clonedup_dup /$TESTPOOL/src/a /$TESTPOOL/src/b
clonedup_sync
log_must zfs snapshot $TESTPOOL/src@1
log_must eval "zfs send $TESTPOOL/src@1 > $stream"

typeset -i mw=$(clonedup_kstat match_walks)
typeset -i runs=$(clonedup_kstat recv_runs)
typeset err
err=$(zfs recv -K $TESTPOOL/rcv < $stream 2>&1 >/dev/null) ||
    log_fail "zfs recv -K failed: $err"
[[ -z $err ]] || log_fail "zfs recv -K printed: $err"
clonedup_sync

clonedup_kstat_is recv_runs $((runs + 1))
clonedup_kstat_is match_walks $mw
clonedup_kstat_is table_lookups 0
clonedup_kstat_is recv_table_clones 0
clonedup_table_exists && log_fail "a receive made a table"
clonedup_check_shared $TESTPOOL/rcv a $TESTPOOL/rcv b \
    "$(clonedup_all_blocks)"
log_must cmp /$TESTPOOL/src/a /$TESTPOOL/rcv/b

log_pass "zfs receive -K without a table does what -k does"
