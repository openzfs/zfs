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
#	zdb reports a log space map that can't be read, rather than
#	abort.
#
# STRATEGY:
#	1. Create a pool on a file, write some data and export the pool
#	   with its log space maps kept.
#	2. Check that zdb -b and zdb -m succeed on the exported pool.
#	3. Overwrite every copy of the first block of a log space map.
#	4. Run zdb -b and zdb -m on the exported pool again.  They must
#	   report the log space map and exit with an error status, not
#	   be killed by a signal.
#

verify_runnable "global"

VDEV_DIR=$TEST_BASE_DIR/zdb_log_sm
VDEV=$VDEV_DIR/vdev

function cleanup
{
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	log_must set_tunable64 KEEP_LOG_SPACEMAPS_AT_EXPORT $saved_keep
	log_must rm -rf $VDEV_DIR
}

log_assert "zdb reports a damaged log space map instead of aborting"

typeset saved_keep=$(get_tunable KEEP_LOG_SPACEMAPS_AT_EXPORT)
log_onexit cleanup

log_must mkdir -p $VDEV_DIR
log_must truncate -s $MINVDEVSIZE $VDEV
log_must zpool create $TESTPOOL $VDEV
mntpnt=$(get_prop mountpoint $TESTPOOL)
for i in {1..8}; do
	log_must dd if=/dev/urandom of=$mntpnt/file$i bs=128k count=8
	log_must sync_pool $TESTPOOL
done

log_must set_tunable64 KEEP_LOG_SPACEMAPS_AT_EXPORT 1
log_must zpool export $TESTPOOL

log_must eval "zdb -e -p $VDEV_DIR -b $TESTPOOL >/dev/null"
log_must eval "zdb -e -p $VDEV_DIR -m $TESTPOOL >/dev/null"

#
# Find a log space map whose first block is not embedded, and the DVAs
# of that block.
#
logs=$(zdb -e -p $VDEV_DIR -m $TESTPOOL | \
    awk '/^Log Spacemap object/ { print $4 }')
[[ -n $logs ]] || log_fail "no log space maps in the exported pool"

obj=""
dvas=""
for o in $logs; do
	dvas=$(zdb -e -p $VDEV_DIR -dddddd $TESTPOOL $o | awk '
	    /Indirect blocks:/ { n++ }
	    n == 1 && $2 == "L0" && $1 == "0" {
		for (i = 3; i <= NF; i++)
			if ($i ~ /^0:[0-9a-f]+:[0-9a-f]+$/)
				print $i
		exit
	    }')
	if [[ -n $dvas ]]; then
		obj=$o
		break
	fi
done
[[ -n $obj ]] || log_fail "no log space map with an allocated first block"
log_note "log space map object $obj: $dvas"

for dva in $dvas; do
	set -A d $(echo $dva | tr ':' ' ')
	typeset -i offset=$((16#${d[1]}))
	typeset -i asize=$((16#${d[2]}))
	# DVA offsets start after the 4M of front labels and boot block.
	log_must dd if=/dev/urandom of=$VDEV bs=512 conv=notrunc \
	    seek=$(((4194304 + offset) / 512)) count=$((asize / 512))
done

#
# zdb -m exits 3 for the corruption.  zdb -b can also exit 2, as the
# allocations of the unread logs then show up as leaked space.  Without
# the fix both are killed by SIGABRT.
#
for opt in -m -b; do
	out=$(zdb -e -p $VDEV_DIR $opt $TESTPOOL 2>&1)
	typeset -i ret=$?
	log_note "zdb $opt exited $ret"
	if [[ $opt == -m ]]; then
		((ret == 3)) || log_fail "zdb $opt exited $ret, expected 3"
	else
		((ret == 2 || ret == 3)) || \
		    log_fail "zdb $opt exited $ret, expected 2 or 3"
	fi
	echo "$out" | grep -q "failed to read log space map object $obj " || \
	    log_fail "zdb $opt did not report log space map object $obj"
done

log_pass "zdb reports a damaged log space map instead of aborting"
