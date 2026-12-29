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
#	'zfs send -R' refuses a tree in which a file system below the send
#	root is a clone of a snapshot of its own descendant, with an error
#	and before writing any of the stream, instead of failing an
#	assertion (debug) or looping forever (release) (#6066).  Only the
#	send root itself may be such a clone.
#
# STRATEGY:
#	1. Below the send root $top, make $top/a a clone of $top/a/c@s1
#	   and $top/d a clone of $top/d/e/f@s1 (two levels down).
#	2. 'zfs send -R $top@final' and 'zfs send -R -nv' must exit 1 with
#	   an error naming a clone and its origin, write nothing, and leave
#	   no holds behind.
#	3. Undo the promotions: the same send must then work, and the
#	   received tree must match.
#

verify_runnable "both"

top=$POOL3/cyc
rcv=$POOL2/cyc
stream=$BACKDIR/cyc.zsend
errfile=$BACKDIR/cyc.err

function cleanup
{
	destroy_cycle_tree $top
	destroy_cycle_tree $rcv
	rm -f $stream $errfile
}

log_assert "'zfs send -R' refuses a file system below the send root that" \
    "is a clone of its own descendant"
log_onexit cleanup

log_must zfs create $top
log_must zfs create $top/a
log_must zfs create -p $top/d/e
log_must mkfile 128k /$top/a/file
log_must mkfile 64k /$top/d/file
log_must zfs snapshot $top/a@s1
log_must zfs snapshot $top/d@s1
log_must zfs clone $top/a@s1 $top/a/c
log_must zfs clone $top/d@s1 $top/d/e/f
log_must mkfile 32k /$top/a/c/file2
log_must zfs promote $top/a/c
log_must zfs promote $top/d/e/f
log_must eval "[[ $(get_prop origin $top/a) == $top/a/c@s1 ]]"
log_must eval "[[ $(get_prop origin $top/d) == $top/d/e/f@s1 ]]"
log_must zfs snapshot -r $top@final

send_refused $top@final "which can only be sent after" $stream $errfile
log_must grep -qE \
    "'$top/(a|d)' is a clone of '$top/(a/c|d/e/f)@s1', which can only be sent after '$top/(a|d)'" \
    $errfile

# Undo the promotions: the same snapshots now send and receive.
log_must zfs promote $top/a
log_must zfs promote $top/d
log_must eval "zfs send -R $top@final > $stream"
log_must eval "zfs receive $rcv < $stream"
log_must cmp_ds_subs $top $rcv
for ds in "" /a /a/c /d /d/e /d/e/f; do
	log_must cmp_ds_cont $top$ds $rcv$ds
done
log_must eval "[[ $(get_prop origin $rcv/a/c) == $rcv/a@s1 ]]"
log_must eval "[[ $(get_prop origin $rcv/d/e/f) == $rcv/d@s1 ]]"

log_pass "'zfs send -R' refuses a file system below the send root that" \
    "is a clone of its own descendant"
