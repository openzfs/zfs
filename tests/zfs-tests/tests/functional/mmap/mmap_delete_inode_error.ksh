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
. $STF_SUITE/include/kstat.shlib

#
# DESCRIPTION:
# With zfs_delete_inode=1, data written through a shared mapping must not
# be lost when its writeback fails while the inode loses its last
# reference. The page is under writeback at that time, not dirty; the
# failure makes it dirty again, and it must still be there to be retried.
#
# STRATEGY:
# 1. Create a pool on a file vdev, with many files of a single page, so
#    that an inode under writeback has no other dirty page.
# 2. For each way to make writeback fail (refquota reached: EDQUOT, pool
#    full: ENOSPC, pool suspended with failmode=continue: EIO):
#    a. Write new data to all files through MAP_SHARED mappings, unmap and
#       close them.
#    b. Have the kernel write back dirty pages every 10ms, wait until that
#       fails, and reclaim the dentries over and over.
#    c. Remove the cause, sync, export and import the pool, and verify the
#       content of all files.
#

verify_runnable "global"

if ! is_linux; then
	log_unsupported "zfs_delete_inode is Linux-only"
fi

typeset -i NFILES=400
typeset -i RECLAIMS=150
typeset POOL=$TESTPOOL1
typeset FS=$POOL/fs
typeset VDEV=$TEST_BASE_DIR/mmap_delete_inode_error.vdev
typeset DIR=$TESTDIR1/fs
typeset -i failures=0
typeset -i sync_pid=0

function set_writeback # interval expiry, in centiseconds
{
	log_must eval "echo $1 > /proc/sys/vm/dirty_writeback_centisecs"
	log_must eval "echo $2 > /proc/sys/vm/dirty_expire_centisecs"
}

function resume_pool
{
	log_must zinject -c all
	log_must zpool clear $POOL
	(( sync_pid == 0 )) || wait $sync_pid
	sync_pid=0
}

function cleanup
{
	set_writeback $saved_wb $saved_exp
	restore_tunable DELETE_INODE
	if poolexists $POOL; then
		resume_pool
		destroy_pool $POOL
	fi
	log_must rm -f $VDEV
}

# Write a letter to, or check it in, every byte of every file
function content # write|verify letter
{
	python3 - $1 $DIR $NFILES $2 <<'EOF'
import mmap, os, sys
mode, d, n = sys.argv[1], sys.argv[2], int(sys.argv[3])
want = sys.argv[4].encode() * 4096
lost = 0
for i in range(n):
    p = "%s/f%d" % (d, i)
    if mode == "verify":
        with open(p, "rb") as f:
            lost += f.read() != want
        continue
    fd = os.open(p, os.O_RDWR | os.O_CREAT, 0o644)
    if os.fstat(fd).st_size == 0:
        os.ftruncate(fd, len(want))
    m = mmap.mmap(fd, len(want), mmap.MAP_SHARED,
        mmap.PROT_READ | mmap.PROT_WRITE)
    m[:] = want
    m.close()
    os.close(fd)
if lost:
    print("%d of %d files lost data" % (lost, n))
sys.exit(lost != 0)
EOF
}

function reclaim_during_writeback # kstat that counts the failures
{
	typeset -i before=$(kstat dmu_tx.$1) i tries=0

	set_writeback 1 1
	# Without the fix, the first reclaim can free most of the inodes and
	# leave little to write back, so wait for a failure before it.
	until (( $(kstat dmu_tx.$1) > before )); do
		(( ++tries <= 300 )) || log_fail "no writeback failed"
		sleep 0.1
	done
	for (( i = 0; i < RECLAIMS; i++ )); do
		echo 2 > /proc/sys/vm/drop_caches || \
		    log_fail "drop_caches failed"
		# Look the files up again, for the next reclaim
		ls -l $DIR >/dev/null
	done
	set_writeback 0 360000

	typeset -i failed=$(( $(kstat dmu_tx.$1) - before ))
	log_note "$failed writebacks failed before and during $RECLAIMS reclaims"
}

# Carry on after a loss, to report all of them
function verify_files # label letter
{
	log_must sync
	sync_pool $POOL
	log_must zpool export $POOL
	log_must zpool import -d $TEST_BASE_DIR $POOL
	if content verify $2; then
		log_note "$1: all files intact"
	else
		log_note "$1: DATA LOST"
		(( failures += 1 ))
	fi
}

log_assert "zfs_delete_inode=1 keeps mapped data whose writeback failed"

read -r saved_wb < /proc/sys/vm/dirty_writeback_centisecs
read -r saved_exp < /proc/sys/vm/dirty_expire_centisecs
log_must save_tunable DELETE_INODE
log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $VDEV
log_must zpool create -o failmode=continue -O mountpoint=$TESTDIR1 \
    -O compression=off -O recordsize=4k -O atime=off $POOL $VDEV
log_must zfs create $FS
set_writeback 0 360000
log_must content write A
log_must sync
sync_pool $POOL
log_must set_tunable32 DELETE_INODE 1

log_must zfs set refquota="$(get_prop referenced $FS)" $FS
log_must content write B
reclaim_during_writeback dmu_tx_quota
log_must zfs set refquota=none $FS
verify_files "EDQUOT" B

# Fill the pool, then once more with smaller writes after the frees of
# the first pass have been returned.
log_mustnot dd if=/dev/urandom of=$TESTDIR1/fill bs=1M
sync_pool $POOL
log_mustnot dd if=/dev/urandom of=$TESTDIR1/fill2 bs=4k
sync_pool $POOL
log_must content write C
reclaim_during_writeback dmu_tx_quota
log_must rm -f $TESTDIR1/fill $TESTDIR1/fill2
# The fill may be freed in the background, after rm returns
typeset -i tries=0
sync_pool $POOL
while (( $(get_prop available $FS) < 2 * $(get_prop referenced $FS) )); do
	(( ++tries <= 60 )) || log_fail "no room after removing the fill"
	sleep 1
	sync_pool $POOL
done
verify_files "ENOSPC" C

# Write the pages before the pool suspends, but let the kernel write them
# back only after that.
log_must content write D
log_must zinject -d $VDEV -e io -T write $POOL
log_must zinject -d $VDEV -e nxio -T probe $POOL
zpool sync -f $POOL &
sync_pid=$!
tries=0
until [[ $(kstat_pool $POOL state) == "SUSPENDED" ]]; do
	(( ++tries <= 60 )) || log_fail "pool didn't suspend"
	sleep 1
done
reclaim_during_writeback dmu_tx_suspended
resume_pool
verify_files "EIO" D

(( failures == 0 )) || log_fail "data written through a mapping was lost" \
    "in $failures cases"

log_pass "zfs_delete_inode=1 keeps mapped data whose writeback failed"
