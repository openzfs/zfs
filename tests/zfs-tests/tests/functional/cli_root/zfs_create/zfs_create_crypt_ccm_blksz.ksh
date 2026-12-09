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
# Copyright (c) 2026, Tigerblue77.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zfs_load-key/zfs_load-key_common.kshlib

#
# DESCRIPTION:
# AES-CCM cannot encrypt a 16M block, so a file system encrypted with it
# accepts a 16M recordsize but gives its files blocks of at most 8M, a
# volume encrypted with it refuses a 16M volblocksize, and a non-raw
# receive of 16M blocks into it fails.
#
# STRATEGY:
# 1. Verify that 'zfs create' refuses an aes-256-ccm volume with
#    volblocksize=16M.
# 2. Create aes-256-ccm and aes-256-gcm file systems with recordsize=16M
#    and verify that the property reads back as 16M on both.
# 3. Verify that an empty file suggests 8M I/O on aes-256-ccm and 16M on
#    aes-256-gcm.
# 4. Write 16M of incompressible data to each, sync it, and verify that
#    it reads back, in 8M blocks on aes-256-ccm and a 16M block on
#    aes-256-gcm.
# 5. Lower the aes-256-ccm recordsize and raise it to 16M again with
#    'zfs set', and verify that a new file still gets 8M blocks.
# 6. Verify that a 'zfs send -L' stream with 16M blocks is refused by a
#    non-raw receive below aes-256-ccm, and that the stream without -L
#    is not.
#

verify_runnable "both"

typeset fs=$TESTPOOL/$TESTFS1
typeset vol=$TESTPOOL/$TESTVOL1
typeset keyfile=$TEST_BASE_DIR/keyfile.$$
typeset srcfile=$TEST_BASE_DIR/srcfile.$$

function cleanup
{
	datasetexists $fs && destroy_dataset $fs -r
	datasetexists $vol && destroy_dataset $vol -f
	rm -f $keyfile $srcfile
}

#
# Print the data block size of a file, as zdb reports it.
#
function file_dblk # <dataset> <file>
{
	typeset obj=$(get_objnum $2)

	zdb -K $keyfile -dddd $1 $obj | awk '/ZFS plain file/ {print $4}'
}

log_onexit cleanup

log_assert "aes-*-ccm file systems give files blocks of at most 8M"

log_must eval "echo -n '$RAWKEY' > $keyfile"
typeset key="-o keyformat=raw -o keylocation=file://$keyfile"

log_must zfs create -o compression=off $fs
zfs set recordsize=16M $fs || log_unsupported "recordsize=16M not available"

log_mustnot zfs create -o encryption=aes-256-ccm $key -o volblocksize=16M \
    -V 64M $vol
log_mustnot datasetexists $vol

log_must zfs create -o encryption=aes-256-ccm $key -o recordsize=16M $fs/ccm
log_must zfs create -o encryption=aes-256-gcm $key -o recordsize=16M $fs/gcm
log_must test "$(get_prop recordsize $fs/ccm)" = "16777216"
log_must test "$(get_prop recordsize $fs/gcm)" = "16777216"

typeset mntpnt=$(get_prop mountpoint $fs)
log_must touch $mntpnt/ccm/empty $mntpnt/gcm/empty
log_must test "$(stat_blksz $mntpnt/ccm/empty)" = "8388608"
log_must test "$(stat_blksz $mntpnt/gcm/empty)" = "16777216"

log_must dd if=/dev/urandom of=$srcfile bs=1M count=16
log_must cp $srcfile $mntpnt/ccm/file
log_must cp $srcfile $mntpnt/gcm/file
log_must zpool sync $TESTPOOL
log_must cmp $srcfile $mntpnt/ccm/file
log_must cmp $srcfile $mntpnt/gcm/file
log_must test "$(file_dblk $fs/ccm $mntpnt/ccm/file)" = "8M"
log_must test "$(file_dblk $fs/gcm $mntpnt/gcm/file)" = "16M"

log_must zfs set recordsize=1M $fs/ccm
log_must zfs set recordsize=16M $fs/ccm
log_must cp $srcfile $mntpnt/ccm/file2
log_must zpool sync $TESTPOOL
log_must cmp $srcfile $mntpnt/ccm/file2
log_must test "$(file_dblk $fs/ccm $mntpnt/ccm/file2)" = "8M"

log_must cp $srcfile $mntpnt/file
log_must zfs snapshot $fs@snap
log_mustnot eval "zfs send -L $fs@snap | zfs receive $fs/ccm/recv"
log_mustnot datasetexists $fs/ccm/recv
log_must eval "zfs send $fs@snap | zfs receive $fs/ccm/recv"
log_must cmp $srcfile $mntpnt/ccm/recv/file

log_pass "aes-*-ccm file systems give files blocks of at most 8M"
