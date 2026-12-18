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
# Copyright (c) 2026 by Oxide Computer Company. All rights reserved.
#

. $STF_SUITE/tests/functional/cli_root/zpool_labelclear/labelclear.cfg

#
# DESCRIPTION:
# zpool labelclear -f clears the labels and the L2ARC device header of a
# cache device with 4K sectors.  A raw device rejects a write of part of a
# sector, so the header must be cleared with whole sectors.
#
# STRATEGY:
# 1. Create an md device with 4K sectors.
# 2. Create a pool with the md device as a cache device, and export it.
# 3. Check that the L2ARC device header is there.
# 4. Check that zpool labelclear -f succeeds, and that the labels and the
#    L2ARC device header are gone.
#

verify_runnable "global"

typeset data=$TEST_BASE_DIR/labelclear_data
typeset cachefile=$TEST_BASE_DIR/labelclear_cache
typeset md=""

function cleanup
{
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	[[ -n $md ]] && log_must mdconfig -d -u $md
	rm -f $data $cachefile
}

# The L2ARC device header is at VDEV_LABEL_START_SIZE (4M) and takes up
# one 4K sector.  Succeed if that sector is all zeros.
function l2arc_header_is_zero
{
	dd if=/dev/$md bs=4096 skip=1024 count=1 2>/dev/null | \
	    od -An -v -tx1 | tr -d ' \n' | grep -qv '[1-9a-f]'
}

log_onexit cleanup
log_assert "zpool labelclear -f clears a cache device with 4K sectors"

log_must truncate -s $MINVDEVSIZE $data $cachefile
md=$(mdconfig -a -t vnode -S 4096 -f $cachefile)
[[ -n $md ]] || log_fail "mdconfig failed"

log_must zpool create -f $TESTPOOL $data cache /dev/$md
log_must zpool export $TESTPOOL
log_mustnot l2arc_header_is_zero

log_must zpool labelclear -f /dev/$md
log_mustnot zdb -lq /dev/$md
log_must l2arc_header_is_zero

log_pass "zpool labelclear -f clears a cache device with 4K sectors"
