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
# When one page of a mapped file can't be written out, the pages after it
# still are.
#
# A page is written into its record, so the record has to be read first
# unless it's cached. If that read fails, so does the page's writeback. The
# writeback at unmount has to go on with the other pages: nothing writes them
# later, and the unmount doesn't report the loss.
#
# STRATEGY:
# 1. Write a file of $NREC records of 128K on a dataset that caches no data.
# 2. Map it, read it in, make record $BAD unreadable with zinject, and
#    overwrite the whole file through the mapping. Sync nothing.
# 3. Unmount the dataset, which writes the pages back. Clear the injection,
#    then export and import the pool, so that the file is read from disk.
# 4. Compare every record: all but $BAD must have the new data. $BAD must
#    have the old data, which shows that its writeback failed.
# 5. Do this with sync=always and sync=standard.
#

verify_runnable "global"

typeset -r NREC=8
typeset -r BAD=2
typeset -r FS=$TESTPOOL/wberror
typeset -r NEW=$TEST_BASE_DIR/wberror.new
typeset -r OLD=$TEST_BASE_DIR/wberror.old

function cleanup
{
	zinject -c all
	poolexists $TESTPOOL || log_must zpool import $TESTPOOL
	datasetexists $FS && destroy_dataset $FS
	rm -f $NEW $OLD
}

# Compare record $2 of file $1 with the 128K file $3.
function record_is
{
	dd if=$1 bs=128k skip=$2 count=1 2>/dev/null | cmp -s - $3
}

log_onexit cleanup
log_assert "One page that can't be written doesn't stop the others' writeback"

log_must eval "head -c 131072 /dev/zero | tr '\0' o > $OLD"
log_must eval "head -c 131072 /dev/zero | tr '\0' n > $NEW"

for sync in always standard; do
	typeset lost=""

	log_must zfs create -o sync=$sync -o recordsize=128k \
	    -o compression=off -o primarycache=metadata $FS
	typeset file=$(get_prop mountpoint $FS)/file
	log_must eval "head -c $((NREC * 131072)) /dev/zero |" \
	    "tr '\0' o > $file"
	sync_pool $TESTPOOL

	# zinject -b takes hexadecimal numbers
	typeset objset=$(printf "%x" $(get_prop objsetid $FS))
	typeset object=$(printf "%x" $(stat -c %i $file))
	log_must mmap_overwrite $file n \
	    "zinject -b $objset:$object:0:$BAD -e io $TESTPOOL"

	log_must zfs unmount $FS
	log_must zinject -c all
	log_must zpool export $TESTPOOL
	log_must zpool import $TESTPOOL

	for ((i = 0; i < NREC; i++)); do
		if ((i == BAD)); then
			record_is $file $i $OLD || log_fail "sync=$sync:" \
			    "record $i was written, so no writeback failed"
		else
			record_is $file $i $NEW || lost="$lost $i"
		fi
	done
	[[ -z $lost ]] ||
	    log_fail "sync=$sync: records$lost lost their new data"
	log_note "sync=$sync: every healthy record has the new data"

	log_must zfs destroy $FS
done

log_pass "One page that can't be written doesn't stop the others' writeback"
