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
# On a sync=always dataset, the kernel's periodic writeback writes out every
# file with expired dirty pages, not just one or two per run.
#
# The flusher gives ->writepages() a page budget in wbc->nr_to_write, and
# takes what was used off its count of pages to write. If zpl_writepages()
# hands back a budget larger than the one it was given, that count overflows
# to a negative number and the flusher stops until its next run.
#
# STRATEGY:
# 1. Make dirty pages expire after 1 s, and the flusher run every 5 s.
# 2. Dirty $NFILES files through shared mappings.
# 3. Leave them to the flusher: until the check is done, nothing here syncs,
#    unmounts or exports anything, as that would write the pages out too.
# 4. Wait at most $LIMIT s for all of them to be written out. A file gets
#    blocks allocated only when its pages have been written out and that txg
#    has synced (every zfs_txg_timeout seconds); stat(1) only reads that.
#
# The flusher needs one run for all the files: 6 to 8 s in testing, with the
# wait for the txg. One that stops early writes one or two files per run,
# 23 to 33 of them in $LIMIT s in testing.
#

verify_runnable "global"

typeset -r NFILES=200
typeset -r LIMIT=120
typeset -r FS=$TESTPOOL/wbalways
typeset -r VM=/proc/sys/vm
typeset expire interval

function cleanup
{
	log_must eval "echo $expire > $VM/dirty_expire_centisecs"
	log_must eval "echo $interval > $VM/dirty_writeback_centisecs"
	datasetexists $FS && destroy_dataset $FS
}

# Print how many of the files have been written out.
function count_written
{
	stat -c %b $dir/f* | awk '$1 >= 128 { n++ } END { print n + 0 }'
}

read -r expire < $VM/dirty_expire_centisecs
read -r interval < $VM/dirty_writeback_centisecs

log_onexit cleanup
log_assert "Periodic writeback cleans every dirty file with sync=always"

# Without compression, a written 64K file has at least 128 512-byte blocks.
log_must zfs create -o sync=always -o compression=off $FS
typeset dir=$(get_prop mountpoint $FS)

log_must eval "echo 100 > $VM/dirty_expire_centisecs"
log_must eval "echo 500 > $VM/dirty_writeback_centisecs"

log_must mmap_dirty $dir/f $NFILES 65536

typeset -i written=0 elapsed=0 start=$SECONDS
while ((written < NFILES && elapsed < LIMIT)); do
	sleep 1
	written=$(count_written)
	((elapsed = SECONDS - start))
done
log_note "$written of $NFILES files written out after $elapsed s"

((written == NFILES)) ||
    log_fail "only $written of $NFILES files were written out in $LIMIT s"

log_pass "Periodic writeback cleans every dirty file with sync=always"
