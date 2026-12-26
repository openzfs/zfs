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
#	Verify that a non-lazy timestamp update that cannot reserve quota
#	space leaves the in-memory and on-disk times unchanged.
#
# STRATEGY:
#	1. Set atime=on, relatime=off and compression=off, create a file
#	   with fixed old atime and mtime, sync and record the baseline.
#	2. Fill the dataset quota so a timestamp transaction cannot
#	   reserve space.
#	3. Read the file: the read succeeds, the in-memory atime stays at
#	   the baseline and the on-disk atime does not change.
#	4. Remove the quota limit, read again and verify atime advances in
#	   memory and persists on disk.
#

verify_runnable "both"

if ! is_linux; then
	log_unsupported "update_time is Linux-only"
fi

log_assert "failed timestamp update leaves times unchanged"

mtpt=""
file=""
fill_file=""
obj=""
ds="$TESTPOOL/$TESTFS"

# EDQUOT on Linux.
typeset -i edquot=122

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
	typeset line
	typeset epoch
	typeset status

	out=$(LC_ALL=C zdb -dddd "$dataset" "$object")
	status=$?
	if (( status != 0 )); then
		print -u2 "zdb -dddd $dataset $object exited $status"
		return 1
	fi
	if [[ -z $out ]]; then
		print -u2 "zdb -dddd $dataset $object produced no output"
		return 1
	fi

	line=$(print -r -- "$out" |
	    awk -F '\t' '$2 == "atime" { print $3; exit }')
	if [[ -z $line ]]; then
		print -u2 "no atime field in zdb output for $dataset $object"
		return 1
	fi

	epoch=$(LC_ALL=C date -d "$line" +%s 2>/dev/null)
	status=$?
	if (( status != 0 )) || [[ -z $epoch || $epoch == *[!0-9]* ]]; then
		print -u2 "cannot convert zdb atime '$line' to epoch"
		return 1
	fi

	print -r -- "$epoch"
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
	[[ -n $fill_file ]] && log_must rm -f "$fill_file"

	if datasetexists "$ds"; then
		log_must zfs set quota=none "$ds"
		log_must zfs inherit atime "$ds"
		log_must zfs inherit relatime "$ds"
		log_must zfs inherit compression "$ds"
	fi

	return 0
}

log_onexit cleanup

mtpt=$(get_prop mountpoint "$ds") ||
    log_fail "failed to get mountpoint for $ds"
if [[ -z $mtpt ]]; then
	log_fail "empty mountpoint for $ds"
fi
file="$mtpt/update_time_002.$$.file"
fill_file="$mtpt/update_time_002.$$.fill"

log_must zfs set atime=on "$ds"
log_must zfs set relatime=off "$ds"
log_must zfs set compression=off "$ds"

base_atime=1000000000
base_mtime=1000000001

log_must touch "$file"
log_must dd if=/dev/zero of="$file" bs=1 count=1
log_must touch -a -d "@$base_atime" "$file"
log_must touch -m -d "@$base_mtime" "$file"

obj=$(get_objnum "$file") ||
    log_fail "failed to get object number for $file"
if [[ -z $obj || $obj == *[!0-9]* ]]; then
	log_fail "invalid object number '$obj' for $file"
fi

log_must sync
sync_pool "$TESTPOOL" true

live_base=$(get_inode_atime "$file") ||
    log_fail "failed to read baseline in-memory atime"
disk_base=$(get_disk_atime "$ds" "$obj") ||
    log_fail "failed to read baseline on-disk atime"
log_note "baseline atime in-memory=$live_base on-disk=$disk_base"
if (( live_base != base_atime || disk_base != base_atime )); then
	log_fail "baseline atime is in-memory $live_base / on-disk" \
	    "$disk_base, expected $base_atime"
fi

# Fill the quota so dmu_tx_assign() cannot reserve space for the SA
# timestamp write.
typeset -i quota_bytes quota_blocks fill_blocks rc
((quota_bytes = 4 * 1024 * 1024))
((quota_blocks = quota_bytes / 8192))
((fill_blocks = quota_blocks * 2))
log_must zfs set quota=$quota_bytes "$ds"

fill_out=$(file_write -o create -f "$fill_file" -b 8192 \
    -c $fill_blocks -d 0 2>&1)
rc=$?
if (( rc != edquot )); then
	log_fail "quota fill returned $rc, expected $edquot: $fill_out"
fi
sync_pool "$TESTPOOL" true

# The read must succeed, but the failed timestamp transaction leaves
# atime at the baseline in memory and on disk.
log_must eval "cat \"$file\" > /dev/null"
live_atime=$(get_inode_atime "$file") ||
    log_fail "failed to read in-memory atime after failed update"
if (( live_atime != base_atime )); then
	log_fail "in-memory atime changed on failed update: live" \
	    "$live_atime, expected $base_atime"
fi

sync_pool "$TESTPOOL" true
disk_atime=$(get_disk_atime "$ds" "$obj") ||
    log_fail "failed to read on-disk atime after failed update"
if (( disk_atime != base_atime )); then
	log_fail "on-disk atime changed on failed update: $disk_atime," \
	    "expected $base_atime"
fi

# With quota headroom the same read advances and persists atime.
log_must zfs set quota=none "$ds"
log_must eval "cat \"$file\" > /dev/null"
live_atime=$(get_inode_atime "$file") ||
    log_fail "failed to read in-memory atime after quota removal"
if (( live_atime <= base_atime )); then
	log_fail "in-memory atime did not advance after quota removal:" \
	    "$live_atime"
fi

sync_pool "$TESTPOOL" true
disk_atime=$(get_disk_atime "$ds" "$obj") ||
    log_fail "failed to read on-disk atime after quota removal"
if (( disk_atime != live_atime )); then
	log_fail "on-disk atime $disk_atime != in-memory atime" \
	    "$live_atime"
fi

log_pass "failed timestamp update leaves times unchanged"
