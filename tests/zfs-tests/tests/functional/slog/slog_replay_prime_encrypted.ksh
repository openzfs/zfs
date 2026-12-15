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
# Copyright (c) 2026, Amazon.com, Inc. or its affiliates.
#

. $STF_SUITE/tests/functional/slog/slog.kshlib

#
# DESCRIPTION:
#	Verify ZIL replay with ARC priming is correct for an encrypted file
#	system, whose log records priming must decrypt.
#
# STRATEGY:
#	1. Create an encrypted file system with files and a directory.
#	2. Freeze the pool and log writes, creates, removes, renames, links
#	   and setattrs.
#	3. Copy the file system, export the pool and save the vdevs.
#	4. Import, loading the key, with priming enabled, and verify priming
#	   ran and the file system matches the copy.
#	5. Restore the saved vdevs, import with priming disabled, and verify
#	   the file system matches the copy and that priming had read the
#	   blocks replay needed.
#

verify_runnable "global"

typeset FS=/$TESTPOOL/$TESTFS
typeset KEYFILE=$TEST_BASE_DIR/prime_key.$$

function cleanup_prime_encrypted
{
	prime_restore
	cleanup
	rm -f $KEYFILE
}

log_assert "ZIL replay with ARC priming is correct for an encrypted dataset"
log_onexit cleanup_prime_encrypted

log_must setup
prime_save

log_must eval "echo password > $KEYFILE"
log_must zpool create $TESTPOOL $VDEV log $SDEV
log_must zfs create -o encryption=on -o keyformat=passphrase \
    -o keylocation=file://$KEYFILE -o recordsize=128k -o compression=off \
    $TESTPOOL/$TESTFS

#
# 1. Create the objects that replay will modify.
#
typeset -i i
log_must mkdir $FS/d
for i in $(seq 1 16); do
	log_must dd if=/dev/urandom of=$FS/f.$i bs=128k count=8 status=none
	log_must touch $FS/d/old.$i $FS/d/ren.$i $FS/l.$i
done
sync_all_pools
log_must dd if=/dev/zero of=$FS/sync conv=fdatasync,fsync bs=1 count=1

#
# 2. Freeze the pool and log the records.
#
log_must zpool freeze $TESTPOOL
for i in $(seq 1 16); do
	log_must dd if=/dev/urandom of=$FS/f.$i bs=100000 count=2 seek=1 \
	    conv=notrunc oflag=sync status=none
	log_must touch $FS/d/new.$i
	log_must rm $FS/d/old.$i
	log_must mv $FS/d/ren.$i $FS/d/moved.$i
	log_must ln $FS/l.$i $FS/d/link.$i
	log_must truncate -s 300000 $FS/f.$i
	log_must chmod 640 $FS/f.$i
done

#
# 3. Copy the file system, export the pool and save the vdevs.
#
log_must mkdir -p $TESTDIR
log_must rsync -aHAX $FS/ $TESTDIR/copy
log_must zfs unmount $FS
log_must zpool export $TESTPOOL
save_vdevs

#
# 4. Replay with priming, which decrypts the log records to read them.
#
import_prime 1 -l
log_must replay_directory_diff $TESTDIR/copy $FS
log_must zpool export $TESTPOOL

#
# 5. Replay the same log without priming.
#
restore_vdevs
import_prime 0 -l
log_must replay_directory_diff $TESTDIR/copy $FS

# The writes partly overwrite two blocks in each of the 16 files.
verify_primed_reads 8

log_pass "ZIL replay with ARC priming is correct for an encrypted dataset"
