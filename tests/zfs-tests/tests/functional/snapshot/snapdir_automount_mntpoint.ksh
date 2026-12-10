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
. $STF_SUITE/tests/functional/snapshot/snapshot.cfg

#
# DESCRIPTION:
#	A snapshot in '.zfs/snapshot' is automounted at its entry after
#	the filesystem is remounted without the mntpoint= option or moved
#	(issue #20154), also when the automount is triggered from a chroot
#	or another mount namespace that sees the filesystem at another
#	path, or through a bind mount of its .zfs directory.
#
# STRATEGY:
#	1. Mount a filesystem on a private tmpfs outside the pool; verify a
#	   snapshot is automounted at its '.zfs/snapshot' entry.
#	2. Remount it with 'mount -o remount,rw' and verify a new snapshot
#	   is automounted at its entry.
#	3. Move it with 'mount --move' and verify the same.
#	4. Move it into a chroot, where it is '/fs', and access a new
#	   snapshot from inside the chroot first.  Verify it is automounted
#	   at its real entry, not at '/fs/.zfs/snapshot/<name>'.
#	5. Remount it and verify the same.
#	6. Make the mount shared.  In another mount namespace, a slave of
#	   it, bind it to a path where only that namespace has it, and read
#	   a new snapshot there.  Verify the snapshot is automounted at its
#	   entry in the initial namespace, not at that path, and seen from
#	   the other namespace through propagation.
#	7. Bind its .zfs directory elsewhere, a peer of the shared mount, and
#	   read a new snapshot through that bind.  Verify the snapshot is
#	   automounted at its entry, not at '<bind>/.zfs/snapshot/<name>',
#	   and seen through the bind by propagation.
#

verify_runnable "both"

log_assert "Verify .zfs/snapshot automount after remount and move, from" \
    "a chroot and another mount namespace, and through a bind of .zfs"

if ! is_linux ; then
	log_unsupported "This test checks the Linux snapshot automount"
fi

#
# The automount mounts the snapshot in the initial mount namespace, that
# of kthreadd, and at a path from the root of PID 1.  In a container,
# PID 1 is not the host's, and kthreadd is not visible.
#
typeset self_ns=$(readlink /proc/self/ns/mnt)
typeset kthreadd_ns=$(readlink /proc/2/ns/mnt)
if [[ "$(cat /proc/2/comm 2>/dev/null)" != "kthreadd" ]] ||
    [[ -z "$self_ns" || "$self_ns" != "$kthreadd_ns" ]] ||
    [[ ! /proc/self/root -ef /proc/1/root ]]; then
	log_unsupported "This test must run in the initial mount namespace" \
	    "and the root of PID 1"
fi

# mount.zfs adds mntpoint= to a remount if this is set.
unset ZFS_MOUNT_HELPER

typeset fs=$TESTPOOL/snapdir_automount
typeset base=""
typeset croot=""
typeset created_fs=false

function get_mount_paths # <dataset>
{
	awk -v ds="$1" '$1 == ds { print $2 }' /proc/mounts
}

function get_snapshot_mounts
{
	awk -v ds="$fs@" 'index($1, ds) == 1 { print $2 }' /proc/mounts
}

#
# Unmount the automounted snapshots of $fs; with "must", fail on error.
# Unmounting one may unmount its peers too, so read the table each time.
#
function unmount_snapshots # [must]
{
	typeset mp

	while mp=$(get_snapshot_mounts | head -n 1) && [[ -n "$mp" ]]; do
		if [[ "$1" == "must" ]]; then
			log_must umount "$mp"
		elif ! umount "$mp"; then
			log_note "Cannot unmount $mp"
			return 1
		fi
	done
}

# Remove only what this test created.
function cleanup
{
	if $created_fs; then
		unmount_snapshots
		[[ -n "$base" ]] && mountpoint -q "$base/z" &&
		    umount "$base/z"
		datasetexists $fs && destroy_dataset $fs -rf
	fi
	if [[ -n "$base" ]]; then
		mountpoint -q "$base" && log_must umount "$base"
		log_must rmdir "$base"
	fi
}
log_onexit cleanup

#
# Take a snapshot, check the file in it with the given command, which
# must print the file, and verify where the snapshot was mounted.
# Arguments: <snapshot> <mountpoint seen> <real mountpoint> <cat...>
#
function check_automount
{
	typeset snap=$1 seen=$2 real=$3
	typeset out
	shift 3

	log_must zfs snapshot "$fs@$snap"
	out=$("$@" "$seen/$SNAPROOT/$snap/file") ||
	    log_fail "$* $seen/$SNAPROOT/$snap/file failed"
	log_must test "$out" == "marker"
	log_must test "$(get_mount_paths "$fs@$snap")" == \
	    "$real/$SNAPROOT/$snap"
}

#
# The moves need a parent mount with private propagation.  Keep it out of
# the pool, so that copies of it in other mount namespaces cannot hold
# the pool busy.
#
log_must datasetnonexists $fs
base=$(mktemp -d "$TEST_BASE_DIR/snapdir_automount.XXXXXX") ||
    log_fail "cannot create a directory in $TEST_BASE_DIR"
base=$(readlink -f "$base")	# as /proc/mounts shows it
croot=$base/c
log_must mount -t tmpfs -o size=16m tmpfs "$base"
log_must mount --make-private "$base"
log_must mkdir "$base/a" "$base/b" "$base/ns" "$base/z" "$croot" \
    "$croot/fs"

# 1. Baseline.
created_fs=true		# checked above that it did not exist
log_must zfs create -o mountpoint="$base/a" $fs
echo marker > "$base/a/file" || log_fail "cannot write $base/a/file"
check_automount s1 "$base/a" "$base/a" cat

# 2. A remount does not pass mntpoint=.
log_must mount -o remount,rw $fs "$base/a"
check_automount s2 "$base/a" "$base/a" cat

# 3. Move.
unmount_snapshots must
log_must mount --move "$base/a" "$base/b"
check_automount s3 "$base/b" "$base/b" cat

# 4. Move into a chroot and access a snapshot from inside it first.
unmount_snapshots must
log_must mount --move "$base/b" "$croot/fs"
check_automount s4 /fs "$croot/fs" chroot_cat "$croot"

# 5. Remount, and access a snapshot from inside the chroot again.
log_must mount -o remount,rw $fs "$croot/fs"
check_automount s5 /fs "$croot/fs" chroot_cat "$croot"

# 6. Another mount namespace, where the filesystem is also at $base/ns.
log_must mount --make-shared "$croot/fs"
log_must zfs snapshot "$fs@s6"
log_must unshare -m --propagation slave sh -c \
    'mount --bind "$1" "$2" && cmp "$2/file" "$2/$3/file"' sh \
    "$croot/fs" "$base/ns" "$SNAPROOT/s6"
log_must test "$(get_mount_paths "$fs@s6")" == "$croot/fs/$SNAPROOT/s6"

#
# 7. A bind of .zfs, whose root is not the root of the filesystem.  The
# snapshot is mounted at its entry and reaches the bind, a peer of the
# shared mount, by propagation: so two mounts are expected.
#
log_must mount --make-shared "$croot/fs"
log_must mount --bind "$croot/fs/.zfs" "$base/z"
log_must zfs snapshot "$fs@s7"
log_must cmp "$croot/fs/file" "$base/z/snapshot/s7/file"
typeset s7_mounts=$(get_mount_paths "$fs@s7" | sort)
typeset s7_expected=$(printf "%s\n" "$croot/fs/$SNAPROOT/s7" \
    "$base/z/snapshot/s7" | sort)
[[ "$s7_mounts" == "$s7_expected" ]] ||
    log_fail "@s7 is mounted at: $s7_mounts"

log_pass "Verified .zfs/snapshot automount after remount and move, from" \
    "a chroot and another mount namespace, and through a bind of .zfs"
