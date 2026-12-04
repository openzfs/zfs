#!/bin/ksh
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

. $STF_SUITE/tests/functional/redacted_send/redacted.kshlib

#
# Description:
# Verify that a redaction list which keeps its snapshots in a spill block,
# as it does with more than 36 of them, passes a scrub and can grow to more
# blocks than its dnode has block pointers.
#
# Strategy:
# 1. Create 37 clones of sendfs and redact with respect to all of them
#    before they change anything. The redaction list is empty and has a
#    spill block.
# 2. Verify that a scrub finds no errors.
# 3. Overwrite every other block of a file in every clone and redact with
#    respect to all of them again. The list has 8200 entries, which take
#    three blocks.
# 4. Verify that a scrub finds no errors, and that a redacted stream is
#    received with those blocks redacted and no others.
# 5. Bookmark the received snapshot, which gives the bookmark a redaction
#    list of the same 37 snapshots, and verify that a scrub of that pool
#    finds no errors.
# 6. Destroy the three bookmarks, and verify that no list with a spill
#    block is left and that both pools scrub without errors.
#

typeset ds_name="list_spill"
typeset sendfs="$POOL/$ds_name"
typeset recvfs="$POOL2/$ds_name"
typeset clone="$POOL/${ds_name}_clone"
typeset tmpdir="$(get_prop mountpoint $POOL)/tmp"
typeset stream=$(mktemp $tmpdir/stream.XXXX)
typeset bs=512
# An entry of the list is 32 bytes, so two 128K blocks hold 8192 of them.
typeset entries=8200
typeset mntpnt pool

log_onexit redacted_cleanup $sendfs $recvfs

log_must zfs create -o recsize=$bs $sendfs
mntpnt=$(get_prop mountpoint $sendfs)
log_must dd if=/dev/urandom of=$mntpnt/f1 bs=$bs count=$((entries * 2))
log_must zfs snapshot $sendfs@snap

for i in {1..37}; do
	log_must zfs clone $sendfs@snap ${clone}$i
	log_must zfs snapshot ${clone}$i@snap
done

log_must zfs redact $sendfs@snap book1 $clone{1..37}@snap
log_must test "$(get_pool_prop feature@redaction_list_spill $POOL)" = "active"
log_must zpool scrub -w $POOL
log_must check_pool_status $POOL "errors" "No known data errors"

for i in {1..37}; do
	mntpnt=$(get_prop mountpoint ${clone}$i)
	log_must stride_dd -i /dev/urandom -o $mntpnt/f1 -b $bs -s 2 \
	    -c $entries
	log_must zfs snapshot ${clone}$i@snap2
done

log_must zfs redact $sendfs@snap book2 $clone{1..37}@snap2
log_must zpool sync $POOL
log_must eval "zdb $sendfs#book2 | grep -q 'Length: $entries\$'"
log_must zpool scrub -w $POOL
log_must check_pool_status $POOL "errors" "No known data errors"

log_must eval "zfs send --redact book2 $sendfs@snap >$stream"
log_must eval "zfs recv $recvfs <$stream"
compare_files $sendfs $recvfs "f1" "$(awk -v n=$entries -v bs=$bs \
    'BEGIN { for (i = 0; i < n; i++) print i * 2 * bs "," bs }')"

log_must zfs bookmark $recvfs@snap $recvfs#book
log_must test "$(get_pool_prop feature@redaction_list_spill $POOL2)" = "active"
log_must zpool scrub -w $POOL2
log_must check_pool_status $POOL2 "errors" "No known data errors"

log_must zfs destroy $recvfs#book
log_must zfs destroy $sendfs#book1
log_must zfs destroy $sendfs#book2
for pool in $POOL $POOL2; do
	log_must test \
	    "$(get_pool_prop feature@redaction_list_spill $pool)" = "enabled"
	log_must zpool scrub -w $pool
	log_must check_pool_status $pool "errors" "No known data errors"
done

log_pass "A redaction list with a spill block passes a scrub and can grow."
