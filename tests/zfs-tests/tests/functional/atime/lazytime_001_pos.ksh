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
#	Verify that the Linux lazytime mount option defers atime
#	persistence.  A read updates the in-memory atime while the on-disk
#	atime remains unchanged until a VFS sync flushes it.
#
# STRATEGY:
#	1. Set atime=on and relatime=off, create a file, and set a known
#	   access time.
#	2. Sync the pool and verify the on-disk atime matches the baseline.
#	3. Remount the dataset with lazytime and verify /proc/mounts shows
#	   the option.
#	4. Read the file and verify the in-memory atime advanced.
#	5. Sync the pool only and verify the on-disk atime is still old.
#	6. Run sync(2), sync the pool, and verify the on-disk atime matches
#	   the in-memory atime.
#

verify_runnable "both"

if ! is_linux; then
	log_unsupported "lazytime is Linux-only"
fi

log_assert "lazytime defers atime persistence until sync"

mtpt=""
file=""
obj=""
ds="$TESTPOOL/$TESTFS"

function mount_has_option # <mountpoint> <option>
{
	typeset mnt=$1
	typeset opt=$2

	LC_ALL=C awk -v mnt="$mnt" -v opt="$opt" '
	    $2 == mnt && $3 == "zfs" {
		n = split($4, opts, ",")
		for (i = 1; i <= n; i++) {
			if (opts[i] == opt) {
				found = 1
				exit
			}
		}
	    }
	    END { exit !found }' /proc/mounts
}

function remount_option # <mountpoint> <option>
{
	LC_ALL=C mount -i -o "remount,$2" "$1"
}

function get_inode_atime # <path>
{
	typeset path=$1
	typeset atime
	typeset status

	atime=$(stat -c %X "$path" 2>/dev/null)
	status=$?
	if (( status != 0 )) || [[ -z $atime || $atime == *[!0-9]* ]]; then
		print -u2 "cannot get in-memory atime for $path"
		return 1
	fi

	print -r -- "$atime"
}

function get_disk_atime # <dataset> <object>
{
	typeset dataset=$1
	typeset object=$2
	typeset out
	typeset str
	typeset epoch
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

	str=$(print -r -- "$out" |
	    awk -F '\t' '$2 == "atime" { print $3; exit }')
	if [[ -z $str ]]; then
		print -u2 "no atime field in zdb output for $dataset $object"
		return 1
	fi

	epoch=$(LC_ALL=C date -d "$str" +%s 2>/dev/null)
	status=$?
	if (( status != 0 )) || [[ -z $epoch || $epoch == *[!0-9]* ]]; then
		print -u2 "cannot convert zdb atime '$str' to epoch"
		return 1
	fi

	print -r -- "$epoch"
}

function cleanup
{
	[[ -n $file ]] && log_must rm -f "$file"

	if [[ -n $mtpt ]] && ismounted "$mtpt" zfs; then
		log_must remount_option "$mtpt" nolazytime
		if mount_has_option "$mtpt" lazytime; then
			log_fail "lazytime is still set on $mtpt"
		fi
	fi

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
file="$mtpt/lazytime.$$.file"

log_must zfs set atime=on "$ds"
log_must zfs set relatime=off "$ds"

log_must touch "$file"
obj=$(get_objnum "$file") ||
    log_fail "failed to get object number for $file"
if [[ -z $obj || $obj == *[!0-9]* ]]; then
	log_fail "invalid object number '$obj' for $file"
fi

baseline_atime=1000000000
log_must touch -a -d "@$baseline_atime" "$file"
log_must sync
sync_pool "$TESTPOOL" true

disk_atime=$(get_disk_atime "$ds" "$obj") ||
    log_fail "failed to read baseline on-disk atime for $file"
log_note "baseline on-disk atime: $disk_atime"
if (( disk_atime != baseline_atime )); then
	log_fail "baseline on-disk atime is $disk_atime," \
	    "expected $baseline_atime"
fi

log_must remount_option "$mtpt" lazytime
if ! mount_has_option "$mtpt" lazytime; then
	log_fail "lazytime is missing from /proc/mounts for $mtpt"
fi

log_must eval "cat \"$file\" > /dev/null"
live_atime=$(get_inode_atime "$file") ||
    log_fail "failed to read in-memory atime for $file"
log_note "in-memory atime after read: $live_atime"
if (( live_atime <= baseline_atime )); then
	log_fail "in-memory atime did not advance: $live_atime"
fi

sync_pool "$TESTPOOL" true
disk_atime=$(get_disk_atime "$ds" "$obj") ||
    log_fail "failed to read on-disk atime before sync"
if (( disk_atime != baseline_atime )); then
	log_fail "lazytime persisted atime before sync: $disk_atime"
fi

log_must sync
sync_pool "$TESTPOOL" true
disk_atime=$(get_disk_atime "$ds" "$obj") ||
    log_fail "failed to read on-disk atime after sync"
log_note "on-disk atime after sync: $disk_atime"
if (( disk_atime != live_atime )); then
	log_fail "on-disk atime $disk_atime != in-memory atime $live_atime"
fi

log_pass "lazytime defers atime persistence until sync passes."
