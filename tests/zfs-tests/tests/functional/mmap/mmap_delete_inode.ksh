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
# zfs_delete_inode=1 frees an inode as soon as its last reference goes,
# but not one with data that was written through a shared mapping and
# hasn't been written back yet: that data must not be lost.
#
# STRATEGY:
# 1. Set zfs_delete_dentry=1, so closing a file drops the last reference
#    to its inode. Verify that the inodes of files that were written with
#    write(2), or read through a mapping, stay cached with
#    zfs_delete_inode=0 and are freed with zfs_delete_inode=1.
# 2. Stop periodic writeback, so that pages stay dirty.
# 3. For each way to drop the last reference to an inode (dentry reclaim,
#    zfs_delete_dentry=1, unmount, forced unmount, remount, export):
#    write files through MAP_SHARED mappings, and one with write(2) as a
#    control, unmap and close them, and drop the references. There is no
#    sync in between.
# 4. Each time, verify the content of the files after an export and import.
#

verify_runnable "global"

if ! is_linux; then
	log_unsupported "zfs_delete_inode is Linux-only"
fi

typeset -i NFILES=8
typeset -i FSIZE=262144
typeset -i NINODES=2000
typeset FS=$TESTPOOL/$TESTFS
typeset DIR=$TESTDIR/delete_inode
typeset -i base=0 left=0
typeset -i seed=0
typeset -i failures=0

function cleanup
{
	log_must eval "echo $saved_wb > /proc/sys/vm/dirty_writeback_centisecs"
	log_must eval "echo $saved_exp > /proc/sys/vm/dirty_expire_centisecs"
	restore_tunable DELETE_INODE
	restore_tunable DELETE_DENTRY
	poolexists $TESTPOOL || log_must zpool import $TESTPOOL
	ismounted $FS || log_must zfs mount $FS
	log_must rm -rf $DIR
}

# Count the inodes of ZFS filesystems: each one is embedded in a znode. The
# kernel's own count, in /proc/sys/fs/inode-nr, has every filesystem's, so
# unrelated activity on the system changes it.
function count_znodes
{
	awk '$1 == "zfs_znode_cache" { print $11 }' /proc/spl/kmem/slab
}

# Wait until at most, or at least, so many more znodes than $base exist, and
# set $left to how many. They are freed after an RCU grace period, so the
# count lags behind.
function wait_znodes # -le|-ge count
{
	typeset -i tries=0

	until left=$(( $(count_znodes) - base )); [ $left $1 $2 ]; do
		(( ++tries <= 100 )) || return 1
		sleep 0.1
	done
}

# Create $NINODES files with write(2) and close them, or open, read through
# a mapping and close each of them.
function use_files # write|mmapread
{
	python3 - $1 $DIR $NINODES <<'EOF'
import mmap, os, sys
mode, d, n = sys.argv[1], sys.argv[2], int(sys.argv[3])
for i in range(n):
    p = "%s/i%d" % (d, i)
    if mode == "write":
        fd = os.open(p, os.O_WRONLY | os.O_CREAT, 0o644)
        os.write(fd, b"x" * 4096)
    else:
        fd = os.open(p, os.O_RDONLY)
        m = mmap.mmap(fd, 4096, mmap.MAP_SHARED, mmap.PROT_READ)
        assert m[:] == b"x" * 4096
        m.close()
    os.close(fd)
EOF
}

function verify_inodes # tunable-value
{
	typeset mode

	log_must set_tunable32 DELETE_INODE $1
	for mode in write mmapread; do
		log_must use_files $mode
		if (( $1 == 0 )); then
			wait_znodes -ge $((NINODES / 2)) || log_fail "$mode:" \
			    "$left inodes cached with zfs_delete_inode=0"
		else
			wait_znodes -le $((NINODES / 4)) || log_fail "$mode:" \
			    "$left inodes not freed with zfs_delete_inode=1"
		fi
		log_note "zfs_delete_inode=$1, $mode: $left of $NINODES" \
		    "inodes still cached"
		# Free them all before the next round. The mapped reads updated
		# atime, and the kernel doesn't reclaim a dirty inode.
		log_must sync -f $DIR
		log_must eval "echo 3 > /proc/sys/vm/drop_caches"
		wait_znodes -le $((NINODES / 4)) || log_fail "$mode:" \
		    "$left inodes left after drop_caches"
	done
	log_must rm -rf $DIR
	log_must mkdir $DIR
}

# Write different data each time, so that old data is never taken for new
function content # write|verify
{
	python3 - $1 $DIR $NFILES $FSIZE $seed <<'EOF'
import mmap, os, sys
mode, d = sys.argv[1], sys.argv[2]
n, sz, seed = [int(x) for x in sys.argv[3:6]]
def data(i):
    return bytes((seed * 31 + i * 7 + j) % 251 + 1 for j in range(251)) * \
        (sz // 251 + 1)
names = ["mmap.%d" % i for i in range(n)] + ["write.0"]
lost = 0
for i, name in enumerate(names):
    p, want = "%s/%s" % (d, name), data(i)[:sz]
    if mode == "verify":
        with open(p, "rb") as f:
            got = f.read()
        if got != want:
            bad = sum(a != b for a, b in zip(got, want))
            print("%s: size %d, %d of %d bytes differ" %
                (p, len(got), bad, sz))
            lost += 1
        continue
    fd = os.open(p, os.O_RDWR | os.O_CREAT, 0o644)
    if name == "write.0":
        assert os.write(fd, want) == sz
    else:
        os.ftruncate(fd, sz)
        m = mmap.mmap(fd, sz, mmap.MAP_SHARED,
            mmap.PROT_READ | mmap.PROT_WRITE)
        m[:] = want
        m.close()
    os.close(fd)
if lost:
    print("%d of %d files lost data" % (lost, len(names)))
sys.exit(lost != 0)
EOF
}

# Write files, run the given commands to drop the inodes, then check the
# files as they are on disk. Carry on after a loss, to report them all.
function verify_action # label command...
{
	typeset label=$1 cmd
	shift

	(( seed += 1 ))
	log_must content write
	for cmd in "$@"; do
		log_must eval "$cmd"
	done
	log_must zpool export $TESTPOOL
	log_must zpool import $TESTPOOL
	if content verify; then
		log_note "$label: all files intact"
	else
		log_note "$label: DATA LOST"
		(( failures += 1 ))
	fi
}

log_assert "zfs_delete_inode=1 frees inodes early, but not their unwritten data"

read -r saved_wb < /proc/sys/vm/dirty_writeback_centisecs
read -r saved_exp < /proc/sys/vm/dirty_expire_centisecs
log_must save_tunable DELETE_INODE
log_must save_tunable DELETE_DENTRY
log_onexit cleanup

log_must mkdir $DIR

# Start with as few cached znodes as possible: if earlier ones were freed
# during the test, that would hide some of ours.
log_must set_tunable32 DELETE_DENTRY 1
log_must sync -f $DIR
log_must eval "echo 3 > /proc/sys/vm/drop_caches"
sleep 1
base=$(count_znodes)
(( base > 0 )) || log_fail "can't count znodes"
verify_inodes 0
verify_inodes 1
log_must set_tunable32 DELETE_DENTRY 0

log_must eval "echo 0 > /proc/sys/vm/dirty_writeback_centisecs"
log_must eval "echo 360000 > /proc/sys/vm/dirty_expire_centisecs"

typeset drop="echo 2 > /proc/sys/vm/drop_caches"
verify_action "dentry reclaim" "$drop" "sync_pool $TESTPOOL"
verify_action "dentry reclaim, sync, reclaim" "$drop" sync "$drop"
verify_action "zfs unmount" "zfs unmount $FS" "zfs mount $FS"
verify_action "umount -f" "umount -f $TESTDIR" "zfs mount $FS"
# Without the dataset, mount(8) adds the options that the kernel shows for the
# mounted filesystem, such as SELinux's seclabel, which mount.zfs rejects.
verify_action "remount" "mount -o remount $FS $TESTDIR"
verify_action "export"

log_must set_tunable32 DELETE_DENTRY 1
verify_action "zfs_delete_dentry=1" "sync_pool $TESTPOOL"

(( failures == 0 )) || log_fail "data written through a mapping was lost" \
    "in $failures cases"

log_pass "zfs_delete_inode=1 frees inodes early, but not their unwritten data"
