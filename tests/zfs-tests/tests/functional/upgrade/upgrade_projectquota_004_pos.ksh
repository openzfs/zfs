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

. $STF_SUITE/tests/functional/upgrade/upgrade_common.kshlib

#
# DESCRIPTION:
#	The upgrade that follows enabling feature@project_quota on a pool
#	whose user object accounting is already complete activates the
#	feature without rewriting the filesystem's dnode blocks.
#
# STRATEGY:
#	1. Create a pool with feature@project_quota disabled and a
#	   filesystem with 2000 files, then unmount it.
#	2. Upgrade the pool, snapshot the filesystem to mark the txg, and
#	   mount it: the feature becomes active.
#	3. Count the meta-dnode's L0 blocks born after the snapshot.
#

verify_runnable "global"

typeset fs=$TESTPOOL/fs1

function cleanup
{
	destroy_pool $TESTPOOL
}

log_assert "the project_quota upgrade doesn't rewrite every dnode block"
log_onexit cleanup

# 1. A pool without feature@project_quota, with 2000 files.
log_must zpool create -f -o feature@project_quota=disabled -m $TESTDIR \
    $TESTPOOL $TMPDEV
log_must zfs create $fs
log_must mkfiles $TESTDIR/fs1/tf 2000
log_must sync_pool $TESTPOOL true
log_must zfs unmount $fs

# 2. Upgrade, mark the txg, mount.
log_must zpool upgrade $TESTPOOL
[[ "$(zpool get -H -o value feature@project_quota $TESTPOOL)" == \
    "enabled" ]] || log_fail "feature@project_quota not enabled by upgrade"
log_must zfs snapshot $fs@before
typeset -i txg=$(get_prop createtxg $fs@before)
log_must zfs mount $fs
wait_project_quota_active $TESTPOOL
log_must sync_pool $TESTPOOL true

# 3. The meta-dnode's L0 blocks (B=birth/physbirth) born after txg.
zdb -ddddd $fs 0 > $TEST_BASE_DIR/upgrade_pq_004.zdb ||
    log_fail "zdb -ddddd $fs 0 failed"
typeset counts=$(awk -v from=$txg '$2 == "L0" && match($0, / B=[0-9]+/) {
	total++
	if (substr($0, RSTART + 3, RLENGTH - 3) + 0 > from) newer++
    } END { printf "%d %d\n", total, newer }' $TEST_BASE_DIR/upgrade_pq_004.zdb)
rm -f $TEST_BASE_DIR/upgrade_pq_004.zdb
typeset -i total=${counts% *}
typeset -i rewritten=${counts#* }
log_note "dnode blocks: $total, born after txg $txg: $rewritten"
(( total >= 50 )) || log_fail "only $total dnode blocks found"
(( rewritten <= 2 )) ||
    log_fail "the upgrade rewrote $rewritten of $total dnode blocks"

log_pass "the project_quota upgrade doesn't rewrite every dnode block"
