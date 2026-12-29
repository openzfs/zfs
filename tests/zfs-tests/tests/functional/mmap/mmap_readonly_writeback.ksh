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
# Data stored through a shared mapping while a filesystem is writable must
# not be lost when the filesystem becomes read-only, whatever makes it so.
#
# STRATEGY:
# For each way to make a mounted filesystem read-only:
# 1. Write files through MAP_SHARED mappings, munmap and close them.
# 2. Make the filesystem read-only.
# 3. Take a snapshot and verify that it has the data: it was written out
#    by the time the filesystem was read-only.
# 4. Export and import the pool, and verify the files.
# Then store to files that stay mapped while the readonly property is set,
# and verify that this data survives the export as well. On Linux, also set
# the property while the filesystem is being unmounted.
# All of these are checked before the test fails, so its log shows which ones
# lose data.
#
# On Linux periodic writeback is stopped, so that nothing else writes the
# pages out. There, also verify with more files that neither setting the
# property nor the unmount does a ZIL commit for each file, nor for each page
# while a program keeps storing to a file.
#

verify_runnable "global"

typeset -i NFILES=4
typeset -i FSIZE=1048576
typeset REF=$TEST_BASE_DIR/mmap_readonly.ref
typeset STREAM=$TEST_BASE_DIR/mmap_readonly.stream
typeset HELD=$TEST_BASE_DIR/mmap_readonly.held
typeset TOP=$TESTPOOL/rotest
typeset FS=$TOP/parent/fs
typeset ROPARENT=$TOP/roparent
typeset holder=
set -A failed

function cleanup
{
	[[ -n $holder ]] && kill $holder 2>/dev/null
	if is_linux; then
		log_must eval "echo $saved_wb >/proc/sys/vm/dirty_writeback_centisecs"
		log_must eval "echo $saved_exp >/proc/sys/vm/dirty_expire_centisecs"
	fi
	poolexists $TESTPOOL || log_must zpool import $TESTPOOL
	datasetexists $TOP && destroy_dataset $TOP -r
	rm -f $REF $STREAM $HELD
}

# Store the reference data to files in $1 through shared mappings. With a
# second argument, first create that file with the files mapped, and store
# only when it has been removed.
function map_write # dir [waitfile]
{
	python3 - $REF $1 $NFILES $2 <<'EOF'
import mmap, os, sys, time
data = open(sys.argv[1], "rb").read()
maps = []
for i in range(int(sys.argv[3])):
    fd = os.open("%s/f%d" % (sys.argv[2], i), os.O_RDWR | os.O_CREAT, 0o644)
    os.ftruncate(fd, len(data))
    maps.append(mmap.mmap(fd, len(data), mmap.MAP_SHARED,
        mmap.PROT_READ | mmap.PROT_WRITE))
    os.close(fd)
if len(sys.argv) > 4:
    open(sys.argv[4], "w").close()
    while os.path.exists(sys.argv[4]):
        time.sleep(0.1)
for m in maps:
    m[:] = data
    m.close()
EOF
}

# Store to every page of a file through a shared mapping, over and over, until
# killed. Create the second file when the first round is done.
function store_forever # file startedfile
{
	exec python3 - $1 $FSIZE $2 <<'EOF'
import mmap, os, sys
size = int(sys.argv[2])
fd = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT, 0o644)
os.ftruncate(fd, size)
m = mmap.mmap(fd, size, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
n = 0
while True:
    n += 1
    for off in range(0, size, mmap.PAGESIZE):
        m[off] = n % 256
    if n == 1:
        open(sys.argv[3], "w").close()
EOF
}

function wait_for_file # file
{
	typeset -i i
	for ((i = 0; i < 300; i++)); do
		[[ -e $1 ]] && return
		sleep 0.1
	done
	log_fail "$1 was not created"
}

function verify_files # label dir
{
	typeset -i i lost=0
	[[ -f $2/f0 ]] || log_fail "$1: $2 has no files"
	for ((i = 0; i < NFILES; i++)); do
		cmp -s $REF $2/f$i || ((lost += 1))
	done
	log_note "$1: $lost of $NFILES files lost data"
	((lost == 0)) || failed+=("$1")
}

function new_fs
{
	datasetexists $TOP && log_must destroy_dataset $TOP -r
	# A mountpoint of its own: one below $ROPARENT couldn't be created.
	log_must zfs create -p $FS
	log_must zfs set mountpoint=$TESTDIR/rotest $FS
	log_must zfs create -o readonly=on $ROPARENT
}

# Fail unless writes to the filesystem are refused.
function verify_readonly # fs
{
	log_mustnot touch $(get_prop mountpoint $1)/new
}

function reimport
{
	log_must zpool export $TESTPOOL
	log_must zpool import $TESTPOOL
}

# Run a command that writes out all NFILES files, and verify that it doesn't
# do a ZIL commit for each. A few commits may come from elsewhere.
function check_commits # label command
{
	typeset label=$1
	typeset -i before after
	shift

	is_linux && before=$(kstat zil.zil_commit_count)
	log_note "$label: $("$@" 2>&1)"
	if is_linux; then
		after=$(kstat zil.zil_commit_count)
		log_note "$label: $((after - before)) ZIL commits, $NFILES files"
		((after - before < NFILES / 2)) || failed+=("$label, ZIL commits")
	fi
}

# $1: label, $2: the filesystem's name afterwards, $3...: command
function check_route
{
	typeset label=$1 fs=$2
	shift 2

	log_must map_write $(get_prop mountpoint $FS)
	log_must eval "$@"
	verify_readonly $fs
	log_must zfs snapshot $fs@after
	verify_files "$label, snapshot" \
	    $(get_prop mountpoint $fs)/.zfs/snapshot/after
	reimport
	verify_files "$label, export" $(get_prop mountpoint $fs)
}

log_assert "mmap writes survive a filesystem becoming read-only"
log_onexit cleanup

if is_linux; then
	read -r saved_wb </proc/sys/vm/dirty_writeback_centisecs
	read -r saved_exp </proc/sys/vm/dirty_expire_centisecs
	log_must eval "echo 0 >/proc/sys/vm/dirty_writeback_centisecs"
	log_must eval "echo 360000 >/proc/sys/vm/dirty_expire_centisecs"
	# Name the dataset: with only a mountpoint, mount(8) passes on the
	# options in the mount table, and mount.zfs rejects SELinux's seclabel.
	typeset remount_ro="mount -o remount,ro $FS"
else
	typeset remount_ro="mount -u -o ro"
fi
log_must dd if=/dev/urandom of=$REF bs=$FSIZE count=1

new_fs
check_route "zfs set" $FS zfs set readonly=on $FS

new_fs
check_route "zfs set on the parent" $FS zfs set readonly=on $TOP/parent

new_fs
log_must zfs set readonly=off $FS
log_must zfs set readonly=on $TOP/parent
check_route "zfs inherit" $FS zfs inherit readonly $FS

new_fs
check_route "zfs rename -u" $ROPARENT/fs zfs rename -u $FS $ROPARENT/fs

new_fs
log_must zfs snapshot $TOP/parent@1
log_must zfs create $TOP/src
log_must eval "zfs send $TOP/parent@1 | zfs recv -F $TOP/src"
log_must zfs snapshot $TOP/src@2
log_must eval "zfs send -i @1 $TOP/src@2 >$STREAM"
check_route "zfs receive -o" $FS \
    "zfs recv -F -o readonly=on $TOP/parent <$STREAM"

new_fs
check_route "remount" $FS $remount_ro $(get_prop mountpoint $FS)

NFILES=40
new_fs
log_must map_write $(get_prop mountpoint $FS)
check_commits "zfs set, many files" zfs set readonly=on $FS
verify_readonly $FS
reimport
verify_files "zfs set, many files, export" $(get_prop mountpoint $FS)

#
# A program that goes on storing to its mapping must not hold up the property:
# pages that it dirties meanwhile are not followed, nor committed one by one.
#
new_fs
store_forever $(get_prop mountpoint $FS)/busy $HELD &
holder=$!
wait_for_file $HELD
log_must map_write $(get_prop mountpoint $FS)
check_commits "zfs set, busy writer" zfs set readonly=on $FS
verify_readonly $FS
log_must zfs snapshot $FS@after
verify_files "zfs set, busy writer, snapshot" \
    $(get_prop mountpoint $FS)/.zfs/snapshot/after
kill $holder
wait $holder
holder=
rm -f $HELD

#
# A mapping made while the filesystem was writable can still be stored to
# when the property has made it read-only.
#
new_fs
map_write $(get_prop mountpoint $FS) $HELD &
holder=$!
wait_for_file $HELD
# 'zfs set' may report that it can't update a mount with files open for
# writing, but the filesystem is read-only.
log_note "zfs set readonly=on: $(zfs set readonly=on $FS 2>&1)"
verify_readonly $FS
rm -f $HELD
wait $holder || log_fail "storing to the mapped files failed"
holder=
check_commits "store after readonly=on, unmount" zfs unmount $FS
log_mustnot ismounted $FS
reimport
verify_files "store after readonly=on, export" $(get_prop mountpoint $FS)

#
# The property can also change while an unmount is running. On Linux an unmount
# drops the dentries before it writes anything, so with many of them there is
# time for that. Try at different moments; not every round needs to hit.
#
if is_linux; then
	NFILES=4
	new_fs
	typeset mnt=$(get_prop mountpoint $FS)
	log_must mkfiles $mnt/x 20000
	log_must sync_pool $TESTPOOL
	for ((round = 0; round < 10; round++)); do
		# New data, to tell it from the previous round's.
		log_must dd if=/dev/urandom of=$REF bs=$FSIZE count=1
		log_must map_write $mnt
		log_must eval "ls -l $mnt >/dev/null"
		zfs unmount $FS &
		sleep 0.$(printf '%02d' $((round * 3 / 2)))
		log_must zfs set readonly=on $TOP/parent
		wait $! || log_fail "zfs unmount failed"
		log_must zfs set readonly=off $TOP/parent
		log_must zfs mount $FS
		verify_files "zfs set during unmount $round" $mnt
	done
fi

((${#failed[@]} == 0)) || log_fail "mmap writes were lost, or committed one" \
    "by one, in: $(printf '%s; ' "${failed[@]}")"
log_pass "mmap writes survive a filesystem becoming read-only"
