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
# Copyright (c) 2026 by Showta Ishizaki
#
. $STF_SUITE/tests/functional/acl/aclscope/aclscope.kshlib

#
# DESCRIPTION:
#	A send stream of a file system with aclscope=directory says so, and is
#	refused by a pool where the property cannot be set to directory.
#
# STRATEGY:
#	1. Send a file system with aclscope=directory, one that inherits it,
#	   and one with aclscope=file, with and without properties.
#	2. Verify that only the first two are refused by a pool without the
#	   aclscope feature, and leave nothing behind.
#	3. Verify that a pool with the feature receives them with the value,
#	   with and without properties, and that -o and -x go before it.
#	4. Verify that the value is set by an incremental stream too, and that
#	   what a partial receive has saved is sent with it, that the value
#	   does not go away during an incremental receive, and that a stream
#	   resumed after the value was set gives it.
#	5. Set aclscope back to file, and verify that the new stream is
#	   received without the feature.
#

verify_runnable "global"

typeset src=aclscope_src
typeset old=aclscope_old
typeset new=aclscope_new
typeset base=$TEST_BASE_DIR/aclscope_send

function cleanup
{
	typeset p

	for p in $src $old $new; do
		poolexists $p && destroy_pool $p
	done
	rm -f $base.*
}

log_assert "a pool without the aclscope feature refuses aclscope=directory"
log_onexit cleanup

log_must mkfile $MINVDEVSIZE $base.src $base.old $base.new
log_must zpool create $src $base.src
log_must zpool create -o feature@aclscope=disabled $old $base.old
log_must zpool create $new $base.new

log_must zfs create -o aclscope=directory $src/dir
log_must zfs create $src/dir/child
log_must zfs create $src/file
log_must zfs snapshot -r $src@s

log_must eval "zfs send $src/file@s > $base.old.stream"
for fs in dir dir/child file; do
	name=${fs#*/}
	for opt in "" "-p"; do
		log_must eval "zfs send $opt $src/$fs@s > $base.stream"
		if [[ $name == file ]]; then
			log_must eval "zfs receive -u $old/$name < $base.stream"
			log_must destroy_dataset $old/$name -r
		else
			log_mustnot eval \
			    "zfs receive -u $old/$name < $base.stream"
			log_mustnot datasetexists $old/$name
		fi
	done
done

for fs in dir dir/child; do
	for opt in "" "-p" "-w"; do
		log_must eval "zfs send $opt $src/$fs@s |
		    zfs receive -u $new/recv"
		log_must test "$(get_prop aclscope $new/recv)" = "directory"
		log_must destroy_dataset $new/recv -r
	done
done
log_must eval "zfs send $src/dir@s | zfs receive -u -o aclscope=file $new/o"
log_must test "$(get_prop aclscope $new/o)" = "file"
log_must eval "zfs send -p $src/dir@s | zfs receive -u -x aclscope $new/x"
log_must test "$(get_prop aclscope $new/x)" = "file"
log_must eval "zfs send $src/dir@s | zfs receive -u -x aclscope $new/x2"
log_must test "$(get_prop aclscope $new/x2)" = "file"
log_must eval "zfs send -R $src/dir@s | zfs receive -u $new/all"
log_must test "$(get_prop aclscope $new/all/child)" = "directory"

# The value may be set between two snapshots.
log_must eval "zfs send $src/file@s | zfs receive $new/inc"
log_must test "$(get_prop aclscope $new/inc)" = "file"
log_must zfs set aclscope=directory $src/file
log_must dd if=/dev/urandom of=/$src/file/data bs=1048576 count=8
log_must zfs snapshot $src/file@t
log_must eval "zfs send -i @s $src/file@t > $base.stream"
log_must eval "head -c 4000000 $base.stream > $base.part"
log_mustnot eval "zfs receive -s -F $new/inc < $base.part"
log_must eval "zfs send --saved $new/inc > $base.saved"
log_must eval "zfs receive -u $old/inc < $base.old.stream"
log_mustnot eval "zfs receive -F $old/inc < $base.saved"
log_must zfs receive -A $new/inc
log_must eval "zfs receive -F $new/inc < $base.stream"
log_must test "$(get_prop aclscope $new/inc)" = "directory"
log_must test "$(get_prop mounted $new/inc)" = "yes"
log_must eval "zfs receive -u $new/incx < $base.old.stream"
log_must eval "zfs receive -u -F -x aclscope $new/incx < $base.stream"
log_must test "$(get_prop aclscope $new/incx)" = "file"

# The received value can be left and taken up again.
log_must zfs inherit aclscope $new/inc
log_must test "$(get_prop aclscope $new/inc)" = "file"
log_must zfs inherit -S aclscope $new/inc
log_must test "$(get_prop aclscope $new/inc)" = "directory"

# A partial receive of a new file system.
log_must eval "zfs send $src/file@t > $base.stream"
log_must eval "head -c 4000000 $base.stream > $base.part"
log_mustnot eval "zfs receive -s $new/part < $base.part"
log_must test "$(get_prop aclscope $new/part)" = "directory"
log_must eval "zfs send --saved $new/part > $base.saved"
log_mustnot eval "zfs receive $old/part < $base.saved"
token=$(get_prop receive_resume_token $new/part)
log_must eval "zfs send -t $token | zfs receive -s $new/part"
log_must test "$(get_prop aclscope $new/part)" = "directory"

# A received value is not cleared while the next stream comes in.  The child
# inherits the value, so -p does not send it.
log_must eval "zfs send -p $src/dir/child@s | zfs receive -u $new/kept"
log_must zfs snapshot $src/dir/child@t
log_must eval "zfs send -p -i @s $src/dir/child@t | zfs receive $new/kept"
log_must test "$(get_prop aclscope $new/kept)" = "directory"
log_mustnot eval "zpool history -i $new | grep 'inherit.*/kept .*aclscope'"

# The value may be set after a part was received.
log_must zfs inherit aclscope $src/file
log_must eval "zfs send $src/file@t > $base.stream"
log_must eval "head -c 4000000 $base.stream > $base.part"
log_mustnot eval "zfs receive -s $new/later < $base.part"
log_must test "$(get_prop aclscope $new/later)" = "file"
log_must zfs set aclscope=directory $src/file
token=$(get_prop receive_resume_token $new/later)
log_must eval "zfs send -t $token | zfs receive -s $new/later"
log_must test "$(get_prop aclscope $new/later)" = "directory"

log_must zfs set aclscope=file $src/dir
log_must eval "zfs send $src/dir/child@s | zfs receive -u $old/child"

log_pass "a pool without the aclscope feature refuses aclscope=directory"
