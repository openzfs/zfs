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

# DESCRIPTION:
# destroy_pool() removes the mountpoint of the pool it destroys, but never
# a mountpoint that is the root directory.
#
# STRATEGY:
# 1. Replace poolexists, get_prop, zpool and rm with shell functions, so
#    that no pool is touched and every removal is recorded.
# 2. Give the pool a mountpoint of /, then a symbolic link to /, and check
#    that destroy_pool removes nothing.
# 3. Give it an ordinary directory as its mountpoint and check that
#    destroy_pool removes that directory.

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"

typeset WORKDIR=$(mktemp -d $TEST_BASE_DIR/destroy_pool_root.XXXXXX)
typeset RMLOG=$WORKDIR/rm.log
typeset POOL=unit_not_a_pool
typeset MTPT

function cleanup
{
	unset -f poolexists get_prop zpool rm
	[[ -d $WORKDIR ]] && command rm -rf $WORKDIR
}

log_assert "destroy_pool never removes a mountpoint that is /"
log_onexit cleanup

function poolexists
{
	[[ $1 == $POOL ]]
}

function get_prop
{
	[[ $1 == mountpoint && $2 == $POOL ]] || return 1
	echo "$MTPT"
}

function zpool
{
	[[ $1 == destroy ]] || return 1
	return 0
}

# Record removals of the test mountpoints; let logapi clean up its own files.
function rm
{
	typeset arg

	for arg in "$@"; do
		if [[ $arg == / || $arg == $WORKDIR/* ]]; then
			echo "$*" >> $RMLOG
			return 0
		fi
	done
	command rm "$@"
}

ln -s / $WORKDIR/rootlink
mkdir $WORKDIR/mnt

for MTPT in / $WORKDIR/rootlink; do
	: > $RMLOG
	log_must destroy_pool $POOL
	[[ -s $RMLOG ]] && \
	    log_fail "destroy_pool removed mountpoint $MTPT: $(<$RMLOG)"
done

MTPT=$WORKDIR/mnt
: > $RMLOG
log_must destroy_pool $POOL
log_must grep -qx -- "-rf $WORKDIR/mnt" $RMLOG

log_pass "destroy_pool never removes a mountpoint that is /"
