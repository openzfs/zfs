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
# 'zfs receive -d' and 'zfs receive -e' of an incremental replication
# stream fail with an error when the snapshot name they build from the
# destination and the stream is longer than 255 characters, even though
# each name on its own is valid.
#
# STRATEGY:
# 1. Create a dataset with a long name and two recursive snapshots
# 2. For -d and -e, receive the full and the incremental replication
#    stream below a destination that leaves just enough room
# 3. Verify the incremental stream is rejected below destinations that
#    make the snapshot name 256 characters long, and so long that even
#    the file system name does not fit
#

verify_runnable "both"

function cleanup
{
	destroy_pool "$poolname"
	log_must rm -f "$vdevfile" "$fullstream" "$incstream"
}

# a file system below the pool whose name is $1 characters long
function padded
{
	typeset name="$poolname/"

	while (( ${#name} < $1 )); do
		name+=d
	done
	echo "$name"
}

log_assert "'zfs receive -d/-e' reject a destination name that is too long"
log_onexit cleanup

poolname="$TESTPOOL-zfsrecv"
vdevfile="$TEST_BASE_DIR/vdevfile.$$"
fullstream="$TEST_BASE_DIR/fullstream.$$"
incstream="$TEST_BASE_DIR/incstream.$$"
longname=$(printf 'a%.0s' {1..200})
srcfs="$poolname/s/$longname"

#
# 1. Create a dataset with a long name and two recursive snapshots
#
log_must truncate -s $MINVDEVSIZE "$vdevfile"
log_must zpool create -O mountpoint=none "$poolname" "$vdevfile"
log_must zfs create -p "$srcfs"
log_must zfs snapshot -r "$srcfs@1"
log_must zfs snapshot -r "$srcfs@2"
log_must eval "zfs send -R $srcfs@1 > $fullstream"
log_must eval "zfs send -R -i @1 $srcfs@2 > $incstream"

for opt in -d -e; do
	# -d keeps all but the pool name of the sent dataset, -e the last part
	if [[ $opt == -d ]]; then
		kept="/s/$longname"
	else
		kept="/$longname"
	fi

	#
	# 2. An incremental receive needs room for "/%recv" after the file
	# system name (zfs_receive_005_neg), so the longest that works is 249
	#
	dst=$(padded $((249 - ${#kept})))
	log_must zfs create "$dst"
	log_must eval "zfs receive $opt $dst < $fullstream"
	log_must eval "zfs receive $opt $dst < $incstream"
	log_must snapexists "$dst$kept@2"

	#
	# 3. "$dst$kept@2" of 256 and 270 characters
	#
	for len in 256 270; do
		dst=$(padded $((len - ${#kept} - 2)))
		log_must zfs create "$dst"
		log_mustnot_expect "too long" \
		    eval "zfs receive $opt $dst < $incstream"
		log_must test "$(zfs list -H -r -o name $dst)" = "$dst"
	done
done

log_pass "'zfs receive -d/-e' reject a destination name that is too long"
