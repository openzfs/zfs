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

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
#	'zfs inherit -S' reverts a property to its received value, or to its
#	default when it has none.  That includes the values that are stored
#	under a key of their own, which older software ignores:
#	redundant_metadata=some|none and snapdir=disabled.
#
# STRATEGY:
#	1. Set each of those values on a file system, revert the property
#	   with 'zfs inherit -S', and verify it has its default again.
#	2. Receive a file system with redundant_metadata=most, set it to
#	   'some' there, revert it, and verify the received value applies.
#	3. Set redundant_metadata=some on a file system that was received
#	   without properties, receive properties into it, which clears its
#	   local ones, and verify the received value applies.
#

verify_runnable "both"

typeset fs=$TESTPOOL/$TESTFS/revert
typeset full=$TESTPOOL/$TESTFS/revert_full
typeset incr=$TESTPOOL/$TESTFS/revert_incr

function cleanup
{
	datasetexists $incr && destroy_dataset $incr -r
	datasetexists $full && destroy_dataset $full -r
	datasetexists $fs && destroy_dataset $fs -r
}

function verify_prop # <dataset> <property> <value> <source>
{
	typeset value=$(zfs get -H -o value $2 $1)
	typeset source=$(zfs get -H -o source $2 $1)

	[[ "$value" == "$3" && "$source" == "$4" ]] ||
	    log_fail "$1: $2 is '$value' ($source), expected '$3' ($4)"
}

log_assert "'zfs inherit -S' reverts values stored under a key of their own"
log_onexit cleanup

log_must zfs create $fs

log_must zfs set redundant_metadata=some $fs
verify_prop $fs redundant_metadata some local
log_must zfs inherit -S redundant_metadata $fs
verify_prop $fs redundant_metadata all default

log_must zfs set redundant_metadata=none $fs
log_must zfs inherit -S redundant_metadata $fs
verify_prop $fs redundant_metadata all default

log_must zfs set snapdir=disabled $fs
log_must zfs inherit -S snapdir $fs
verify_prop $fs snapdir hidden default

log_must zfs snapshot $fs@a
log_must eval "zfs send $fs@a | zfs recv $incr"
log_must zfs set redundant_metadata=most $fs
log_must zfs snapshot $fs@b

log_must eval "zfs send -p $fs@b | zfs recv $full"
verify_prop $full redundant_metadata most received
log_must zfs set redundant_metadata=some $full
log_must zfs inherit -S redundant_metadata $full
verify_prop $full redundant_metadata most received

log_must zfs set redundant_metadata=some $incr
log_must eval "zfs send -p -i @a $fs@b | zfs recv -F $incr"
verify_prop $incr redundant_metadata most received

log_pass "'zfs inherit -S' reverts values stored under a key of their own"
