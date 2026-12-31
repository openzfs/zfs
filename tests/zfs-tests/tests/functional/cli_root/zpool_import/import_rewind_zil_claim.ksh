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

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zpool_import/zpool_import.kshlib

#
# DESCRIPTION:
# A writable 'zpool import -T <txg>' must claim the ZIL that was live at that
# txg relative to that txg, even though newer uberblocks are still on disk.
#
# STRATEGY:
# 1. Create a pool and run a synchronous writer, so the ZIL is never empty.
# 2. Checkpoint the pool while the writer runs, then freeze it.  The freeze
#    keeps the export from emptying the log on disk.
# 3. Stop the writer, export, and import the pool read-write at the
#    checkpointed txg.  Check that the import does not fall back to an older
#    txg, because it would then discard the log.
# 4. Export and import it again, and check it with a scrub and zdb.
#
# NOTES:
#	The freeze does not keep the older txgs intact on disk.  ZFS can reuse
#	the blocks that were freed up to the freeze txg, and the txgs after
#	the freeze then write over them.  Only the checkpointed state is sure
#	to be intact.
#

verify_runnable "global"

typeset pool=rewind_zil_claim
typeset dir=$TEST_BASE_DIR/rewind_zil_claim
typeset writer=""

function cleanup
{
	if [[ -n $writer ]]; then
		touch $dir/stop
		wait $writer
	fi
	poolexists $pool && destroy_pool $pool
	rm -rf $dir
}

log_onexit cleanup

log_assert "zpool import -T claims the ZIL relative to the imported txg"

log_must rm -rf $dir
log_must mkdir -p $dir
log_must truncate -s $MINVDEVSIZE $dir/vdev
log_must zpool create $pool $dir/vdev
log_must zfs create -o sync=always -o recordsize=4k $pool/fs
typeset mntpnt=$(get_prop mountpoint $pool/fs)

(
	typeset -i i=0
	while [[ ! -f $dir/stop ]]; do
		dd if=/dev/urandom of=$mntpnt/f$(( i % 50 )) bs=4k count=8 \
		    oflag=sync conv=notrunc 2>/dev/null
		(( i += 1 ))
	done
) &
writer=$!
sleep 2
log_must zpool checkpoint $pool
log_must zpool freeze $pool
sleep 2
log_must touch $dir/stop
log_must wait $writer
log_must zpool export $pool
typeset -i txg=$(get_checkpointed_txg $pool $dir)
(( txg > 0 )) || log_fail "no checkpointed txg found"
log_note "importing at txg $txg"

typeset out
out=$(zpool import -d $dir -T $txg $pool 2>&1) ||
    log_fail "zpool import -T $txg failed: $out"
[[ $out != *"returned to its state"* ]] ||
    log_fail "The import fell back to an older txg: $out"
log_must zpool export $pool
log_must zpool import -d $dir $pool
log_must zpool scrub -w $pool
log_must check_pool_status $pool "errors" "No known data errors"
log_must zpool export $pool
log_must zdb -e -p $dir -b $pool

log_pass "zpool import -T claims the ZIL relative to the imported txg"
