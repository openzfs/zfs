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

. $STF_SUITE/tests/functional/projectquota/projectquota_common.kshlib

#
# DESCRIPTION:
#	RENAME_EXCHANGE checks the project ID in both directions.
#
# STRATEGY:
#	1. Create two directories with different project IDs and the inherit
#	   flag, and one without a project.
#	2. Exchange a file, and a directory, between any two of them, naming
#	   either one first.  It has to fail with EXDEV if one of the objects
#	   would end up in a directory that passes on another project ID, and
#	   leave both names as they were.
#	3. Exchange two files within a directory, and between two directories
#	   with the same project ID, which is allowed.
#

verify_runnable "global"

function cleanup
{
	log_must rm -rf $PRJDIR
}

# The exchange has to fail with EXDEV and change nothing.
function exchange_refused # path1 path2
{
	typeset before="$(get_objnum $1) $(get_objnum $2)" out

	out=$(renameat2 -x $1 $2 2>&1) &&
	    log_fail "exchange of $1 and $2 was allowed"
	[[ $out == *[Cc]ross-device* ]] ||
	    log_fail "exchange of $1 and $2 failed with \"$out\", not EXDEV"
	[[ "$(get_objnum $1) $(get_objnum $2)" == "$before" ]] ||
	    log_fail "refused exchange of $1 and $2 changed the names"
	log_note "exchange of $1 and $2: $out"
}

function exchange_allowed # path1 path2
{
	typeset before="$(get_objnum $1) $(get_objnum $2)"

	log_must renameat2 -x $1 $2
	[[ "$(get_objnum $2) $(get_objnum $1)" == "$before" ]] ||
	    log_fail "exchange of $1 and $2 didn't exchange them"
}

log_onexit cleanup
log_assert "RENAME_EXCHANGE checks the project ID in both directions"

log_must mkdir $PRJDIR
log_must touch $PRJDIR/probe
if ! renameat2 -C || ! renameat2 -x $PRJDIR/probe $PRJDIR/probe; then
	log_unsupported "RENAME_EXCHANGE is not supported by this kernel"
fi

for d in a a2 b none; do
	log_must mkdir $PRJDIR/$d
done
log_must zfs project -p $PRJID1 -s $PRJDIR/a
log_must zfs project -p $PRJID1 -s $PRJDIR/a2
log_must zfs project -p $PRJID2 -s $PRJDIR/b
for d in a a2 b none; do
	log_must touch $PRJDIR/$d/file $PRJDIR/$d/file2
	log_must mkdir $PRJDIR/$d/dir
done

for x in file dir; do
	for y in file dir; do
		exchange_refused $PRJDIR/a/$x $PRJDIR/b/$y
		exchange_refused $PRJDIR/b/$y $PRJDIR/a/$x
		exchange_refused $PRJDIR/a/$x $PRJDIR/none/$y
		exchange_refused $PRJDIR/none/$y $PRJDIR/a/$x
	done
done

exchange_allowed $PRJDIR/a/file $PRJDIR/a/file2
exchange_allowed $PRJDIR/a/file $PRJDIR/a2/dir
exchange_allowed $PRJDIR/none/file $PRJDIR/none/dir

log_pass "RENAME_EXCHANGE checks the project ID in both directions"
