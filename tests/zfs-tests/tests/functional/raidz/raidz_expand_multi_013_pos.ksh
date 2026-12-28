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
#	Two edge cases of a several-disk raidz expansion:
#	1. A several-disk expansion whose last copy fails pauses, keeps
#	   raidz_expansion_multi active until the copy succeeds, and then
#	   completes cleanly with one width step per added disk.
#	2. On a pool with two raidz vdevs, attaching to the second raidz
#	   vdev is refused while the first is expanding; importing the
#	   paused pool read-only lets "zpool wait -t raidz_expand" return
#	   immediately; after the first expansion completes, the second
#	   raidz vdev can also be expanded by several disks.
#
# STRATEGY:
#	1. Create a 4-wide raidz1 pool with two metaslabs and a special
#	   vdev, attach 2 disks with the reflow paused after the first
#	   metaslab, inject write errors on all 6 children and let the
#	   reflow proceed.  Verify it pauses at the last copy with
#	   raidz_expansion_multi still active (also after zpool clear),
#	   then clear the injection and verify clean completion.
#	2. Create a pool with two 3-wide raidz1 vdevs (raidz1-0 and
#	   raidz1-1), write data, and attach 2 disks to raidz1-0 paused.
#	   Verify attaching to raidz1-1 is refused, verify read-only
#	   "zpool wait -t raidz_expand" returns, finish raidz1-0, then
#	   expand raidz1-1 by 2 disks and verify data and pool health.
#

verify_runnable "global"

typeset -r devdir=$TEST_BASE_DIR/raidz_expand_multi_013
typeset -r devs=4
typeset -r added=2
typeset -r dev_size_mb=300
typeset -r special_size_mb=256
typeset -r ashift=12
typeset -r sector=$((1 << ashift))

min_ms_count=$(get_tunable VDEV_MIN_MS_COUNT)
scrub_after_expand=$(get_tunable SCRUB_AFTER_EXPAND)

function cleanup
{
	log_must zinject -c all
	poolexists "$TESTPOOL" && zpool status -v "$TESTPOOL"
	poolexists "$TESTPOOL" && log_must_busy zpool destroy "$TESTPOOL"
	log_must rm -rf "$devdir"
	log_must set_tunable64 RAIDZ_EXPAND_MAX_REFLOW_BYTES 0
	log_must set_tunable32 SCRUB_AFTER_EXPAND $scrub_after_expand
	log_must set_tunable32 VDEV_MIN_MS_COUNT $min_ms_count
}

function expanding # pool
{
	zpool status $1 | grep -q 'expansion of .* in progress'
}

function reflowed # pool
{
	zpool status -jp $1 | jq -r '.pools[].raidz_expand_stats.reflowed'
}

function reflow_pauses # pool
{
	zpool history -i $1 | awk '/ reflow pause / {
		offset = failed = "";
		for (i = 1; i <= NF; i++) {
			if ($i ~ /^offset=/)
				offset = substr($i, 8);
			if ($i ~ /^failed_offset=/)
				failed = substr($i, 15);
		}
		print offset, failed
	}'
}

function wait_reflow_pauses # pool count
{
	typeset -i t0=$SECONDS

	while (( $(reflow_pauses $1 | wc -l) < $2 )); do
		if ((SECONDS - t0 > 60)); then
			log_fail "reflow did not pause $2 times in 60 seconds"
		fi
		sleep 1
	done
}

function check_last_pause # pool end
{
	typeset offset failed state

	reflow_pauses $1 | tail -1 | read offset failed
	log_note "reflow paused at offset $offset, failed offset $failed"
	if (( offset != $2 || failed != $2 - sector )); then
		log_fail "reflow paused at offset $offset, failed offset" \
		    "$failed instead of $2 and $(($2 - sector))"
	fi
	expanding $1 || log_fail "expansion completed although its last" \
	    "copy failed"
	state=$(zpool get -H -o value feature@raidz_expansion_multi $1)
	[[ $state == "active" ]] || \
	    log_fail "raidz_expansion_multi is $state instead of active"
}

log_assert "Failed last copy pauses multi-disk expansion, and multi-vdev" \
    "and read-only wait behave cleanly"
log_onexit cleanup

log_must rm -rf "$devdir"
log_must mkdir -p "$devdir"

# 1. Failed last copy during a 4 -> 6 raidz1 expansion.
log_must set_tunable32 SCRUB_AFTER_EXPAND 0
log_must set_tunable32 VDEV_MIN_MS_COUNT 2

unset disks
for i in {1..$((devs + added))}; do
	disks[$i]=$devdir/dev-$i
	log_must truncate -s ${dev_size_mb}M ${disks[$i]}
done
log_must truncate -s ${special_size_mb}M $devdir/special-1 $devdir/special-2

log_must zpool create -f -o cachefile=none -o ashift=$ashift $TESTPOOL \
    raidz1 ${disks[1..$devs]} \
    special mirror $devdir/special-1 $devdir/special-2
log_must zpool sync $TESTPOOL

alloc=$(zpool list -v -Hp $TESTPOOL | awk '$1 == "raidz1-0" { print $3 }')
[[ $alloc == 0 ]] || log_fail "raidz1-0 holds $alloc bytes instead of none"

label=$(zdb -l ${disks[1]})
ms_shift=$(echo "$label" | awk '$1 == "metaslab_shift:" { print $2; exit }')
asize=$(echo "$label" | awk '$1 == "asize:" { print $2; exit }')
ms_count=$((asize >> ms_shift))
(( ms_count == 2 )) || log_fail "raidz1-0 has $ms_count metaslabs, not 2"
typeset -r end=$((ms_count << ms_shift))

log_must set_tunable64 RAIDZ_EXPAND_MAX_REFLOW_BYTES 1
log_must zpool attach $TESTPOOL raidz1-0 \
    ${disks[$((devs + 1))]} ${disks[$((devs + 2))]}
wait_raidz_expand_paused $TESTPOOL
copied=$(reflowed $TESTPOOL)
if (( copied != sector )); then
	log_fail "reflow copied $copied bytes instead of the last sector of" \
	    "the first metaslab"
fi
expanding $TESTPOOL || log_fail "expansion completed before its last copy"

for disk in "${disks[@]}"; do
	log_must zinject -d $disk -e io -T write -F $TESTPOOL
done
log_must set_tunable64 RAIDZ_EXPAND_MAX_REFLOW_BYTES 0
wait_reflow_pauses $TESTPOOL 1
check_last_pause $TESTPOOL $end

pauses=$(reflow_pauses $TESTPOOL | wc -l)
log_must zpool clear $TESTPOOL
wait_reflow_pauses $TESTPOOL $((pauses + 1))
check_last_pause $TESTPOOL $end

log_must zinject -c all
log_must zpool clear $TESTPOOL
log_must zpool wait -t raidz_expand $TESTPOOL
log_must zpool sync $TESTPOOL

state=$(zpool get -H -o value feature@raidz_expansion_multi $TESTPOOL)
[[ $state == "enabled" ]] || \
    log_fail "raidz_expansion_multi is $state instead of enabled"
typeset -i steps=$(zdb -l ${disks[1]} | \
    grep "raidz_expand_txgs\[" | sort -u | wc -l)
(( steps == added )) || \
    log_fail "expected $added width steps in the label, found $steps"
log_mustnot eval "zdb -l ${disks[1]} | grep -q raidz_expand_old_width"

verify_pool $TESTPOOL
log_must check_pool_status $TESTPOOL "scan" "with 0 errors"
log_must check_pool_status $TESTPOOL "errors" "No known data errors"
log_must_busy zpool destroy $TESTPOOL

# 2. Multi-vdev pool (raidz1-0 + raidz1-1) and read-only zpool wait.
log_must set_tunable32 VDEV_MIN_MS_COUNT $min_ms_count
log_must rm -rf "$devdir"
log_must mkdir -p "$devdir"

for i in {1..10}; do
	log_must truncate -s 256M $devdir/mdev-$i
done

log_must zpool create -f -o cachefile=none -o ashift=$ashift $TESTPOOL \
    raidz1 $devdir/mdev-1 $devdir/mdev-2 $devdir/mdev-3 \
    raidz1 $devdir/mdev-4 $devdir/mdev-5 $devdir/mdev-6
log_must zfs create -o compression=off $TESTPOOL/fs
log_must dd if=/dev/urandom of=/$TESTPOOL/fs/file bs=1M count=24 status=none
typeset -r digest=$(xxh128digest /$TESTPOOL/fs/file)
log_must zpool sync $TESTPOOL

log_must set_tunable64 RAIDZ_EXPAND_MAX_REFLOW_BYTES 1
log_must zpool attach $TESTPOOL raidz1-0 $devdir/mdev-7 $devdir/mdev-8
wait_raidz_expand_paused $TESTPOOL

# Attaching to the second raidz vdev while the first expands is refused.
log_mustnot zpool attach $TESTPOOL raidz1-1 $devdir/mdev-9
log_mustnot zpool attach $TESTPOOL raidz1-1 $devdir/mdev-9 $devdir/mdev-10

# A read-only import of the paused expansion must not hang zpool wait.
log_must_busy zpool export $TESTPOOL
log_must zpool import -o readonly=on -o cachefile=none -d $devdir $TESTPOOL
log_must zpool wait -t raidz_expand $TESTPOOL
log_must_busy zpool export $TESTPOOL

# Resume and finish raidz1-0, then expand raidz1-1 by 2 disks as well.
log_must zpool import -o cachefile=none -d $devdir $TESTPOOL
log_must set_tunable64 RAIDZ_EXPAND_MAX_REFLOW_BYTES 0
log_must zpool wait -t raidz_expand $TESTPOOL
state=$(zpool get -H -o value feature@raidz_expansion_multi $TESTPOOL)
[[ $state == "enabled" ]] || \
    log_fail "raidz_expansion_multi is $state after first vdev"

log_must zpool attach -w $TESTPOOL raidz1-1 $devdir/mdev-9 $devdir/mdev-10
state=$(zpool get -H -o value feature@raidz_expansion_multi $TESTPOOL)
[[ $state == "enabled" ]] || \
    log_fail "raidz_expansion_multi is $state after second vdev"

ndisks=$(zpool status $TESTPOOL | grep -c "$devdir/mdev-")
(( ndisks == 10 )) || log_fail "expected 10 disks, found $ndisks"
[[ $(xxh128digest /$TESTPOOL/fs/file) == $digest ]] || \
    log_fail "file checksum mismatch after expanding both raidz vdevs"

verify_pool $TESTPOOL
log_must check_pool_status $TESTPOOL "scan" "with 0 errors"
log_must check_pool_status $TESTPOOL "errors" "No known data errors"
log_must_busy zpool destroy $TESTPOOL

log_pass "Failed last copy, multi-vdev expansion and read-only wait passed"
