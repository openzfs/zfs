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
#	A verify read that fails leaves the pair alone.  The byte
#	compare is what proves two blocks are identical, so a read
#	that does not land means nothing was proved and nothing may be
#	cloned.  The run counts no error for it.  It skips the pair as
#	other.  A read error shows in the read errors of the disk it
#	went to.  A verify read is an ordinary read, so a checksum
#	error it meets counts in the disk's CKSUM column and puts the
#	file in the list that zpool status -v prints.  The recheck
#	after each failed read finds both blocks in place, and the
#	verify_recheck_other kstat counts the pair.  The run puts the
#	errors in the log that zpool scrub -e reads, so an error scrub
#	after the run reads their blocks again.
#

verify_runnable "global"

typeset ve_rs="" ve_rd="" ve_ro=""

function cleanup
{
	zinject -c all >/dev/null 2>&1
	zpool clear $TESTPOOL >/dev/null 2>&1
	clonedup_cleanup
}

# One error column of zpool status, 3 for READ or 5 for CKSUM,
# summed over the disks.
function ve_disk_errors # column
{
	zpool status -p $TESTPOOL | awk -v p=$TESTPOOL -v c=$1 '
	    /NAME +STATE +READ +WRITE +CKSUM/ { t = 1; next }
	    t && NF == 0 { exit }
	    t && NF >= 5 && $1 != p { n += $c }
	    END { print n + 0 }'
}

#
# Write a and its copy b in file system $1, fail every data read of
# b with zinject error $2, and run.  Whichever of the pair becomes
# the source, one side of the compare cannot be read.  Note the
# recheck kstats before the run in ve_rs, ve_rd and ve_ro.
#
function ve_run # fs error
{
	typeset d=/$TESTPOOL/$1

	log_must zfs create $TESTPOOL/$1
	clonedup_write $d/a
	clonedup_dup $d/a $d/b
	clonedup_sync
	log_must zinject -a -t data -e $2 -T read -f 100 $d/b
	ve_rs=$(clonedup_kstat verify_recheck_stale)
	ve_rd=$(clonedup_kstat verify_recheck_dirty)
	ve_ro=$(clonedup_kstat verify_recheck_other)
	clonedup_assert_counts "$ve_rs" "$ve_rd" "$ve_ro"
	clonedup_run
	log_must zinject -c all
}

function ve_check # fs
{
	typeset rs=$(clonedup_kstat verify_recheck_stale)
	typeset rd=$(clonedup_kstat verify_recheck_dirty)
	typeset ro=$(clonedup_kstat verify_recheck_other)

	clonedup_assert_counts "$rs" "$rd" "$ro"
	log_note "rechecks: $((rs - ve_rs)) stale, $((rd - ve_rd))" \
	    "dirty, $((ro - ve_ro)) other"
	log_must [ $rs -eq $ve_rs -a $rd -eq $ve_rd ]
	log_must [ $((ro - ve_ro)) -eq $CD_BLOCKS ]
	clonedup_check_shared $TESTPOOL/$1 a $TESTPOOL/$1 b ""
	clonedup_jstat_is clonedup_applied 0
	clonedup_check_skips_line "$CD_BLOCKS other"
	clonedup_check_skips 0 0 0 0 0 $CD_BLOCKS
}

#
# Run an error scrub, and check that it read some of the blocks the
# runs logged.  An error scrub skips the log that a scrub in progress
# fills.
#
function ve_error_scrub
{
	typeset line="" n
	typeset -i i

	clonedup_sync
	log_must zpool scrub -e $TESTPOOL
	for ((i = 0; i < 120; i++)); do
		line=$(zpool status $TESTPOOL | awk '$1 == "scrub:"')
		[[ $line == *"error scrub in progress"* ]] || break
		sleep 1
	done
	log_note "error scrub: '$line'"
	[[ $line == *" scrubbed "+([0-9])" error blocks "* ]] ||
	    log_fail "no error scrub completed"
	n=$(echo "$line" | awk '{ print $3 }')
	clonedup_assert_counts "$n"
	log_must [ $n -gt 0 ]
}

log_assert "a failed verify read clones nothing and skips as other"
log_onexit cleanup

clonedup_pool_create
typeset -i errs
typeset logged

ve_run io io
errs=$(ve_disk_errors 3)
log_note "read errors on the disks: $errs"
log_must [ $errs -gt 0 ]
log_must zpool clear $TESTPOOL
ve_check io

ve_run cksum checksum
errs=$(ve_disk_errors 5)
log_note "checksum errors on the disks: $errs"
log_must [ $errs -gt 0 ]
logged=$(zpool status -v $TESTPOOL |
    awk -v f=/$TESTPOOL/cksum/b '$1 == f { print $1 }')
log_note "error list entry for /$TESTPOOL/cksum/b: '$logged'"
log_must [ "$logged" = "/$TESTPOOL/cksum/b" ]
log_must zpool clear $TESTPOOL
ve_check cksum
ve_error_scrub

clonedup_leakcheck

log_pass "a failed verify read clones nothing and skips as other"
