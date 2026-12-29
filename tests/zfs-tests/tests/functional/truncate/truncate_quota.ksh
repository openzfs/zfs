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
# DESCRIPTION:
# Verify that an extending truncate(2) or ftruncate(2) refused with EDQUOT
# does not change the VFS file size (st_size) or leave it inconsistent with
# readable file contents.
#
# STRATEGY:
# 1. Create a dataset with a quota and compression disabled.
# 2. Create an empty file and a small non-empty file, then fill the quota.
# 3. Attempt extending ftruncate(2) and truncate(2) on both files and verify
#    each fails while st_size and readable bytes stay at the original size,
#    both immediately and after syncing the pool.
# 4. Free space, verify extending ftruncate(2) now succeeds, and confirm
#    st_size and readable bytes match the new size.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/truncate/truncate.cfg

verify_runnable "both"

typeset ds="$TESTPOOL/$TESTFS/quota_trunc"

function cleanup
{
	if datasetexists "$ds"; then
		destroy_dataset "$ds" -f
	fi
}

function verify_size_and_read # <file> <expected_size>
{
	typeset file="$1"
	typeset -i expected="$2"
	typeset -i st_sz
	typeset -i rd_sz

	st_sz=$(stat_size "$file")
	rd_sz=$(set -o pipefail; dd if="$file" bs=65536 2>/dev/null | wc -c) ||
	    log_fail "Failed to read $file"
	verify_eq "$st_sz" "$expected" "st_size of $file"
	verify_eq "$rd_sz" "$expected" "readable bytes of $file"
}

log_assert "Refused extending truncate/ftruncate must not modify st_size"
log_onexit cleanup

log_must zfs create -o quota=64M -o compression=off "$ds"
typeset mnt
mnt=$(get_prop mountpoint "$ds")

typeset f_empty="$mnt/empty"
typeset f_small="$mnt/small"

log_must touch "$f_empty"
log_must dd if=/dev/zero of="$f_small" bs=1024 count=1
log_must sync_pool "$TESTPOOL"

verify_size_and_read "$f_empty" 0
verify_size_and_read "$f_small" 1024

# Fill the dataset to its quota so extending truncates fail with EDQUOT.
dd if=/dev/zero of="$mnt/fill1" bs=1M 2>/dev/null
log_must sync_pool "$TESTPOOL"
dd if=/dev/zero of="$mnt/fill2" bs=4k 2>/dev/null
log_must sync_pool "$TESTPOOL"

# Extending ftruncate(2) and truncate(2) on a 0-byte file must fail and keep
# st_size and readable length at 0.
log_mustnot truncate_test -f -s 40512 "$f_empty"
verify_size_and_read "$f_empty" 0

log_mustnot truncate_test -s 40512 "$f_empty"
verify_size_and_read "$f_empty" 0

log_must sync_pool "$TESTPOOL"
verify_size_and_read "$f_empty" 0

# Extending ftruncate(2) and truncate(2) on a non-empty file must fail and
# keep st_size and readable length at 1024.
log_mustnot truncate_test -f -s 65536 "$f_small"
verify_size_and_read "$f_small" 1024

log_mustnot truncate_test -s 65536 "$f_small"
verify_size_and_read "$f_small" 1024

log_must sync_pool "$TESTPOOL"
verify_size_and_read "$f_small" 1024

# Free space and verify that extending ftruncate(2) now succeeds cleanly and
# that st_size and readable bytes both reflect the new length.
log_must rm -f "$mnt/fill1" "$mnt/fill2"
log_must sync_pool "$TESTPOOL"

log_must truncate_test -f -s 40512 "$f_empty"
verify_size_and_read "$f_empty" 40512

log_must truncate_test -f -s 512 "$f_small"
verify_size_and_read "$f_small" 512

log_pass "Refused extending truncate/ftruncate preserves st_size"
