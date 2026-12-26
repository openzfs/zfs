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
# Copyright (c) 2026 by the OpenZFS project.  All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/fiemap/fiemap.kshlib

#
# DESCRIPTION:
#	FIEMAP_FLAG_XATTR maps the xattr directory and then each file
#	in it.  A caller that asks again from the end of the last
#	extent it got, as filefrag does, gets the same extents and
#	reaches LAST.  With xattr=sa, a file whose xattrs overflow the
#	SA maps its SA area and then the directory.
#
# STRATEGY:
#	1. With xattr=dir and compression off, give a file two small
#	   xattrs and one of 65535 bytes, the most xattrutil takes, so
#	   that each xattr file is one block.
#	2. The map has one extent for the directory and one for each
#	   xattr, in increasing logical order with no overlap, the
#	   last flagged LAST.  The large xattr maps at its full block
#	   size, 64k.  A count request counts the same number.
#	3. Mapping one extent per call, each call starting where the
#	   extent before it ended, returns the same extents and
#	   reaches LAST within a bounded number of calls.
#	4. With xattr=sa, set three 30k xattrs.  The third no longer
#	   fits under the 64k SA limit and goes to the directory.  The
#	   map starts with the inline bonus buffer at logical 0, and
#	   holds the 30k block of the third xattr, in order.
#

verify_runnable "global"

claim="FIEMAP_FLAG_XATTR maps the xattr directory and its files."
log_assert $claim

function cleanup
{
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
}
log_onexit cleanup

# True if the extents of $1 are in increasing logical order with no
# overlap and one of them is $2 bytes long.
function ordered_with
{
	fiemap -x $1 | awk -v want=$2 '
	    $1 == "ext" {
		if ($2 < end)
			bad = 1
		end = $2 + $4
		if ($4 == want)
			hit = 1
	    }
	    END { exit !(!bad && hit) }'
}

log_must zpool create -O recordsize=128k -O compression=off \
    $TESTPOOL $DISKS
log_must zfs create -o xattr=dir $TESTPOOL/dir
log_must zfs create -o xattr=sa $TESTPOOL/sa

typeset val=/$TESTPOOL/val
log_must file_write -o create -f $val -b 65535 -c 1 -d R

typeset f=/$TESTPOOL/dir/f
log_must touch $f
log_must set_xattr a 1 $f
log_must set_xattr b 2 $f
log_must eval "set_xattr_stdin big $f < $val"
log_must sync_pool $TESTPOOL

# One extent for each xattr, counting any label the system set, and
# one for the directory.
typeset -i want=$(xattrutil list $f | wc -l)
(( want += 1 ))
log_must test "$(fiemap_nr_extents -x $f)" -eq $want
log_must ordered_with $f 65536
log_must fiemap_ends_last -x $f
log_must test "$(fiemap_mapped -x -c 0 $f)" -eq $want

typeset full=$(echo $(fiemap -x $f | grep '^ext '))
typeset got="" line=""
typeset -i s=0 calls=0
while (( calls < 20 )); do
	line=$(fiemap -x -c 1 -s $s $f | grep '^ext ')
	(( calls += 1 ))
	[[ -n $line ]] || break
	got="$got $line"
	[[ $line == *" last"* ]] && break
	set -- $line
	(( s = $2 + $4 ))
done
log_must test "$(echo $got)" = "$full"

typeset part=/$TESTPOOL/part
log_must file_write -o create -f $part -b 30720 -c 1 -d R

typeset g=/$TESTPOOL/sa/g
log_must touch $g
for name in one two three; do
	log_must eval "set_xattr_stdin $name $g < $part"
done
log_must sync_pool $TESTPOOL

log_must test "$(fiemap_logical -x -c 1 $g)" = "0"
log_must fiemap_all_flag inline -x -c 1 $g
log_must ordered_with $g 30720
log_must fiemap_ends_last -x $g

log_pass $claim
