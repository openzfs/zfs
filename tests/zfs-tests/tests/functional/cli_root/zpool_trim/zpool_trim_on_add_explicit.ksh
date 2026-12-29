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
. $STF_SUITE/tests/functional/cli_root/zpool_trim/zpool_trim.kshlib

#
# DESCRIPTION:
#	A TRIM started for new leaf vdevs (zfs_trim_on_add) persists across
#	export/import, is replaced by a TRIM the user starts and is canceled
#	by initialize.  TRIM and initialize requested by the user exclude
#	each other, and a TRIM clears the state of a canceled initialize.
#
# STRATEGY:
#	1. Create a pool of two large sparse files, with small TRIM extents
#	   to slow down their TRIM, and suspend it.
#	2. Export and import the pool, and verify that the TRIM is still
#	   suspended.
#	3. Start TRIM of the first leaf and verify that it replaced the
#	   suspended one, and that initialize of that leaf fails.
#	4. Start initialize of the second leaf with delayed writes, and
#	   verify that it canceled the suspended TRIM.
#	5. Suspend the initialize and verify that TRIM of that leaf fails.
#	6. Cancel the initialize, start TRIM and verify that the leaf is
#	   uninitialized.
#

function cleanup
{
	zinject -c all
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	[[ -d "$TESTDIR" ]] && rm -rf "$TESTDIR"
	log_must set_tunable32 TRIM_ON_ADD $trim_on_add
	log_must set_tunable64 TRIM_EXTENT_BYTES_MAX $trim_extent_bytes_max
}

function trim_line # disk
{
	zpool status -t $TESTPOOL | grep "$1 "
}

typeset trim_on_add=$(get_tunable TRIM_ON_ADD)
typeset trim_extent_bytes_max=$(get_tunable TRIM_EXTENT_BYTES_MAX)
log_onexit cleanup

log_must set_tunable32 TRIM_ON_ADD 1
log_must set_tunable64 TRIM_EXTENT_BYTES_MAX 4096

log_must mkdir "$TESTDIR"
F1=$TESTDIR/file1
F2=$TESTDIR/file2
log_must truncate -s 8G $F1 $F2
log_must zpool create -f $TESTPOOL $F1 $F2

zpool trim -s $TESTPOOL || log_unsupported "TRIM completed too fast"
for f in $F1 $F2; do
	[[ "$(trim_line $f)" == *"suspended"* ]] || \
	    log_fail "TRIM of $f not suspended: $(trim_line $f)"
done

log_must zpool export $TESTPOOL
log_must zpool import -d $TESTDIR $TESTPOOL
for f in $F1 $F2; do
	[[ "$(trim_line $f)" == *"suspended"* ]] || \
	    log_fail "TRIM of $f not suspended after import: $(trim_line $f)"
done

log_must zpool trim -r 1M $TESTPOOL $F1
[[ "$(trim_line $F1)" == *"trimmed, started"* ]] || \
    log_fail "TRIM of $F1 not started: $(trim_line $F1)"
sync_pool $TESTPOOL
log_must eval "zpool history -i $TESTPOOL | grep -q 'trim vdev=$F1 canceled'"
log_mustnot zpool initialize $TESTPOOL $F1

log_must zinject -D 100:1 -d $F2 -T write $TESTPOOL
log_must zpool initialize $TESTPOOL $F2
[[ "$(trim_line $F2)" == *"untrimmed"* ]] || \
    log_fail "TRIM of $F2 not canceled: $(trim_line $F2)"

log_must zpool initialize -s $TESTPOOL $F2
log_mustnot zpool trim $TESTPOOL $F2

log_must zpool initialize -c $TESTPOOL $F2
log_must zinject -c all
log_must zpool trim -r 1M $TESTPOOL $F2
log_must eval "zpool status -i $TESTPOOL | grep '$F2 ' | grep -q uninitialized"

log_pass "TRIM of new leaf vdevs interacts with user requests as expected"
