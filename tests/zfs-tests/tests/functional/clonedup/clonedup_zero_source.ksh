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
#	An all-zero source in a dataset with clonedup=source stays
#	unpunched, while the zero blocks of other datasets become
#	holes.
#
# STRATEGY:
#	1. Write a file of zeros into a dataset with clonedup=source,
#	   and another into the pool's root dataset.
#	2. Run.  The root's file becomes holes, and the punched count
#	   is its blocks alone.  The source dataset's file keeps every
#	   block where it was, and both files read back as zeros.
#

verify_runnable "global"

log_assert "a zero source under clonedup=source is not punched"
log_onexit clonedup_cleanup

clonedup_pool_create
log_must zfs create -o clonedup=source $TESTPOOL/src
log_must dd if=/dev/zero of=/$TESTPOOL/src/z bs=$CD_BS \
    count=$CD_BLOCKS status=none
log_must dd if=/dev/zero of=/$TESTPOOL/z bs=$CD_BS \
    count=$CD_BLOCKS status=none
clonedup_sync
log_must [ $(du -k /$TESTPOOL/z | cut -f1) -gt 512 ]
typeset before="$(clonedup_file_blocks $TESTPOOL/src z)"
log_note "blocks of src/z: $(echo $before)"
log_must [ $(echo "$before" | wc -l) -eq $CD_BLOCKS ]

clonedup_run
clonedup_sync
clonedup_kstat_is punched $CD_BLOCKS
log_must [ "$(clonedup_file_blocks $TESTPOOL/src z)" = "$before" ]
log_must [ $(du -k /$TESTPOOL/src/z | cut -f1) -gt 512 ]
log_must [ $(du -k /$TESTPOOL/z | cut -f1) -lt 64 ]
clonedup_check_skips 0 0 0 0 0 0
log_must cmp /$TESTPOOL/src/z /$TESTPOOL/z
log_must cmp -n $((CD_BS * CD_BLOCKS)) /$TESTPOOL/z /dev/zero
log_must [ $(stat_size /$TESTPOOL/z) -eq $((CD_BS * CD_BLOCKS)) ]
clonedup_leakcheck

log_pass "a zero source under clonedup=source is not punched"
