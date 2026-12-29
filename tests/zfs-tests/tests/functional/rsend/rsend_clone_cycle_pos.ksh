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
#	'zfs send -R' of a send root that 'zfs promote' made a clone of a
#	snapshot of its child, or of a file system two levels below it,
#	replicates the tree, clone relationships included.
#
# STRATEGY:
#	1. Make $top/a a clone of $top/a/c@s1 and $top/d a clone of
#	   $top/d/e/f@s1.
#	2. 'zfs send -R' each of them and receive the stream.
#	3. The received trees must hold the same file systems, data,
#	   snapshot GUIDs and origins.
#

verify_runnable "both"

top=$POOL3/cyc
rcv=$POOL2/cyc
stream=$BACKDIR/cyc.zsend

function cleanup
{
	destroy_cycle_tree $top
	destroy_cycle_tree $rcv/a
	destroy_cycle_tree $rcv/d
	destroy_cycle_tree $rcv
	rm -f $stream
}

#
# replicated SNAPSHOT DESTINATION CLONE ORIGIN: 'zfs send -R SNAPSHOT'
# received into DESTINATION must match, with the received CLONE a clone
# of the received ORIGIN (both relative to the send root).
#
function replicated
{
	typeset snap=$1 dst=$2 clone=$3 origin=$4
	typeset fs=${snap%@*} ds s

	log_must eval "zfs send -R -nv $snap"
	log_must eval "zfs send -R $snap > $stream"
	log_must eval "zfs receive $dst < $stream"
	log_must cmp_ds_subs $fs $dst
	for ds in $(zfs list -H -r -t filesystem -o name $fs); do
		log_must cmp_ds_cont $ds $dst${ds#$fs}
		for s in $(zfs list -H -d 1 -t snapshot -o name $ds); do
			log_must eval "[[ $(get_prop guid $s) == \
			    $(get_prop guid $dst${s#$fs}) ]]"
		done
	done
	log_must eval "[[ $(get_prop origin $dst$clone) == $dst$origin ]]"
	log_must eval "[[ $(get_prop origin $dst${origin%@*}) == - ]]"
}

log_assert "'zfs send -R' replicates a send root that is a clone of its" \
    "descendant"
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
log_must mkfile 32k /$top/a/file3
log_must mkfile 32k /$top/d/e/f/file2
log_must zfs promote $top/a/c
log_must zfs promote $top/d/e/f
log_must eval "[[ $(get_prop origin $top/a) == $top/a/c@s1 ]]"
log_must eval "[[ $(get_prop origin $top/d) == $top/d/e/f@s1 ]]"
log_must zfs snapshot -r $top@final
log_must zfs create $rcv

replicated $top/a@final $rcv/a "" /c@s1
replicated $top/d@final $rcv/d "" /e/f@s1

log_pass "'zfs send -R' replicates a send root that is a clone of its" \
    "descendant"
