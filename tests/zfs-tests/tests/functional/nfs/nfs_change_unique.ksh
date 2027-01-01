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
#	The change attribute that NFS clients get for a file, a directory or
#	a symlink is never the same for two of its states.  A client that has
#	cached one state would take it for the other.
#
# STRATEGY:
#	1. Changing an object gives a higher value.  Unmounting, which drops
#	   it from the cache, doesn't change the value of a file.
#	2. After a rollback, the next change gives a new value.
#	3. A replica that was changed is overwritten by a forced receive of
#	   as many changes on the source.  The values are new.
#	4. As many changes to a clone and to its origin give other values.
#	5. Changes are lost in a crash: a copy of the vdev from before them
#	   is imported.  The next change gives a new value.  Do this after
#	   txgs that changed nothing, whose uberblocks aren't on disk, and
#	   twice in a row.
#

verify_runnable "global"

DIR=$TEST_BASE_DIR/dir.nfs_change_unique.$$
COPY=$TEST_BASE_DIR/vdev.nfs_change_unique.$$
POOL=$TESTPOOL.nfsunique
SRC=$POOL/src
DST=$POOL/dst
CLONE=$POOL/clone
CHANGE="python3 $STF_SUITE/tests/functional/nfs/nfs_change.py"
typeset -A seen last
typeset -i n=0

function cleanup
{
	poolexists $POOL && nfs_unmount $SRC $DST $CLONE $POOL
	poolexists $POOL && destroy_pool $POOL
	nfs_mountd_stop
	rm -rf $DIR $COPY
}

# Change each object in file system $1 once.
function change # fs
{
	((n = n + 1))
	log_must eval "echo $n | dd of=/$1/file conv=notrunc 2> /dev/null"
	log_must touch /$1/dir/$n
	log_must chown -h $((1000 + n)) /$1/link
}

#
# Read the change attributes in file system $1.  With "new", none may have been
# seen for the object before; with "higher", they also have to be higher than
# the last ones; with "same", that of the file has to be the last one, and
# the others must not go back.
#
function look # fs new|higher|same|any description
{
	typeset fs=$1 want=$2 what=$3 obj value old op
	for obj in file dir link; do
		value=$($CHANGE get /$fs/$obj) ||
		    log_fail "can't read the attribute of $fs/$obj"
		log_note "$what: $fs/$obj $value"
		if [[ $want == new || $want == higher ]]; then
			for old in ${seen[$obj]}; do
				[[ $value != $old ]] ||
				    log_fail "$what: $obj has $value again"
			done
		fi
		case $want in
		higher) op=">" ;;
		same) op=">=" ;;
		*) op= ;;
		esac
		[[ -z $op ]] || python3 -c \
		    "import sys; sys.exit(not $value $op ${last[$obj]})" ||
		    log_fail "$what: $obj went from ${last[$obj]} to $value"
		[[ $want != same || $obj != file || $value == ${last[$obj]} ]] ||
		    log_fail "$what: $obj has $value, not ${last[$obj]}"
		seen[$obj]="${seen[$obj]} $value"
		last[$obj]=$value
	done
}

function import_pool
{
	log_must zpool import -d $DIR $POOL
}

log_assert "The NFS change attribute is never the same for two states"
log_onexit cleanup

log_must mkdir -p $DIR
log_must truncate -s $MINVDEVSIZE $DIR/vdev
is_linux && share="-O sharenfs=rw,no_root_squash,crossmnt"
log_must zpool create -f -O mountpoint=/$POOL -O atime=off $share $POOL \
    $DIR/vdev
nfs_mountd_start
log_must zfs create $SRC
log_must touch /$SRC/file
log_must mkdir /$SRC/dir
log_must ln -s nowhere /$SRC/link
$CHANGE get /$SRC/file > /dev/null
(($? == 4)) && log_unsupported "The change attribute isn't available"

# 1. changes and a reload
change $SRC
look $SRC any "first change"
change $SRC
look $SRC higher "second change"
log_must nfs_unmount $SRC
log_must zfs mount $SRC
look $SRC same "mounted again"

# 2. rollback
log_must zfs snapshot $SRC@1
change $SRC
look $SRC higher "change"
log_must zfs rollback $SRC@1
change $SRC
look $SRC new "change after a rollback"

# 3. a changed replica
log_must zfs rollback $SRC@1
log_must eval "zfs send $SRC@1 | zfs receive $DST"
change $DST
look $DST new "change of the replica"
change $SRC
log_must zfs snapshot $SRC@2
log_must eval "zfs send -i @1 $SRC@2 | zfs receive -F $DST"
look $DST new "forced receive"

# 4. a clone
log_must zfs clone $SRC@2 $CLONE
change $SRC
look $SRC new "change of the origin"
change $CLONE
look $CLONE new "change of the clone"

# 5. crashes
log_must nfs_unmount $SRC $DST $CLONE $POOL
log_must zpool export $POOL
import_pool
sync_pool $POOL
log_must cp $DIR/vdev $COPY
for i in 1 2 3; do
	# These txgs change nothing.
	for j in {1..10}; do
		sync_pool $POOL
	done
	change $SRC
	look $SRC new "change before crash $i"
	log_must nfs_unmount $SRC $DST $CLONE $POOL
	log_must zpool export $POOL
	log_must cp $COPY $DIR/vdev
	import_pool
done
rm -f $COPY
change $SRC
look $SRC new "change after the crashes"

log_pass "The NFS change attribute is never the same for two states"
