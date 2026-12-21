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

. $STF_SUITE/tests/functional/slog/slog.kshlib

#
# A rollback journal is truncated and reused between commits. Its
# first write starts below the new EOF, so checking the size at fsync cannot
# tell that the data belongs to the previous use of the file.
#
verify_runnable "global"

log_assert "A full truncate leaves only the replacement data to log."
log_onexit cleanup
log_must setup

typeset ds=$TESTPOOL/$TESTFS
typeset file=/$ds/journal
log_must zpool create $TESTPOOL $VDEV log mirror $LDEV
log_must zfs create -o recordsize=128k $ds
log_must mkdir -p $TESTDIR

function reuse_journal
{
	typeset size=$1
	typeset before after

	log_must dd if=/dev/urandom of=$TESTDIR/page bs=$size count=1
	# Give the pool a log header and a nonempty file. If replay loses
	# the truncate as well as the replacement, the old page survives.
	log_must dd if=/dev/zero of=$file bs=4k count=1 conv=fsync
	log_must zpool freeze $TESTPOOL

	# Keep one descriptor open so no intervening commit or metadata
	# operation separates the deferred writes from the truncate.
	before=$(kstat_dataset $ds zil_itx_needcopy_bytes)
	log_must python3 - $file $TESTDIR/page <<'EOF'
import os
import sys

with open(sys.argv[2], "rb") as src:
    page = src.read()
data = os.urandom(4096)
with open(sys.argv[1], "r+b", buffering=0) as journal:
    fd = journal.fileno()
    for i in range(8):
        if os.pwrite(fd, data, i * 4096) != len(data):
            sys.exit("short journal write")
    os.ftruncate(fd, 0)
    if os.pwrite(fd, page, 0) != len(page):
        sys.exit("short replacement write")
    os.fsync(fd)
EOF
	after=$(kstat_dataset $ds zil_itx_needcopy_bytes)
	log_must test $((after - before)) -eq $size
	log_must zfs unmount $ds
}

reuse_journal 4096
log_must zpool export $TESTPOOL
log_must zpool import -f -d $VDIR $TESTPOOL
log_must cmp $TESTDIR/page $file

# A 128K replacement spans log blocks. Lose its first continuation so
# replay must apply the truncate but discard the incomplete replacement.
reuse_journal 131072
log_must eval "zdb -ivvvvv $ds >$TESTDIR/zdb.out"
block=$(awk '
	/Block seqno/ { n++ }
	/, continued/ { print n; exit }' $TESTDIR/zdb.out)
[[ -n $block ]] || log_fail "No continuation of the replacement write"
dropped=$(kstat zil.zil_replay_split_dropped)
lose_zil_block $ds $block
log_must zpool import -f -d $VDIR $TESTPOOL
log_must test $(stat_size $file) -eq 0
log_must test $(( $(kstat zil.zil_replay_split_dropped) - dropped )) -ge 1

log_pass "Replay kept the truncate and applied only a complete replacement."
