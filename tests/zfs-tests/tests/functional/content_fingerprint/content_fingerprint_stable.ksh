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
# Copyright (c) 2026, iXsystems, Inc.
#

. $STF_SUITE/tests/functional/content_fingerprint/content_fingerprint.kshlib

#
# DESCRIPTION:
#	The content fingerprint of an unchanged file stays the same across
#	export and import and a read-only import, and a snapshot or a clone
#	of the file has the file's value until the file changes.  The value
#	names no file or dataset, but it names the pool: zpool reguid changes
#	every value.
#
# STRATEGY:
#	1. Create files with two block levels, one block, an embedded block
#	   and no block at all.  The two empty files have one value.
#	2. Export and import: every value is unchanged, without a sync.
#	3. Snapshot and clone: the files there have the live files' values.
#	   A change to a live file or a clone file changes only its value.
#	4. Roll back: the changed file has its old value.
#	5. Import read-only: every value is unchanged.
#	6. zpool reguid: every value changes, the two empty files still have
#	   one value, and the values survive an export and import.
#

verify_runnable "global"

typeset fs=$TESTPOOL/$TESTFS
typeset snap=$fs@cfp_stable
typeset clone=$TESTPOOL/cfp_clone

function cleanup
{
	poolexists $TESTPOOL || log_must zpool import $TESTPOOL
	if [[ $(get_pool_prop readonly $TESTPOOL) == on ]]; then
		log_must zpool export $TESTPOOL
		log_must zpool import $TESTPOOL
	fi
	datasetexists $clone && destroy_dataset $clone
	datasetexists $snap && destroy_dataset $snap
	rm -rf "${TESTDIR:?}"/*
}
log_onexit cleanup

#
# V holds the value each file must have.  read_values sets it and
# check_values compares with it.  Neither syncs, so both work in a
# read-only import.
#
typeset -A V

function read_values # file...
{
	typeset f

	for f in "$@"; do
		V[$f]=$(cfp $f)
		cfp_valid ${V[$f]} || log_fail "$f: ${V[$f]}"
	done
}

function check_values # what file...
{
	typeset what=$1 f

	shift
	for f in "$@"; do
		[[ $(cfp $f) == ${V[$f]} ]] || \
		    log_fail "$what: $f: $(cfp $f), not ${V[$f]}"
	done
}

log_assert "Content fingerprints are stable while the content is"

# 1. Files of several shapes.
typeset big=$TESTDIR/big one=$TESTDIR/one tiny=$TESTDIR/tiny
typeset empty1=$TESTDIR/empty1 empty2=$TESTDIR/empty2
log_must dd if=/dev/urandom of=$big bs=128k count=4 status=none
log_must dd if=/dev/urandom of=$one bs=4k count=1 status=none
log_must eval "printf abc > $tiny"
log_must touch $empty1 $empty2
set -A live $big $one $tiny $empty1 $empty2
log_must zpool sync $TESTPOOL
read_values ${live[@]}
[[ ${V[$empty1]} == ${V[$empty2]} ]] || log_fail "two empty files differ"

# 2. Every block pointer of a clean file is on disk, so the values are
# there at once after an import.
log_must zpool export $TESTPOOL
log_must zpool import $TESTPOOL
check_values "an import" ${live[@]}

# 3. A snapshot and a clone of unchanged files.
log_must zfs snapshot $snap
log_must zfs clone -o atime=off $snap $clone
typeset sdir=$TESTDIR/.zfs/snapshot/${snap#*@}
typeset cdir=$(get_prop mountpoint $clone)
typeset -a snapf clonef
typeset f
for f in ${live[@]}; do
	snapf+=($sdir/${f##*/})
	clonef+=($cdir/${f##*/})
	V[$sdir/${f##*/}]=${V[$f]}
	V[$cdir/${f##*/}]=${V[$f]}
done
check_values "a snapshot" ${snapf[@]}
check_values "a clone" ${clonef[@]}
typeset big0=${V[$big]}
log_must cfp_flip $big 7
log_must zpool sync $TESTPOOL
read_values $big
[[ ${V[$big]} != $big0 ]] || log_fail "a change kept the value"
log_must cfp_flip $cdir/one 0
log_must zpool sync $TESTPOOL
read_values $cdir/one
[[ ${V[$cdir/one]} != ${V[$one]} ]] || log_fail "a change in a clone kept it"
check_values "the snapshot" ${snapf[@]}
check_values "the origin of a changed clone" ${live[@]}

# 4. A rollback brings back the snapshot's block pointers.
log_must zfs rollback $snap
log_must zpool sync $TESTPOOL
V[$big]=$big0
check_values "a rollback" ${live[@]}

# 5. A read-only import, which cannot sync.
log_must zpool export $TESTPOOL
log_must zpool import -o readonly=on $TESTPOOL
check_values "a read-only import" ${live[@]}
log_must zpool export $TESTPOOL
log_must zpool import $TESTPOOL

# 6. The pool GUID is part of every value.
typeset -A old
for f in ${live[@]}; do
	old[$f]=${V[$f]}
done
log_must zpool reguid $TESTPOOL
log_must zpool sync $TESTPOOL
read_values ${live[@]}
for f in ${live[@]}; do
	[[ ${V[$f]} != ${old[$f]} ]] || log_fail "zpool reguid kept $f's value"
done
[[ ${V[$empty1]} == ${V[$empty2]} ]] || log_fail "two empty files differ"
log_must zpool export $TESTPOOL
log_must zpool import $TESTPOOL
check_values "an import after reguid" ${live[@]}

log_pass "Content fingerprints are stable while the content is"
