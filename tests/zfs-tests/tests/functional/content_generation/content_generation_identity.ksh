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

. $STF_SUITE/tests/functional/content_generation/content_generation.kshlib

#
# DESCRIPTION:
#	The content generation is a value of one file: every name of the file
#	has it, and renaming the file, or promoting a clone and renaming it
#	in its origin's place, keeps it.
#
# STRATEGY:
#	1. A hard link has its file's value.
#	2. Renaming the file keeps its value.
#	3. Change a file in a clone, promote the clone, destroy its origin
#	   and rename the clone to the origin's name: the file keeps the
#	   value it had in the clone.
#

verify_runnable "global"

typeset origin=$TESTPOOL/cgen_origin clone=$TESTPOOL/cgen_clone
typeset data=$TEST_BASE_DIR/cgen_identity.data

function cleanup
{
	datasetexists $origin && destroy_dataset $origin -R
	datasetexists $clone && destroy_dataset $clone -R
	rm -rf "${TESTDIR:?}"/*
	rm -f $data
}

log_onexit cleanup

log_assert "The content generation is a value of one file"

log_must dd if=/dev/urandom of=$data bs=64k count=2 status=none

# 1. A hard link.
log_must cp $data $TESTDIR/a
cgen_synced $TESTDIR/a
typeset va=$CGEN
log_must ln $TESTDIR/a $TESTDIR/a.link
cgen_synced $TESTDIR/a.link
[[ $CGEN == $va ]] || log_fail "a hard link has another value"

# 2. A rename.
log_must mv $TESTDIR/a $TESTDIR/b
cgen_synced $TESTDIR/b
[[ $CGEN == $va ]] || log_fail "renaming the file changed its value"

# 3. A clone promoted and renamed in its origin's place.
log_must zfs create -o atime=off $origin
typeset odir=$(get_prop mountpoint $origin)
log_must cp $data $odir/f
log_must zfs snapshot $origin@s
log_must zfs clone -o atime=off $origin@s $clone
typeset cdir=$(get_prop mountpoint $clone)
log_must dd if=/dev/urandom of=$cdir/f bs=64k count=2 conv=notrunc \
    status=none
cgen_synced $cdir/f
typeset vclone=$CGEN
log_must zfs promote $clone
log_must zfs destroy -r $origin
log_must zfs rename $clone $origin
[[ $(get_prop mountpoint $origin) == $odir ]] || \
    log_fail "the clone is not mounted in the origin's place"
cgen_synced $odir/f
[[ $CGEN == $vclone ]] || \
    log_fail "promoting and renaming a clone changed its file's value"

log_pass "The content generation is a value of one file"
