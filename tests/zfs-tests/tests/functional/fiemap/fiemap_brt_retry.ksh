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
#	FIEMAP finds a clone that waits for its TXG to sync, even if the
#	block's last synced clone is freed during the lookup in the BRT ZAP.
#
# STRATEGY:
#	1. Clone a file once and sync, so that the entries are in the ZAP.
#	2. Pause a FIEMAP of the file before its first lookup there.
#	3. Free the clone and sync, which removes the entries from the ZAP.
#	4. Clone the file again, with no sync.  TXG_TIMEOUT is raised so
#	   that the references stay in a pending tree.
#	5. Let the FIEMAP go on.  Its lookup misses, and it must search
#	   again and find the new clone: all of the file must be SHARED.
#

verify_runnable "global"
verify_inject_points

claim="FIEMAP finds a new clone when the last synced one is freed."
log_assert $claim

typeset tmp=$TEST_BASE_DIR/fiemap_brt_retry.$$
typeset -i map=0 sync=0

log_must save_tunable TXG_TIMEOUT
log_must set_tunable64 TXG_TIMEOUT 600

function cleanup
{
	zinject -c all
	((map != 0)) && wait $map
	((sync != 0)) && wait $sync
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
	rm -f $tmp.map
	log_must restore_tunable TXG_TIMEOUT
}
log_onexit cleanup

set -A d $DISKS
log_must zpool create -O recordsize=128k -O compression=off $TESTPOOL ${d[0]}

# The clone of another file keeps the BRT ZAP in use when c1 is freed.  An
# empty ZAP is destroyed, and that waits for the paused lookup.
typeset f=/$TESTPOOL/f
typeset keep=/$TESTPOOL/keep
log_must dd if=/dev/urandom of=$f bs=128k count=16 status=none
log_must dd if=/dev/urandom of=$keep bs=128k count=1 status=none
log_must sync_pool $TESTPOOL
log_must clonefile -r $f /$TESTPOOL/c1 0 0 2097152
log_must clonefile -r $keep /$TESTPOOL/keep1 0 0 131072
log_must sync_pool $TESTPOOL
log_must sync_pool $TESTPOOL

typeset id=$(zinject -q -n brt_exists:lookup -A pause -D 120000 $TESTPOOL)
log_must test -n "$id"
fiemap -N $f >$tmp.map &
map=$!
wait_inject_point $id || log_fail "FIEMAP did not look in the BRT ZAP"

{ rm /$TESTPOOL/c1 && zpool sync $TESTPOOL && zpool sync $TESTPOOL; } &
sync=$!
typeset -i deadline=$((SECONDS + 60))
while kill -0 $sync 2>/dev/null && ((SECONDS < deadline)); do
	sleep 0.2
done
kill -0 $sync 2>/dev/null &&
    log_fail "Freeing the clone and syncing waited for a FIEMAP"
wait $sync || log_fail "Freeing the clone and syncing failed"
sync=0
kill -0 $map || log_fail "FIEMAP ended before the clone was freed and synced"

clonefile -r $f /$TESTPOOL/c2 0 0 2097152 ||
    log_fail "Cloning the file again during the pause failed"

zinject -c $id || log_fail "Ending the pause failed"
wait $map || log_fail "FIEMAP failed after the pause"
map=0

# Only the first block is looked up in the ZAP.  The search of the pending
# trees finds the others.
typeset -i n=$(grep -c '^ext ' $tmp.map)
((n == 16)) || log_fail "FIEMAP returned $n extents after the pause, not 16"
n=$(grep '^ext ' $tmp.map | grep -cw shared)
((n == 16)) || log_fail "$n of 16 extents are SHARED after the pause, not all"

log_pass $claim
