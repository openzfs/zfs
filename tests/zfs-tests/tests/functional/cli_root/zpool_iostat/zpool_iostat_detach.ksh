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

verify_runnable "global"

dir=$(mktemp -d "$TEST_BASE_DIR/iostat_detach.XXXXXX") || log_fail "mktemp"
typeset pool=${TESTPOOL}_iostat_${dir##*.}
typeset -i created=0
typeset pid

function cleanup
{
	if [[ -n $pid ]]; then
		kill $pid
		wait $pid
	fi
	(( created )) && destroy_pool $pool
	rm -rf "$dir"
}

log_onexit cleanup

log_assert "Detaching a mirror child does not wrap iostat counters"

log_must truncate -s $MINVDEVSIZE "$dir/vdev1" "$dir/vdev2"
log_must zpool create -m "$dir/fs" $pool mirror "$dir/vdev1" "$dir/vdev2"
created=1
log_must dd if=/dev/urandom of="$dir/fs/data" bs=1M count=8
log_must zpool sync $pool

zpool iostat -HpvPy $pool 2 > "$dir/iostat" &
pid=$!
log_must wait_for 30 grep -q mirror-0 "$dir/iostat"
log_must zpool detach $pool "$dir/vdev1"

# Once the mirror collapses, the surviving leaf immediately follows the pool.
function promoted_rates
{
	awk -v pool="$pool" -v leaf="$dir/vdev2" '
	    prev == pool && $1 == leaf { print $4, $5, $6, $7; found = 1; exit }
	    { prev = $1 }
	    END { exit !found }' "$dir/iostat"
}

log_must wait_for 30 promoted_rates
log_must test "$(promoted_rates)" = "0 0 0 0"
# A pool containing only 8 MiB of data cannot generate 1 PiB/s here.
log_must awk '{
	for (i = 4; i <= 7; i++)
		if ($i > 2^50) { print; exit 1 }
}' "$dir/iostat"

log_pass "Interval iostat counters stay in range across detach"
