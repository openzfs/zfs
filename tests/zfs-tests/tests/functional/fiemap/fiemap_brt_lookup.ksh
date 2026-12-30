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

. $STF_SUITE/tests/functional/fiemap/fiemap.kshlib

#
# DESCRIPTION:
#	A slow or failing lookup in the BRT ZAP affects only the FIEMAP
#	that makes it.
#
# STRATEGY:
#	1. Clone a file twice and sync, so that the entries are in the ZAP.
#	2. Pause a FIEMAP before its first lookup there.
#	3. Free one of the clones and sync.  Both must finish while the
#	   FIEMAP is still paused.
#	4. Let the FIEMAP go on.  The file still has a clone, so all of it
#	   must be SHARED.
#	5. Fail a lookup.  FIEMAP must return the error, and succeed when
#	   it is tried again.
#

verify_runnable "global"
verify_inject_points

claim="A slow BRT lookup in FIEMAP does not hold up frees and txg syncs."
log_assert $claim

typeset tmp=$TEST_BASE_DIR/fiemap_brt_lookup.$$
typeset -i map=0 sync=0

function cleanup
{
	zinject -c all
	((map != 0)) && wait $map
	((sync != 0)) && wait $sync
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
	rm -f $tmp.map
}
log_onexit cleanup

set -A d $DISKS
log_must zpool create -O recordsize=128k -O compression=off $TESTPOOL ${d[0]}

# The second clone keeps the entries, and with them the BRT ZAP, in use when
# the first is freed.
typeset f=/$TESTPOOL/f
log_must dd if=/dev/urandom of=$f bs=128k count=16 status=none
log_must sync_pool $TESTPOOL
log_must clonefile -r $f /$TESTPOOL/c1 0 0 2097152
log_must clonefile -r $f /$TESTPOOL/c2 0 0 2097152
log_must sync_pool $TESTPOOL
log_must sync_pool $TESTPOOL

typeset id=$(zinject -q -n brt_exists:lookup -A pause -D 120000 $TESTPOOL)
log_must test -n "$id"
fiemap -N $f >$tmp.map &
map=$!
wait_inject_point $id || log_fail "FIEMAP did not look in the BRT ZAP"

{ rm /$TESTPOOL/c1 && zpool sync $TESTPOOL; } &
sync=$!
typeset -i deadline=$((SECONDS + 60))
while kill -0 $sync 2>/dev/null && ((SECONDS < deadline)); do
	sleep 0.2
done
kill -0 $sync 2>/dev/null &&
    log_fail "Freeing a clone and syncing waited for a FIEMAP"
wait $sync || log_fail "Freeing a clone and syncing failed"
sync=0
log_must kill -0 $map

log_must zinject -c $id
wait $map || log_fail "FIEMAP failed after the pause"
map=0
log_must test $(grep -c '^ext ' $tmp.map) -eq 16
log_must test $(grep '^ext ' $tmp.map | grep -cw shared) -eq 16

log_must zinject -q -n brt_exists:lookup -e io $TESTPOOL
log_must test "$(fiemap_errno $f)" -eq 5
log_must fiemap $f

log_pass $claim
