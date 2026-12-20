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
log_must zfs create $ds
log_must mkdir -p $TESTDIR
log_must dd if=/dev/urandom of=$TESTDIR/page bs=4k count=1

# Create the log header before freezing so only replay can restore the file.
log_must dd if=/dev/zero of=/$ds/sync bs=1 count=1 conv=fsync
log_must zpool freeze $TESTPOOL

# Keep one journal open until fsync. Any intervening metadata operation
# or commit between the writes and ftruncate would end the run of writes
# that the truncate can supersede.
typeset before=$(kstat_dataset $ds zil_itx_needcopy_bytes)
log_must python3 - $file $TESTDIR/page <<'EOF'
import os
import sys

with open(sys.argv[2], "rb") as src:
    page = src.read()
data = os.urandom(4096)
with open(sys.argv[1], "xb", buffering=0) as journal:
    fd = journal.fileno()
    for i in range(8):
        if os.pwrite(fd, data, i * 4096) != len(data):
            sys.exit("short journal write")
    os.ftruncate(fd, 0)
    os.pwrite(fd, page, 0)
    os.fsync(fd)
EOF
typeset after=$(kstat_dataset $ds zil_itx_needcopy_bytes)

log_must zfs unmount $ds
log_must zpool export $TESTPOOL
log_must zpool import -f -d $VDIR $TESTPOOL
log_must cmp $TESTDIR/page $file
log_must test $((after - before)) -eq 4096

log_pass "Replay restored the replacement page and only that page was logged."
