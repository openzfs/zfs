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
#	When the send root is a clone of its descendant's snapshot and the
#	snapshot being sent has that snapshot's name, 'zfs send -R' would
#	need an incremental of the descendant from that snapshot to itself.
#	It must refuse the tree with an error before writing the stream,
#	instead of writing part of a stream and then failing.
#
# STRATEGY:
#	1. Promote $src/clone from $src@base, then take $src@base again.
#	2. 'zfs send -R $src@base' and 'zfs send -R -nv' must exit 1 with
#	   an error naming the origin, write nothing, and leave no holds
#	   behind.
#	3. A later snapshot of the tree must still replicate.
#

verify_runnable "both"

top=$POOL3/pot
src=$top/src
rcv=$POOL2/pot
stream=$BACKDIR/pot.zsend
errfile=$BACKDIR/pot.err

function cleanup
{
	destroy_cycle_tree $src
	destroy_cycle_tree $top
	destroy_cycle_tree $rcv
	rm -f $stream $errfile
}

log_assert "'zfs send -R' refuses a send root cloned from a snapshot" \
    "named like the one being sent"
log_onexit cleanup

log_must zfs create $top
log_must zfs create $src
log_must mkfile 64k /$src/file
log_must zfs snapshot $src@base
log_must zfs clone $src@base $src/clone
log_must mkfile 64k /$src/clone/file2
log_must zfs promote $src/clone
log_must mkfile 64k /$src/file3
log_must zfs snapshot $src@base
log_must eval "[[ $(get_prop origin $src) == $src/clone@base ]]"

send_refused $src@base "'$src' is a clone of '$src/clone@base', which has the same name as the snapshot being sent" $stream $errfile

log_must zfs snapshot -r $src@final
log_must eval "zfs send -R $src@final > $stream"
log_must eval "zfs receive $rcv < $stream"
log_must cmp_ds_subs $src $rcv
log_must cmp_ds_cont $src $rcv
log_must cmp_ds_cont $src/clone $rcv/clone
log_must eval "[[ $(get_prop origin $rcv) == $rcv/clone@base ]]"

log_pass "'zfs send -R' refuses a send root cloned from a snapshot" \
    "named like the one being sent"
