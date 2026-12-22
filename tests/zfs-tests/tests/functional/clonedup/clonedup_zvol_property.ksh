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
# Copyright (c) 2026, Patrick Domack. All rights reserved.
#

. $STF_SUITE/tests/functional/clonedup/clonedup.kshlib

#
# DESCRIPTION:
#	The clonedup property applies to volumes.  clonedup=off keeps
#	a volume out of a run, as a source and as a destination.
#	clonedup=source lets a file share a volume's blocks and never
#	rewrites the volume.
#
# STRATEGY:
#	1. Write a file, then a volume with clonedup=off and the same
#	   content.  Write another file, then a volume with
#	   clonedup=source and the same content.  Each volume is newer
#	   than its file, so with clonedup=on a run would rewrite the
#	   volume onto the file's blocks.  On FreeBSD the off volume
#	   is in volmode=dev, since the apply owns no closed volume
#	   that GEOM can taste.
#	2. Run.  It skips no pair.  The off volume shares nothing and
#	   keeps its blocks.  The second file shares every block of
#	   the source volume, and the source volume keeps its blocks.
#	3. Each volume reads back as its file.
#

verify_runnable "global"

log_assert "clonedup=off and clonedup=source apply to volumes"
log_onexit clonedup_cleanup

typeset all="$(clonedup_all_blocks)"
typeset nbytes=$((CD_BS * CD_BLOCKS))

clonedup_pool_create
clonedup_write /$TESTPOOL/f1
clonedup_write /$TESTPOOL/f2
clonedup_sync
clonedup_zvol_create $TESTPOOL/voff -o clonedup=off \
    $(clonedup_ownable_volmode)
clonedup_zvol_create $TESTPOOL/vsrc -o clonedup=source
log_must [ "$(get_prop clonedup $TESTPOOL/voff)" = "off" ]
log_must [ "$(get_prop clonedup $TESTPOOL/vsrc)" = "source" ]
clonedup_zvol_fill /$TESTPOOL/f1 $TESTPOOL/voff
clonedup_zvol_fill /$TESTPOOL/f2 $TESTPOOL/vsrc
clonedup_sync

typeset offblocks="$(clonedup_vol_blocks $TESTPOOL/voff)"
typeset srcblocks="$(clonedup_vol_blocks $TESTPOOL/vsrc)"
log_must [ $(echo "$srcblocks" | wc -l) -eq $CD_BLOCKS ]
clonedup_check_shared_vol $TESTPOOL f1 $TESTPOOL/voff ""
clonedup_check_shared_vol $TESTPOOL f2 $TESTPOOL/vsrc ""

clonedup_run
clonedup_jstat_is clonedup_applied $CD_BLOCKS
clonedup_check_skips 0 0 0 0 0 0
clonedup_check_shared_vol $TESTPOOL f1 $TESTPOOL/voff ""
log_must [ "$(clonedup_vol_blocks $TESTPOOL/voff)" = "$offblocks" ]
clonedup_check_shared_vol $TESTPOOL f2 $TESTPOOL/vsrc "$all"
log_must [ "$(clonedup_vol_blocks $TESTPOOL/vsrc)" = "$srcblocks" ]

log_must eval "clonedup_zvol_read $TESTPOOL/voff |" \
    "cmp -n $nbytes - /$TESTPOOL/f1"
log_must eval "clonedup_zvol_read $TESTPOOL/vsrc |" \
    "cmp -n $nbytes - /$TESTPOOL/f2"
clonedup_leakcheck

log_pass "clonedup=off and clonedup=source apply to volumes"
