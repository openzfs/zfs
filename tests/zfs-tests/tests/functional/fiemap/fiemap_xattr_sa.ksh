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
#	With xattr=sa, FIEMAP_FLAG_XATTR maps the SA area of a file
#	that has xattrs.  The bonus buffer is an inline extent at
#	logical 0, and a spill block follows it once there is one.
#
# STRATEGY:
#	The pool has one disk, so a physical offset is a DVA offset.
#	TXG_TIMEOUT is raised so that only a sync writes a change out.
#	1k dnodes leave room in the bonus buffer for a security label
#	next to the small xattr.
#
#	1. A file with no xattrs maps no extents, without error.
#	2. A file whose one xattr was removed maps no extents, without
#	   error.
#	3. One small xattr maps one inline extent at logical 0,
#	   flagged LAST.
#	4. A 2k xattr does not fit in the bonus buffer.  Mapped before
#	   any sync, the map is the inline extent, then one that
#	   starts where the first ends, at the offset of the spill
#	   block zdb shows, and is not inline, NOT_ALIGNED and LAST.
#	5. A map from the end of the inline extent returns just the
#	   spill extent, flagged LAST.
#	6. A count request counts 2.
#	7. With FIEMAP_FLAG_COPIES the map is the inline extent and
#	   one extent for each DVA of the spill block, and ends with
#	   LAST.
#
#	Where every new file gets an xattr, such as an SELinux label,
#	steps 1 and 2 cannot be run and are skipped.
#

verify_runnable "global"

claim="FIEMAP_FLAG_XATTR maps the bonus buffer and the spill block."
log_assert $claim

log_must save_tunable TXG_TIMEOUT
log_must set_tunable64 TXG_TIMEOUT 600

function cleanup
{
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
	log_must restore_tunable TXG_TIMEOUT
}
log_onexit cleanup

# True if the map in $1 is an inline extent at logical 0, then one at
# physical offset $2 that starts where the first ends, and is not
# inline, NOT_ALIGNED and flagged LAST.
function bonus_then_spill
{
	echo "$1" | awk -v off=$2 '
	    $1 == "ext" {
		n++
		l[n] = $2
		p[n] = $3
		len[n] = $4
		for (i = 6; i <= NF; i++) {
			if ($i == "inline")
				inl[n] = 1
			if ($i == "not_aligned")
				na[n] = 1
			if ($i == "last")
				last[n] = 1
		}
	    }
	    END {
		exit !(n == 2 && l[1] == 0 && inl[1] && !last[1] &&
		    l[2] == len[1] && p[2] == off && !inl[2] &&
		    na[2] && last[2])
	    }'
}

log_must zpool create -O recordsize=128k -O compression=off \
    $TESTPOOL ${DISKS%% *}
# zdb reads a name without a slash as the pool, not its root dataset.
log_must zfs create -o xattr=sa -o dnodesize=1k $TESTPOOL/sa

typeset f=/$TESTPOOL/sa/f
log_must touch $f
if [[ -n "$(xattrutil list $f)" ]]; then
	log_note "New files get xattrs here, skipping steps 1 and 2"
else
	log_must sync_pool $TESTPOOL
	log_must test -z "$(fiemap_errno -x $f)"
	log_must test "$(fiemap_mapped -x $f)" -eq 0

	typeset g=/$TESTPOOL/sa/g
	log_must touch $g
	log_must set_xattr small v $g
	log_must rm_xattr small $g
	log_must sync_pool $TESTPOOL
	log_must test -z "$(fiemap_errno -x $g)"
	log_must test "$(fiemap_mapped -x $g)" -eq 0
fi

log_must set_xattr small v $f
log_must sync_pool $TESTPOOL
log_must test "$(fiemap_nr_extents -x $f)" -eq 1
log_must test "$(fiemap_logical -x $f)" = "0"
log_must fiemap_all_flag inline -x $f
log_must fiemap_ends_last -x $f

typeset val=/$TESTPOOL/val
log_must file_write -o create -f $val -b 2048 -c 1 -d R
log_must eval "set_xattr_stdin big $f < $val"
typeset map=$(fiemap -x $f)
log_must sync_pool $TESTPOOL

# With six d's zdb prints every DVA of the spill block.
typeset spill=$(zdb -dddddd $TESTPOOL/sa $(get_objnum $f) |
    grep '^Spill block:')
[[ -n $spill ]] || log_fail "zdb shows no spill block"
typeset off=$(echo "$spill" | awk '{split($3, d, ":"); print d[2]}')
log_must bonus_then_spill "$map" $((16#$off))

typeset ilen=$(echo "$map" | awk '$1 == "ext" {print $4; exit}')
typeset sext=$(echo "$map" | awk '$1 == "ext" && ++n == 2')
log_must test "$(fiemap -x -c 1 -s $ilen $f | grep '^ext ')" = "$sext"

log_must test "$(fiemap_mapped -x -c 0 $f)" -eq 2

typeset -i ndvas=$(echo "$spill" | awk '{
	for (i = 3; $i ~ /^[0-9]+:[0-9a-f]+:[0-9a-f]+/; i++)
		n++
	print n + 0
}')
log_must test "$(fiemap_nr_extents -x -C $f)" -eq $((ndvas + 1))
log_must fiemap_ends_last -x -C $f

log_pass $claim
