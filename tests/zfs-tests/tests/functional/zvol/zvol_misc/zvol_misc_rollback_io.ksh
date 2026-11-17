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

. $STF_SUITE/tests/functional/zvol/zvol_misc/zvol_misc_common.kshlib

#
# DESCRIPTION:
#	I/O to a zvol waits while a rollback suspends it, and does not fail.
#
# STRATEGY:
# 1. Create a zvol and a snapshot of it, without and with blk-mq.
# 2. Read and write each zvol with fio, and roll it back again and again
#    meanwhile. Each rollback also closes the ZIL, so the next write opens it.
# 3. fio reports no error.
#

verify_runnable "global"

if ! is_linux; then
	log_unsupported "Only Linux has blk-mq zvols"
fi

typeset vol=$TESTPOOL/rollback_io
typeset -i count
typeset pid=""

function cleanup
{
	[[ -n "$pid" ]] && kill $pid 2>/dev/null && wait $pid
	datasetexists "$vol" && destroy_dataset "$vol" -r
	log_must restore_tunable VOL_USE_BLK_MQ
}

log_assert "I/O to a zvol waits while a rollback suspends it"
log_onexit cleanup

log_must save_tunable VOL_USE_BLK_MQ

for blk_mq in 0 1; do
	set_blk_mq $blk_mq
	log_must zfs create -V 64M "$vol"
	block_device_wait "$ZVOL_DEVDIR/$vol"
	log_must zfs snapshot "$vol@snap"

	fio --name=rollback --filename="$ZVOL_DEVDIR/$vol" --rw=randrw \
	    --ioengine=psync --direct=1 --bs=4k --size=64M --numjobs=4 \
	    --time_based --runtime=5 >/dev/null &
	pid=$!

	count=0
	while kill -0 $pid 2>/dev/null; do
		log_must zfs rollback "$vol@snap"
		((count += 1))
	done
	wait $pid || log_fail "fio failed with blk-mq=$blk_mq"
	pid=""
	log_note "blk-mq=$blk_mq: $count rollbacks"

	log_must destroy_dataset "$vol" -r
done

log_pass "I/O to a zvol waits while a rollback suspends it"
