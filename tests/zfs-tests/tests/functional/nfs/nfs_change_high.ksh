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

. $STF_SUITE/tests/functional/nfs/nfs.kshlib

#
# DESCRIPTION:
#	Objects with very high NFS change attributes can be changed, and get
#	new attributes.  A stored attribute is whatever the pool or the send
#	stream has, so any 64-bit number is possible.
#
# STRATEGY:
#	1. Receive a stream in which the attributes of all files are at or
#	   near the highest number.
#	2. Load them all, unmount, and create file systems of old versions.
#	   Making the root directory of one changes a znode that isn't loaded
#	   from disk, whose memory may have been used for one of the files.
#	3. Change files twice.  Each change gives a new value, also in a file
#	   system whose files have ordinary values.  Values that are stored
#	   stay the same when the pool is imported again.
#
# A failure of 2 or 3 can be a hang, with a thread in an endless loop.  Where
# the attribute can't be read, or the NFS server makes it from the ctime, only
# that is tested.
#

verify_runnable "global"

DIR=$TEST_BASE_DIR/dir.nfs_change_high.$$
POOL=$TESTPOOL.nfshigh
SRC=$POOL/src
DST=$POOL/dst
PY=$STF_SUITE/tests/functional/nfs
# The highest, the one before it, and those around the limit of the counter
HIGH="18446744073709551615 18446744073709551614 18374686479671623680
    18374686479671623679"
FILES=400
CHECKED=16
typeset -A seen last
readable=

function cleanup
{
	poolexists $POOL && nfs_unmount $DST $SRC $POOL
	poolexists $POOL && destroy_pool $POOL
	nfs_mountd_stop
	rm -rf $DIR
}

function change # fs number-of-files
{
	typeset i
	for ((i = 1; i <= $2; i++)); do
		log_must eval "echo x >> /$1/f$i"
	done
}

# With "new", a file must not have a value that it had before; with "same", it
# must have the last one.
function look # fs number-of-files new|same|any description
{
	typeset fs=$1 want=$3 what=$4 key value i
	[[ -n $readable ]] || return 0
	for ((i = 1; i <= $2; i++)); do
		key=$fs/f$i
		value=$(python3 $PY/nfs_change.py get /$key) ||
		    log_fail "can't read the attribute of $key"
		log_note "$what: $key $value"
		if [[ $want == new && " ${seen[$key]} " == *" $value "* ]]; then
			log_fail "$what: $key has $value again"
		fi
		if [[ $want == same && $value != ${last[$key]} ]]; then
			log_fail "$what: $key has $value, not ${last[$key]}"
		fi
		seen[$key]="${seen[$key]} $value"
		last[$key]=$value
	done
}

log_assert "Objects with very high NFS change attributes can be changed"
log_onexit cleanup

log_must mkdir -p $DIR
log_must truncate -s $MINVDEVSIZE $DIR/vdev
# SELinux labels would be in the stream too.
is_linux && opts="-O sharenfs=rw,no_root_squash,crossmnt -O xattr=off"
log_must zpool create -f -O mountpoint=/$POOL -O atime=off $opts $POOL \
    $DIR/vdev
log_must zfs create $SRC

# 1. receive
# The first change adds the attribute.  On FreeBSD, making the file isn't one.
for i in 1 2; do
	log_must eval "touch /$SRC/f{1..$FILES}"
done
log_must zfs snapshot $SRC@1
log_must eval "zfs send $SRC@1 > $DIR/stream"
log_must eval "python3 $PY/stream_seq.py ${HIGH//$'\n'/ } < $DIR/stream \
    > $DIR/high 2> $DIR/count"
log_must test $(<$DIR/count) -ge $FILES
log_must eval "zfs receive $DST < $DIR/high"

# 2. old versions
for i in 1 2 3 4; do
	log_must eval "ls -l /$DST > /dev/null"
	log_must nfs_unmount $DST
	for version in 1 2 3 4; do
		log_must zfs create -o version=$version $POOL/v$version.$i
		log_must touch /$POOL/v$version.$i/file
	done
	log_must zfs mount $DST
done

# 3. changes
if is_freebsd || [[ -e $NFSD_THREADS && $(<$NFSD_THREADS) -gt 0 ]]; then
	nfs_mountd_start
	value=$(python3 $PY/nfs_change.py get /$DST/f1)
	case $? in
	0)
		# Before 6.3, servers without backports use the ctime.
		if [[ " "$HIGH" " == *[[:space:]]$value[[:space:]]* ]]; then
			readable=1
		elif is_freebsd ||
		    [[ $(linux_version) -ge $(linux_version "6.3") ]]; then
			log_fail "f1 has $value, not one of $HIGH"
		fi
		;;
	4) ;;
	*) log_fail "can't read the attribute of $DST/f1" ;;
	esac
fi
[[ -n $readable ]] || log_note "The attribute isn't available, not checked"

look $DST $CHECKED any "received"
if [[ -n $readable ]]; then
	for value in $HIGH; do
		[[ " ${last[@]} " == *" $value "* ]] ||
		    log_fail "no file has $value"
	done
fi
look $SRC 4 any "ordinary"
for i in 1 2; do
	change $DST $CHECKED
	look $DST $CHECKED new "change $i"
	change $SRC 4
	look $SRC 4 new "ordinary, change $i"
done
log_must nfs_unmount $DST $SRC $POOL
log_must zpool export $POOL
log_must zpool import -d $DIR $POOL
look $DST $CHECKED same "imported again"
look $SRC 4 same "ordinary, imported again"
change $DST $CHECKED
look $DST $CHECKED new "change after the import"
change $SRC 4
look $SRC 4 new "ordinary, change after the import"

log_pass "Objects with very high NFS change attributes can be changed"
