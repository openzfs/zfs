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

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
# 'zfs list -j' reports the source of each property independently of the
# properties listed before it: a property without a value has source NONE,
# as in 'zfs get -j'.
#
# STRATEGY:
# 1. Create a snapshot with a local and an inherited user property.
# 2. List an unset user property, and a native property that does not apply
#    to snapshots, after each of them and before them.
# 3. Check the reported sources, and that 'zfs get' agrees.
#

verify_runnable "global"

FS=$TESTPOOL1/list_source
SNAP=$FS@snap

LOCAL=org.test:local
INHERITED=org.test:inherited
UNSET=org.test:unset

function cleanup
{
	datasetexists $FS && destroy_dataset $FS -r
}

#
# Check that the source of property $1 is $2, as "<type> <data>", in the JSON
# output of the command that follows.
#
function check_source
{
	typeset prop=$1
	typeset expected=$2
	shift 2
	typeset out
	typeset got

	out=$("$@") || log_fail "$* failed"
	got=$(echo "$out" | jq -r --arg ds "$SNAP" --arg prop "$prop" \
	    '.datasets[$ds].properties[$prop].source | "\(.type) \(.data)"') ||
	    log_fail "$*: unexpected JSON: $out"
	if [[ "$got" != "$expected" ]]; then
		log_fail "$*: source of $prop is '$got', expected '$expected'"
	fi
	log_note "$*: source of $prop is $got"
}

log_assert "'zfs list -j' reports the source of each property independently"
log_onexit cleanup

log_must zfs create -o $INHERITED=1 $FS
log_must zfs snapshot -o $LOCAL=1 $SNAP

# Properties with a source
check_source $LOCAL "LOCAL -" zfs list -j -o $LOCAL $SNAP
check_source $INHERITED "INHERITED $FS" zfs list -j -o $INHERITED $SNAP

# Properties without a source, listed first
check_source $UNSET "NONE -" zfs list -j -o $UNSET,$LOCAL $SNAP
check_source mountpoint "NONE -" zfs list -j -o mountpoint,$LOCAL $SNAP

# Properties without a source, listed after one that has a source
check_source $UNSET "NONE -" zfs list -j -o $LOCAL,$UNSET $SNAP
check_source $UNSET "NONE -" zfs list -j -o $INHERITED,$UNSET $SNAP
check_source mountpoint "NONE -" zfs list -j -o $LOCAL,mountpoint $SNAP
check_source mountpoint "NONE -" zfs list -j -o $INHERITED,mountpoint $SNAP

# 'zfs get' agrees
check_source $UNSET "NONE -" zfs get -j $LOCAL,$UNSET $SNAP
check_source mountpoint "NONE -" zfs get -j $LOCAL,mountpoint $SNAP

log_pass "'zfs list -j' reports the source of each property independently"
