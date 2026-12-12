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
. $STF_SUITE/tests/functional/rsend/rsend.kshlib
. $STF_SUITE/tests/functional/block_cloning/block_cloning.kshlib

#
# DESCRIPTION:
# When an incremental stream changes the block size of a file, the
# receiver frees the file and takes the new size if the records after
# its OBJECT record rewrite all of it.  CLONE records count, as WRITE
# records do.
#
# STRATEGY:
# 1. Write file1 as one 64k block and file2 as two, snapshot A, and
#    receive A into a file system with 128k records.
# 2. There, rewrite file2 as one 128k block, snapshot B, and receive
#    B back with the look-ahead cut to one record, so file2 keeps its
#    64k blocks on the source.
# 3. Truncate file2 on the source and clone file1 into it, snapshot C.
# 4. zfs send -k -i B C carries file2's block as a CLONE of file1.
# 5. The receive succeeds, and file2 takes the 64k block size,
#    matches the source and shares its block with file1; zdb -b is
#    clean.
#

verify_runnable "both"

function cleanup
{
	restore_tunable CHECK_FREE_RANGE_N
	destroy_dataset $POOL/cbr -r
	destroy_dataset $POOL2/cbr -r
	rm -f $BACKDIR/cbr-*
}

log_assert "CLONE records let a receive change a file's block size"
log_onexit cleanup

typeset src=$POOL/cbr
typeset dst=$POOL2/cbr

log_must zfs create -o recordsize=64k $src
typeset mnt=$(get_prop mountpoint $src)
log_must file_write -o create -f $mnt/file1 -b 65536 -c 1 -d R
log_must file_write -o create -f $mnt/file2 -b 65536 -c 2 -d R
log_must zfs snapshot $src@a
log_must eval "zfs send $src@a > $BACKDIR/cbr-full"
log_must eval "zfs recv -o recordsize=128k $dst < $BACKDIR/cbr-full"
typeset dmnt=$(get_prop mountpoint $dst)

log_must truncate -s 0 $dmnt/file2
log_must file_write -o overwrite -f $dmnt/file2 -b 131072 -c 1 -d R
log_must zfs snapshot $dst@b
log_must [ "$(stat_blksz $dmnt/file2)" = "131072" ]

log_must eval "zfs send -i $dst@a $dst@b > $BACKDIR/cbr-rev"
log_must save_tunable CHECK_FREE_RANGE_N
log_must set_tunable32 CHECK_FREE_RANGE_N 1
log_must eval "zfs recv $src < $BACKDIR/cbr-rev"
log_must restore_tunable CHECK_FREE_RANGE_N
log_must [ "$(stat_blksz $mnt/file2)" = "65536" ]

log_must truncate -s 0 $mnt/file2
log_must clonefile -f $mnt/file1 $mnt/file2
log_must sync_pool $POOL
log_must zfs snapshot $src@c
log_must [ "$(stat_blksz $mnt/file2)" = "65536" ]

log_must eval "zfs send -k -i $src@b $src@c > $BACKDIR/cbr-incr"
typeset obj1=$(get_objnum $mnt/file1)
typeset obj2=$(get_objnum $mnt/file2)
typeset n=$(zstream dump -v $BACKDIR/cbr-incr | \
    awk -v o1=$obj1 -v o2=$obj2 '
    $1 == "CLONE" && $4 == o2 && $7 == 0 && $10 == 65536 &&
        $19 == o1 { n++ }
    END { print n + 0 }')
log_must [ "$n" = "1" ]

log_must eval "zfs recv $dst < $BACKDIR/cbr-incr"
log_must have_same_content $mnt/file2 $dmnt/file2
log_must [ "$(stat_blksz $dmnt/file2)" = "65536" ]
log_must [ "$(get_same_blocks $dst file1 $dst file2)" = "0" ]
log_must zdb -b $POOL2

log_pass "CLONE records let a receive change a file's block size"
