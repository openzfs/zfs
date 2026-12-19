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
# Copyright (c) 2017, Lawrence Livermore National Security, LLC.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/include/math.shlib

#
# DESCRIPTION:
# Ensure stats presented in the dbufstats kstat are correct based on the
# dbufs kstat.
#
# STRATEGY:
# 1. Create child filesystems with a user property each, so the dbuf
#    metadata cache holds more dbufs than the comparison tolerance
# 2. Raise zfs_arc_min, so the dbuf cache target can't fall below what
#    the test caches
# 3. Generate a file with random data in it
# 4. Store output from the dbufstats, dbufs and again dbufstats kstats,
#    and check that nothing was evicted from the dbuf cache in between
# 5. Compare stats presented in dbufstats with stat generated using
#    dbufstat and the dbufs kstat output
#
# The dbufs kstat's "dbc" column is set for a dbuf in either the dbuf
# cache or the dbuf metadata cache.  cache_count and cache_level_N count
# only the dbuf cache, and metadata_cache_count counts the metadata
# cache, which holds MOS dbufs (DSL ZAPs, vdev ZAPs and the like) for as
# long as the pool is imported.  So a level's dbc=1 count is its
# cache_level_N plus the metadata cache dbufs at that level, and all
# levels together add up to cache_count plus metadata_cache_count.
#
# The two kstats are read one after the other, so a dbuf evicted from the
# dbuf cache in between is in the dbufs read with dbc=1 and no longer in
# cache_level_N.  The dbuf cache target is arc_c >> dbuf_cache_shift.
# Memory pressure (e.g. the kernel's page cache filling up) makes the
# ARC lower arc_c, which goes down to about the ARC's size or to
# arc_c_min, so with a small ARC the dbuf cache target can drop to a few
# MiB, and the dbuf evict thread then evicts most of the file's dbufs
# while the test reads the kstats.  arc_c never goes below arc_c_min, so
# raising zfs_arc_min keeps the target above the test's dbufs.
#

DBUFSTATS_FILE=$(mktemp -t dbufstats.out.XXXXXX)
DBUFSTATS_PRE_FILE=$(mktemp -t dbufstats.pre.XXXXXX)
DBUFS_FILE=$(mktemp -t dbufs.out.XXXXXX)
TOLERANCE=15
MAX_ATTEMPTS=10
NUM_FS=8
FILE_MB=8
ARC_MIN_PIN=$((1024 * 1024 * 1024))

function cleanup
{
	typeset -i i
	for ((i = 1; i <= NUM_FS; i++)); do
		datasetexists $TESTPOOL/$TESTFS/fs$i && \
		    destroy_dataset $TESTPOOL/$TESTFS/fs$i
	done
	log_must rm -f $TESTDIR/file $DBUFS_FILE $DBUFSTATS_FILE \
	    $DBUFSTATS_PRE_FILE
	# zfs_arc_min=0 leaves arc_c_min as it is, so set the old value first
	[[ -n "$old_c_min" ]] && log_must set_tunable64 ARC_MIN $old_c_min
	restore_tunable ARC_MIN
}

function dbufstats_value # stat_name [file]
{
	grep "^$1 " "${2:-$DBUFSTATS_FILE}" | cut -f2 -d' '
}

function dbufs_count # [dbufstat_filter]
{
	if [[ -n "$1" ]]; then
		dbufstat -bxn -i "$DBUFS_FILE" -F "$1" | wc -l
	else
		dbufstat -bxn -i "$DBUFS_FILE" | wc -l
	fi
}

function check_tolerance # name from_dbufstats from_dbufs
{
	within_tolerance $2 $3 $TOLERANCE || \
	    log_fail "Stat $1 exceeded tolerance"
}

verify_runnable "both"

log_assert "dbufstats produces correct statistics"

log_onexit cleanup

log_must save_tunable ARC_MIN
old_c_min=$(kstat arcstats.c_min)
pin=$(kstat arcstats.c_max)
(( pin > ARC_MIN_PIN )) && pin=$ARC_MIN_PIN
(( pin >= FILE_MB * 64 * 1024 * 1024 )) || \
    log_unsupported "arc_c_max $pin too small to hold the test's dbufs"
log_must set_tunable64 ARC_MIN $pin
log_note "arc_c_min $(kstat arcstats.c_min), dbuf cache target" \
    "$(kstat -g dbufstats | grep '^cache_target_bytes ' | cut -f2 -d' ')"

typeset -i i
for ((i = 1; i <= NUM_FS; i++)); do
	log_must zfs create -o dbufstats:fs=$i $TESTPOOL/$TESTFS/fs$i
done
log_must file_write -o create -f "$TESTDIR/file" -b 1048576 -c $FILE_MB -d R
sync_all_pools

#
# Read dbufstats on both sides of the dbufs kstat, to check that nothing
# was evicted from the dbuf cache while the dbufs kstat was read.  (A txg
# sync may still move a few MOS dbufs in or out of the caches; the
# tolerance covers those.)
#
typeset -i attempts=0
typeset stat before after changed
while true; do
	log_must eval "kstat -g dbufstats > $DBUFSTATS_PRE_FILE"
	log_must eval "kstat dbufs > $DBUFS_FILE"
	log_must eval "kstat -g dbufstats > $DBUFSTATS_FILE"
	before=$(dbufstats_value cache_total_evicts "$DBUFSTATS_PRE_FILE")
	after=$(dbufstats_value cache_total_evicts)
	[[ "$before" == "$after" ]] || log_fail "dbuf cache evicted" \
	    "$((after - before)) dbufs while the dbufs kstat was read"

	#
	# A dbuf that entered or left the dbuf cache or the metadata cache
	# while the dbufs kstat was read is counted in one snapshot and not
	# in the other, so compare only snapshots taken while neither count
	# changed.
	#
	changed=""
	for stat in cache_count metadata_cache_count; do
		before=$(dbufstats_value "$stat" "$DBUFSTATS_PRE_FILE")
		after=$(dbufstats_value "$stat")
		if [[ "$before" != "$after" ]]; then
			changed="$changed $stat ($before -> $after)"
		fi
	done
	if [[ -z "$changed" ]]; then
		break
	fi

	log_note "dbuf caches changed between reads:$changed"
	attempts=$((attempts + 1))
	if ((attempts >= MAX_ATTEMPTS)); then
		log_fail "dbuf caches kept changing between reads:$changed"
	fi
	sleep 1
done
log_note "dbuf cache: $(dbufstats_value cache_size_bytes) bytes," \
    "target $(dbufstats_value cache_target_bytes)," \
    "lowater $(dbufstats_value cache_lowater_bytes)"

metadata_count=$(dbufstats_value metadata_cache_count)
log_note "metadata_cache_count is $metadata_count"
(( metadata_count > TOLERANCE )) || \
    log_fail "metadata_cache_count $metadata_count, expected > $TOLERANCE"

#
# A level's dbc=1 dbufs beyond cache_level_N are metadata cache dbufs:
# between zero and metadata_cache_count at each level, and adding up to
# metadata_cache_count over all levels.
#
typeset -i levels_sum=0
typeset -i extra_sum=0
for level in {0..11}; do
	from_dbufstats=$(dbufstats_value cache_level_$level)
	from_dbufs=$(dbufs_count "dbc=1,level=$level")
	extra=$((from_dbufs - from_dbufstats))
	log_note "level $level: cache_level_$level $from_dbufstats," \
	    "dbc=1 $from_dbufs, metadata cache $extra"
	(( extra >= -TOLERANCE && extra <= metadata_count + TOLERANCE )) || \
	    log_fail "Stat cache_level_$level exceeded tolerance"
	levels_sum=$((levels_sum + from_dbufstats))
	extra_sum=$((extra_sum + extra))
done
check_tolerance "metadata_cache_count (levels)" $metadata_count $extra_sum

cache_count=$(dbufstats_value cache_count)
check_tolerance "cache_count (levels)" $cache_count $levels_sum
check_tolerance "cache_count + metadata_cache_count" \
    $((cache_count + metadata_count)) $(dbufs_count "dbc=1")
check_tolerance "hash_elements" $(dbufstats_value hash_elements) \
    $(dbufs_count)

log_pass "dbufstats produces correct statistics passed"
