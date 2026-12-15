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
# Copyright (c) 2016 by Delphix. All rights reserved.
#
. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zpool_initialize/zpool_initialize.kshlib

#
# DESCRIPTION:
# Initializing does not cause file corruption.
#
# STRATEGY:
# 1. Create a one-disk pool.
# 2. Write data to the pool.
# 3. Start initializing and verify that initializing is active.
# 4. Write more data to the pool.
# 5. Export the pool and run zdb to validate checksums.
# 6. Repeat for other VDEVs.
#

function cleanup
{
	if ! poolexists $TESTPOOL && [[ -n "$guid" ]]; then
		zpool import $guid >/dev/null 2>&1
	fi
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
}

#
# zdb reads the pool as of the txg it opens.  While the pool is imported,
# blocks freed after that txg may be overwritten before zdb reads them,
# by initializing among others, and zdb then reports checksum errors the
# pool does not have.  So check the pool exported, by guid: other devices
# may carry stale labels of a pool by this name.
#
function verify_checksums
{
	guid=$(get_pool_prop guid $TESTPOOL)
	log_must zpool export $TESTPOOL
	log_must zdb -e -cc $guid
	log_must zpool import $guid
}

typeset guid=""
log_onexit cleanup

DISK1=${DISKS%% *}

for type in "" "anymirror0"; do

	log_must zpool create -f $TESTPOOL $type $DISK1
	log_must dd if=/dev/urandom of=/$TESTPOOL/file1 bs=1M count=30
	sync_all_pools

	log_must zpool initialize $TESTPOOL

	verify_checksums

	[[ -z "$(initialize_progress $TESTPOOL $DISK1)" ]] && \
	    log_fail "Initializing did not start"

	log_must dd if=/dev/urandom of=/$TESTPOOL/file2 bs=1M count=30
	sync_all_pools

	verify_checksums

	poolexists $TESTPOOL && destroy_pool $TESTPOOL

done

log_pass "Initializing does not corrupt existing or new data"
