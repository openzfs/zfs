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
# Copyright (c) 2026 by Umer Saleem.  All rights reserved.
#

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
#	Verify that non-lazy inode timestamp updates persist immediately
#	and only change the requested fields.
#
# STRATEGY:
#	1. Set atime=on and relatime=off, create a file and pin fixed old
#	   atime and mtime values.
#	2. Sync, sync the pool and record the baseline on-disk times.
#	3. Read the file: atime advances in memory and on disk after a
#	   pool sync; mtime and ctime do not change.
#	4. touch -a: atime persists after a pool sync, mtime stays and
#	   ctime advances.
#	5. touch -m: mtime persists, atime stays and ctime advances.
#	6. Export and import the pool and verify the values persist.
#	7. With atime=off, a read leaves the on-disk atime unchanged.
#

verify_runnable "both"

if ! is_linux; then
	log_unsupported "update_time is Linux-only"
fi

log_assert "non-lazy timestamp updates persist immediately with field isolation"

mtpt=""
file=""
file_off=""
obj=""
obj_off=""
ds="$TESTPOOL/$TESTFS"

#
# Wait until the wall clock is at least two seconds past the current second.
# A single second boundary is not enough because the coarse clock used for
# inode timestamps can still report the previous second just after a tick.
#
function wait_next_second
{
	typeset now
	typeset cur
	typeset -i i

	now=$(date +%s)
	for ((i = 0; i < 100; i++)); do
		sleep 0.1
		cur=$(date +%s)
		if (( cur >= now + 2 )); then
			return 0
		fi
	done

	print -u2 "clock did not pass the next second"
	return 1
}

function get_inode_times # <path>
{
	typeset path=$1
	typeset out
	typeset status

	out=$(stat -c '%X %Y %Z' "$path" 2>/dev/null)
	status=$?
	if (( status != 0 )) || [[ -z $out ]]; then
		print -u2 "cannot get in-memory times for $path"
		return 1
	fi

	print -r -- "$out"
}

function parse_disk_time # <zdb output> <field>
{
	typeset out=$1
	typeset field=$2
	typeset str
	typeset epoch
	typeset status

	str=$(print -r -- "$out" |
	    awk -F '\t' -v f="$field" '$2 == f { print $3; exit }')
	if [[ -z $str ]]; then
		print -u2 "no $field field in zdb output"
		return 1
	fi

	epoch=$(LC_ALL=C date -d "$str" +%s 2>/dev/null)
	status=$?
	if (( status != 0 )) || [[ -z $epoch || $epoch == *[!0-9]* ]]; then
		print -u2 "cannot convert zdb $field '$str' to epoch"
		return 1
	fi

	print -r -- "$epoch"
}

function get_disk_times # <dataset> <object>
{
	typeset dataset=$1
	typeset object=$2
	typeset out
	typeset atime mtime ctime
	typeset status

	out=$(zdb -dddd "$dataset" "$object")
	status=$?
	if (( status != 0 )); then
		print -u2 "zdb -dddd $dataset $object exited $status"
		return 1
	fi
	if [[ -z $out ]]; then
		print -u2 "zdb -dddd $dataset $object produced no output"
		return 1
	fi

	atime=$(parse_disk_time "$out" atime) || return 1
	mtime=$(parse_disk_time "$out" mtime) || return 1
	ctime=$(parse_disk_time "$out" ctime) || return 1

	print -r -- "$atime $mtime $ctime"
}

function import_testpool
{
	if ! zpool import "$TESTPOOL" >/dev/null 2>&1; then
		log_must zpool import -d "$TEST_BASE_DIR" "$TESTPOOL"
	fi
}

function cleanup
{
	if ! poolexists "$TESTPOOL"; then
		import_testpool
	fi

	if [[ -n $mtpt ]] && datasetexists "$ds" &&
	    ! ismounted "$mtpt" zfs; then
		log_must zfs mount "$ds"
	fi

	[[ -n $file ]] && log_must rm -f "$file"
	[[ -n $file_off ]] && log_must rm -f "$file_off"

	if datasetexists "$ds"; then
		log_must zfs inherit atime "$ds"
		log_must zfs inherit relatime "$ds"
	fi

	return 0
}

log_onexit cleanup

mtpt=$(get_prop mountpoint "$ds") ||
    log_fail "failed to get mountpoint for $ds"
if [[ -z $mtpt ]]; then
	log_fail "empty mountpoint for $ds"
fi
file="$mtpt/update_time_001.$$.file"
file_off="$mtpt/update_time_001.$$.off"

# Step 1: configure properties, create the file and pin fixed timestamps.
log_must zfs set atime=on "$ds"
log_must zfs set relatime=off "$ds"

base_atime=1000000000
base_mtime=1000000001
touch_atime=1000000010
touch_mtime=1000000011

# Pin fixed old atime/mtime, then wait so the baseline ctime is older than
# the later current-time updates.
log_must touch "$file"
log_must touch -a -d "@$base_atime" "$file"
log_must touch -m -d "@$base_mtime" "$file"
wait_next_second || log_fail "clock did not advance to the next second"

obj=$(get_objnum "$file") ||
    log_fail "failed to get object number for $file"
if [[ -z $obj || $obj == *[!0-9]* ]]; then
	log_fail "invalid object number '$obj' for $file"
fi

# Step 2: sync and capture the baseline on-disk times.
log_must sync
sync_pool "$TESTPOOL" true

base_disk=$(get_disk_times "$ds" "$obj") ||
    log_fail "failed to read baseline on-disk times for $file"
read -r base_disk_atime base_disk_mtime base_disk_ctime <<< "$base_disk"
log_note "baseline on-disk atime/mtime/ctime:" \
    "$base_disk_atime/$base_disk_mtime/$base_disk_ctime"
if (( base_disk_atime != base_atime )); then
	log_fail "baseline on-disk atime is $base_disk_atime," \
	    "expected $base_atime"
fi
if (( base_disk_mtime != base_mtime )); then
	log_fail "baseline on-disk mtime is $base_disk_mtime," \
	    "expected $base_mtime"
fi

in_base=$(get_inode_times "$file") ||
    log_fail "failed to read baseline in-memory times for $file"
read -r in_atime_before in_mtime_before in_ctime_before <<< "$in_base"
if (( in_atime_before != base_atime )); then
	log_fail "baseline in-memory atime is $in_atime_before," \
	    "expected $base_atime"
fi
if (( in_mtime_before != base_mtime )); then
	log_fail "baseline in-memory mtime is $in_mtime_before," \
	    "expected $base_mtime"
fi
if (( in_ctime_before != base_disk_ctime )); then
	log_fail "baseline in-memory ctime $in_ctime_before != on-disk" \
	    "$base_disk_ctime"
fi

# Step 3: a read must persist atime immediately under a pool sync only.
log_must eval "cat \"$file\" > /dev/null"

in_after=$(get_inode_times "$file") ||
    log_fail "failed to read in-memory times after read for $file"
read -r in_atime in_mtime in_ctime <<< "$in_after"
log_note "in-memory times after read: $in_atime/$in_mtime/$in_ctime"
if (( in_atime <= base_atime )); then
	log_fail "in-memory atime did not advance: $in_atime"
fi
if (( in_mtime != in_mtime_before )); then
	log_fail "in-memory mtime changed on read: $in_mtime" \
	    "!= $in_mtime_before"
fi
if (( in_ctime != in_ctime_before )); then
	log_fail "in-memory ctime changed on read: $in_ctime" \
	    "!= $in_ctime_before"
fi

sync_pool "$TESTPOOL" true
disk=$(get_disk_times "$ds" "$obj") ||
    log_fail "failed to read on-disk times after read"
read -r disk_atime disk_mtime disk_ctime <<< "$disk"
log_note "on-disk times after read and pool sync:" \
    "$disk_atime/$disk_mtime/$disk_ctime"
if (( disk_atime != in_atime )); then
	log_fail "on-disk atime $disk_atime != live atime $in_atime"
fi
if (( disk_mtime != base_mtime )); then
	log_fail "on-disk mtime is $disk_mtime, expected $base_mtime"
fi
if (( disk_ctime != base_disk_ctime )); then
	log_fail "on-disk ctime is $disk_ctime, expected" \
	    "$base_disk_ctime"
fi

# Step 4: explicit touch -a must persist immediately and advance ctime.
wait_next_second || log_fail "clock did not advance to the next second"
log_must touch -a -d "@$touch_atime" "$file"

in_after=$(get_inode_times "$file") ||
    log_fail "failed to read in-memory times after touch -a"
read -r in_atime in_mtime in_ctime <<< "$in_after"
if (( in_atime != touch_atime )); then
	log_fail "in-memory atime is $in_atime, expected $touch_atime"
fi
if (( in_mtime != base_mtime )); then
	log_fail "in-memory mtime changed on touch -a: $in_mtime"
fi

sync_pool "$TESTPOOL" true
disk=$(get_disk_times "$ds" "$obj") ||
    log_fail "failed to read on-disk times after touch -a"
read -r disk_atime disk_mtime disk_ctime <<< "$disk"
log_note "on-disk times after touch -a:" \
    "$disk_atime/$disk_mtime/$disk_ctime"
if (( disk_atime != touch_atime )); then
	log_fail "on-disk atime is $disk_atime, expected $touch_atime"
fi
if (( disk_mtime != base_mtime )); then
	log_fail "on-disk mtime is $disk_mtime, expected $base_mtime"
fi
if (( disk_ctime <= base_disk_ctime )); then
	log_fail "on-disk ctime did not advance: $disk_ctime" \
	    "<= $base_disk_ctime"
fi
ctime_after_a=$disk_ctime

# Step 5: explicit touch -m must leave atime unchanged and advance ctime.
wait_next_second || log_fail "clock did not advance to the next second"
log_must touch -m -d "@$touch_mtime" "$file"

in_after=$(get_inode_times "$file") ||
    log_fail "failed to read in-memory times after touch -m"
read -r in_atime in_mtime in_ctime <<< "$in_after"
if (( in_mtime != touch_mtime )); then
	log_fail "in-memory mtime is $in_mtime, expected $touch_mtime"
fi
if (( in_atime != touch_atime )); then
	log_fail "in-memory atime changed on touch -m: $in_atime"
fi

sync_pool "$TESTPOOL" true
disk=$(get_disk_times "$ds" "$obj") ||
    log_fail "failed to read on-disk times after touch -m"
read -r disk_atime disk_mtime disk_ctime <<< "$disk"
log_note "on-disk times after touch -m:" \
    "$disk_atime/$disk_mtime/$disk_ctime"
if (( disk_mtime != touch_mtime )); then
	log_fail "on-disk mtime is $disk_mtime, expected $touch_mtime"
fi
if (( disk_atime != touch_atime )); then
	log_fail "on-disk atime is $disk_atime, expected $touch_atime"
fi
if (( disk_ctime <= ctime_after_a )); then
	log_fail "on-disk ctime did not advance: $disk_ctime" \
	    "<= $ctime_after_a"
fi
final_ctime=$disk_ctime

# Step 6: export and import and verify the persisted final values.
log_must zpool export "$TESTPOOL"
import_testpool
if ! ismounted "$mtpt" zfs; then
	log_must zfs mount "$ds"
fi

in_after=$(get_inode_times "$file") ||
    log_fail "failed to read in-memory times after import"
read -r in_atime in_mtime in_ctime <<< "$in_after"
disk=$(get_disk_times "$ds" "$obj") ||
    log_fail "failed to read on-disk times after import"
read -r disk_atime disk_mtime disk_ctime <<< "$disk"
log_note "times after export/import:" \
    "$disk_atime/$disk_mtime/$disk_ctime"
if (( in_atime != touch_atime || disk_atime != touch_atime )); then
	log_fail "atime after import is in-memory $in_atime / on-disk" \
	    "$disk_atime, expected $touch_atime"
fi
if (( in_mtime != touch_mtime || disk_mtime != touch_mtime )); then
	log_fail "mtime after import is in-memory $in_mtime / on-disk" \
	    "$disk_mtime, expected $touch_mtime"
fi
if (( in_ctime != final_ctime || disk_ctime != final_ctime )); then
	log_fail "ctime after import is in-memory $in_ctime / on-disk" \
	    "$disk_ctime, expected $final_ctime"
fi

# Step 7: with atime=off a read must leave the on-disk atime unchanged.
log_must zfs set atime=off "$ds"
log_must touch "$file_off"
log_must touch -a -d "@$base_atime" "$file_off"
log_must touch -m -d "@$base_mtime" "$file_off"
obj_off=$(get_objnum "$file_off") ||
    log_fail "failed to get object number for $file_off"
if [[ -z $obj_off || $obj_off == *[!0-9]* ]]; then
	log_fail "invalid object number '$obj_off' for $file_off"
fi
sync_pool "$TESTPOOL" true

disk=$(get_disk_times "$ds" "$obj_off") ||
    log_fail "failed to read atime=off baseline on-disk times"
disk_atime=${disk%% *}
if (( disk_atime != base_atime )); then
	log_fail "atime=off baseline on-disk atime is $disk_atime," \
	    "expected $base_atime"
fi

in_before=$(get_inode_times "$file_off") ||
    log_fail "failed to read atime=off in-memory times"
in_atime_before=${in_before%% *}
log_must eval "cat \"$file_off\" > /dev/null"
in_after=$(get_inode_times "$file_off") ||
    log_fail "failed to read atime=off in-memory times after read"
in_atime=${in_after%% *}
if (( in_atime != in_atime_before )); then
	log_fail "atime=off in-memory atime changed on read: $in_atime"
fi

sync_pool "$TESTPOOL" true
disk=$(get_disk_times "$ds" "$obj_off") ||
    log_fail "failed to read atime=off on-disk times after read"
disk_atime=${disk%% *}
if (( disk_atime != base_atime )); then
	log_fail "atime=off on-disk atime changed on read: $disk_atime"
fi

log_pass "non-lazy timestamp field-isolated persistence passes."
