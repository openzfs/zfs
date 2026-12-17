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
#	clonedup_table takes on, off and up to three parts, class,
#	copies and scope, each optional and in that order.  Every one
#	of the 26 combinations sets, and zpool get prints the shortest
#	form of its value.  A string with parts out of order,
#	repeated, empty or unknown fails and leaves the value alone.
#
# STRATEGY:
#	1. Create a pool without the property and check it reads on,
#	   from the default.
#	2. Set each value and check what zpool get prints.
#	3. Set each bad string and check that it fails.
#	4. Create a pool with -o clonedup_table=data,full,all.
#

verify_runnable "global"

function cleanup
{
	clonedup_cleanup
}

log_assert "clonedup_table takes every combination and prints the" \
    "shortest form"
log_onexit cleanup

function check_value # value
{
	typeset got=$(zpool get -Ho value clonedup_table $TESTPOOL)

	log_note "clonedup_table = '$got' (want '$1')"
	log_must [ "$got" = "$1" ]
}

log_must zpool create -f $TESTPOOL $CD_VDEV $(clonedup_disks)
check_value on
log_must [ "$(zpool get -Ho source clonedup_table $TESTPOOL)" = \
    "default" ]

# what each value sets, and the form zpool get prints for it
set -A setv \
    on off \
    data sparse dups data,sparse data,dups sparse,dups \
    data,sparse,dups \
    special special,sparse special,dups special,sparse,dups \
    full data,full full,dups data,full,dups \
    special,full special,full,dups \
    all data,all sparse,all data,sparse,all \
    special,all special,sparse,all \
    full,all data,full,all \
    special,full,all
set -A want \
    on off \
    on on on on on on \
    on \
    special special special special \
    full full full full \
    special,full special,full \
    all all all all \
    special,all special,all \
    full,all full,all \
    special,full,all
log_must [ ${#setv[@]} -eq 28 ]
log_must [ ${#want[@]} -eq 28 ]

typeset -i i
for ((i = 0; i < ${#setv[@]}; i++)); do
	log_must zpool set clonedup_table=${setv[$i]} $TESTPOOL
	check_value ${want[$i]}
done

log_must zpool set clonedup_table=special,full $TESTPOOL
for bad in sparse,data dups,full all,special data,sparse,dups,all \
    data,data full,sparse on,all off,dups special, ,full "" \
    data,,dups bogus; do
	log_mustnot zpool set "clonedup_table=$bad" $TESTPOOL
	check_value special,full
done

log_must zpool destroy $TESTPOOL
log_must zpool create -f -o clonedup_table=data,full,all $TESTPOOL \
    $CD_VDEV $(clonedup_disks)
check_value full,all
log_must [ "$(zpool get -Ho source clonedup_table $TESTPOOL)" = \
    "local" ]

log_pass "clonedup_table takes every combination and prints the" \
    "shortest form"
