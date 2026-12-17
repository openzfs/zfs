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
#	Before it takes its snapshot, zfs receive -k clones the
#	received blocks onto each other without looking at the rest
#	of the pool.  Without it the receive stores a second copy.
#	An incremental with -k clones the duplicates it brings, and
#	the next incremental still applies because the head was
#	never modified after its snapshot.
#

verify_runnable "global"

log_assert \
    "zfs receive -k clones received blocks before the snapshot"
log_onexit clonedup_cleanup
typeset all="$(clonedup_all_blocks)"

clonedup_pool_create
log_must zfs create $TESTPOOL/src
clonedup_write /$TESTPOOL/src/f
clonedup_dup /$TESTPOOL/src/f /$TESTPOOL/src/f2
clonedup_sync
log_must zfs snapshot $TESTPOOL/src@1

# get_same_blocks reads through zdb, so every check below needs the
# clones on disk, not merely committed.
#
# a plain receive stores every copy again
log_must eval "zfs send $TESTPOOL/src@1 | zfs recv $TESTPOOL/plain"
clonedup_sync
clonedup_check_shared $TESTPOOL/src f $TESTPOOL/plain f ""
clonedup_check_shared $TESTPOOL/plain f $TESTPOOL/plain f2 ""
clonedup_kstat_is recv_runs 0

# -k: the stream's duplicates share each other, and the pool is not
# consulted.  The clones go out in batches, not a transaction each.
typeset -i batches=$(clonedup_kstat batches)
typeset -i clones=$(clonedup_kstat clones)
log_must eval "zfs send $TESTPOOL/src@1 | zfs recv -k $TESTPOOL/quick"
clonedup_sync
clonedup_check_shared $TESTPOOL/quick f $TESTPOOL/quick f2 "$all"
clonedup_check_shared $TESTPOOL/src f $TESTPOOL/quick f ""
clonedup_kstat_is recv_runs 1
clonedup_kstat_is match_walks 0
((batches = $(clonedup_kstat batches) - batches))
((clones = $(clonedup_kstat clones) - clones))
log_note "-k cloned $clones blocks in $batches transactions"
log_must [ $clones -eq $CD_BLOCKS ]
log_must [ $batches -lt $clones ]
log_must cmp /$TESTPOOL/src/f /$TESTPOOL/quick/f
log_must cmp /$TESTPOOL/src/f2 /$TESTPOOL/quick/f2

# -k again, into the dataset that takes the incrementals below
typeset -i bsaved=$(zpool get -Hpo value bclonesaved $TESTPOOL)
log_must eval "zfs send $TESTPOOL/src@1 | zfs recv -k $TESTPOOL/rcv"
# a read through the mount would write atime to the head
log_must zfs set atime=off $TESTPOOL/rcv
clonedup_sync
clonedup_check_shared $TESTPOOL/rcv f $TESTPOOL/rcv f2 "$all"
clonedup_kstat_is recv_runs 2
clonedup_kstat_is match_walks 0
log_must [ $(zpool get -Hpo value bclonesaved $TESTPOOL) -gt $bsaved ]
log_must cmp /$TESTPOOL/src/f /$TESTPOOL/rcv/f
log_must cmp /$TESTPOOL/src/f2 /$TESTPOOL/rcv/f2

# an incremental with -k clones the duplicates it brings onto
# each other
clonedup_write /$TESTPOOL/src/g
clonedup_dup /$TESTPOOL/src/g /$TESTPOOL/src/g2
clonedup_sync
log_must zfs snapshot $TESTPOOL/src@2
log_must eval \
    "zfs send -i @1 $TESTPOOL/src@2 | zfs recv -k $TESTPOOL/rcv"
clonedup_sync
clonedup_check_shared $TESTPOOL/rcv g $TESTPOOL/rcv g2 "$all"
clonedup_kstat_is recv_runs 3
log_must cmp /$TESTPOOL/src/g /$TESTPOOL/rcv/g
log_must cmp /$TESTPOOL/src/g2 /$TESTPOOL/rcv/g2

# the next incremental applies without -F: the head was not modified
clonedup_write /$TESTPOOL/src/h
clonedup_sync
log_must zfs snapshot $TESTPOOL/src@3
log_must eval \
    "zfs send -i @2 $TESTPOOL/src@3 | zfs recv $TESTPOOL/rcv"
clonedup_sync
log_must [ -f /$TESTPOOL/rcv/h ]
log_must cmp /$TESTPOOL/src/f /$TESTPOOL/rcv/.zfs/snapshot/1/f
log_must cmp /$TESTPOOL/src/g /$TESTPOOL/rcv/.zfs/snapshot/2/g
log_must cmp /$TESTPOOL/src/h /$TESTPOOL/rcv/.zfs/snapshot/3/h

clonedup_leakcheck

log_pass \
    "zfs receive -k clones received blocks before the snapshot"
