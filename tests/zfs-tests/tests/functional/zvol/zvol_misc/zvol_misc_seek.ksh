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
# Copyright (c) 2026 Kyle Evans <kevans@FreeBSD.org>
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/zvol/zvol_common.shlib

#
# DESCRIPTION:
#	Verify SEEK_DATA and SEEK_HOLE on a volmode=dev zvol report data,
#	holes and ENXIO consistently with regular files.
#
# STRATEGY:
# 1. Create a sparse volmode=dev zvol
# 2. Verify SEEK_DATA on the empty zvol fails with ENXIO
# 3. Write a single block in the middle of the zvol
# 4. Verify the data and hole offsets around the written block
# 5. Verify SEEK_DATA in the trailing hole fails with ENXIO
# 6. Fill the zvol and verify the only hole is at the end
# 7. Verify SEEK_DATA and SEEK_HOLE at and past the end fail with ENXIO
#

verify_runnable "global"

if ! is_freebsd; then
	log_unsupported "Only FreeBSD reports zvol holes through lseek(2)"
fi

typeset seekvol=$TESTPOOL/seekvol
typeset zvolpath=$ZVOL_DEVDIR/$seekvol
typeset -i volsize=$((16 * 1024 * 1024))
typeset -i bs=16384
typeset -i doff=$((1024 * 1024))
typeset -i dend=$((doff + bs))

function cleanup
{
	datasetexists $seekvol && destroy_dataset $seekvol
	restore_tunable DMU_OFFSET_NEXT_SYNC
}

log_assert "Verify SEEK_DATA and SEEK_HOLE on a zvol"
log_onexit cleanup

# Report holes even if the zvol has dirty data.
log_must save_tunable DMU_OFFSET_NEXT_SYNC
log_must set_tunable32 DMU_OFFSET_NEXT_SYNC 1

log_must zfs create -s -V $volsize -b $bs -o volmode=dev $seekvol
block_device_wait $zvolpath

# An empty zvol is all hole.
log_must seek_expect $zvolpath data 0 ENXIO
log_must seek_expect $zvolpath hole 0 0
log_must seek_expect $zvolpath data $volsize ENXIO
log_must seek_expect $zvolpath hole $volsize ENXIO
log_must seek_expect $zvolpath hole $((volsize * 2)) ENXIO

log_must dd if=/dev/urandom of=$zvolpath bs=$bs count=1 \
    oseek=$((doff / bs)) conv=notrunc
sync_pool $TESTPOOL

log_must seek_expect $zvolpath data 0 $doff
log_must seek_expect $zvolpath data $doff $doff
log_must seek_expect $zvolpath hole 0 0
log_must seek_expect $zvolpath hole $doff $dend
log_must seek_expect $zvolpath hole $dend $dend

# Nothing left to find in the trailing hole or past the end.
log_must seek_expect $zvolpath data $dend ENXIO
log_must seek_expect $zvolpath data $volsize ENXIO
log_must seek_expect $zvolpath hole $volsize ENXIO

# A full zvol is all data up to the hole at its end.
log_must dd if=/dev/urandom of=$zvolpath bs=1m count=$((volsize / 1048576))
sync_pool $TESTPOOL

log_must seek_expect $zvolpath data 0 0
log_must seek_expect $zvolpath data $((volsize - bs)) $((volsize - bs))
log_must seek_expect $zvolpath hole 0 $volsize
log_must seek_expect $zvolpath hole $((volsize - bs)) $volsize
log_must seek_expect $zvolpath data $volsize ENXIO
log_must seek_expect $zvolpath hole $volsize ENXIO

log_pass "SEEK_DATA and SEEK_HOLE on a zvol work as expected"
