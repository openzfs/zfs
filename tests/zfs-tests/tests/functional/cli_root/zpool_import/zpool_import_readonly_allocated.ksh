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

. $STF_SUITE/tests/functional/cli_root/zpool_import/zpool_import.kshlib

#
# DESCRIPTION:
#	A pool imported read-only must report the allocated space that its
#	metaslab space maps record, not zero.
#
# STRATEGY:
#	1. Create a pool on a file vdev and write data to it.
#	2. Export the pool.  On the exported pool, sum the allocated space
#	   that each metaslab's space map header records: zdb -m prints
#	   each metaslab's size minus that count as "free".
#	3. Import the pool read-only and verify that its allocated property
#	   equals the sum.
#

verify_runnable "global"

log_onexit cleanup

log_assert "A read-only import reports the space maps' allocated space"

log_must zpool create -f -o cachefile=none -O mountpoint=$TESTDIR1 \
    $TESTPOOL1 $VDEV0
log_must dd if=/dev/urandom of=$TESTDIR1/file bs=1024k count=64
log_must sync_pool $TESTPOOL1

#
# Use the guid, as zdb -e can find stale pools of the same name.  Read
# the exported pool, as the export's last txgs still change its space.
#
guid=$(get_pool_prop guid $TESTPOOL1)
log_must zpool export $TESTPOOL1
zdbout=$(zdb -e -p $DEVICE_DIR -P -m $guid) || log_fail "zdb -m failed"

#
# Print "<metaslabs> <metaslab rows> <allocated bytes>".  A file vdev
# has metaslabs of one size, 2^(metaslab shift).
#
set -A zdb_sum $(awk '
    $1 == "vdev" && $3 == "metaslab" && $4 == "shift" { shift = $5 }
    $1 == "metaslabs" && $2 ~ /^[0-9]+$/ { count += $2 }
    $1 == "metaslab" && $2 ~ /^[0-9]+$/ && $(NF - 1) == "free" {
	rows++
	alloc += 2 ^ shift - $NF
    }
    END { printf("%d %d %.0f\n", count, rows, alloc) }' <<< "$zdbout")
log_note "metaslabs ${zdb_sum[0]}, rows ${zdb_sum[1]}," \
    "space map allocated ${zdb_sum[2]}"
((zdb_sum[0] > 0 && zdb_sum[0] == zdb_sum[1])) || \
    log_fail "zdb -m listed ${zdb_sum[1]} of ${zdb_sum[0]} metaslabs"
typeset -i expected=${zdb_sum[2]}
((expected > 0)) || log_fail "space maps record no allocated space"

log_must zpool import -o readonly=on -o cachefile=none -N \
    -d $DEVICE_DIR $guid
actual=$(get_pool_prop allocated $TESTPOOL1)
[[ $actual == +([0-9]) ]] || log_fail "can't read allocated: '$actual'"
log_note "read-only import: allocated $actual, expected $expected"
((actual == expected)) || \
    log_fail "read-only pool reports $actual allocated, not $expected"

log_pass "A read-only import reports the space maps' allocated space"
