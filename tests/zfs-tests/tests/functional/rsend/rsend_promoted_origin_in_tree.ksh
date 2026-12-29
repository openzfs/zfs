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

. $STF_SUITE/tests/functional/rsend/rsend.kshlib

#
# DESCRIPTION:
#	When the send root is a clone of its descendant, 'zfs send -R'
#	sends that descendant (the seed) first, as a clone of the seed's
#	own origin.  If that origin is another file system in the same
#	stream, the receiver cannot have it yet, so 'zfs send -R' must
#	refuse the tree instead of writing a stream that no receive can
#	take.
#
# STRATEGY:
#	1. Clone $src from $ext@base, then promote $src/clone from $src@a:
#	   $src becomes a clone of $src/clone@a, and $src/clone a clone of
#	   $ext@base.  Rename $ext to $src/ext, inside the tree.
#	2. 'zfs send -R $src@final' and 'zfs send -R -nv' must exit 1 with
#	   an error naming the seed and its origin, write nothing, and
#	   leave no holds behind.
#

verify_runnable "both"

top=$POOL3/pot
src=$top/src
stream=$BACKDIR/pot.zsend
errfile=$BACKDIR/pot.err

function cleanup
{
	# $src/ext holds the origin of $src/clone, the origin of $src.
	datasetexists $src/ext && log_must zfs rename $src/ext $top/ext
	destroy_cycle_tree $src
	destroy_cycle_tree $top
	rm -f $stream $errfile
}

log_assert "'zfs send -R' refuses a seed whose origin is in the stream"
log_onexit cleanup

log_must zfs create $top
log_must zfs create $top/ext
log_must mkfile 64k /$top/ext/file
log_must zfs snapshot $top/ext@base
log_must zfs clone $top/ext@base $src
log_must mkfile 64k /$src/file2
log_must zfs snapshot $src@a
log_must zfs clone $src@a $src/clone
log_must mkfile 64k /$src/clone/file3
log_must zfs promote $src/clone
log_must zfs rename $top/ext $src/ext
log_must eval "[[ $(get_prop origin $src) == $src/clone@a ]]"
log_must eval "[[ $(get_prop origin $src/clone) == $src/ext@base ]]"
log_must zfs snapshot -r $src@final

send_refused $src@final "'$src/clone' must be sent first, as the origin of '$src', but it is a clone of '$src/ext@base'" $stream $errfile

log_pass "'zfs send -R' refuses a seed whose origin is in the stream"
