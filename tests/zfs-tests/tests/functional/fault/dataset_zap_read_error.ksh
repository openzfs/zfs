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
# Copyright 2026 Oxide Computer Company
#

#
# DESCRIPTION:
#	Holding a snapshot whose ZAP can't be read must fail with an error,
#	not panic the system.
#
# STRATEGY:
#	1. Create an encrypted file system with two snapshots, a and b.  An
#	   encrypted snapshot has a ZAP, which holds its IVSET guid.
#	2. Export and import the pool, so that nothing has read a's ZAP.
#	   Import without spa_load_verify(), whose traversal holds the
#	   datasets that were written recently, and read-only, so that the
#	   pool doesn't look for snapshots whose destroy was deferred.  The
#	   import holds the file system and b, its latest snapshot, but not a.
#	3. Inject read errors on a's ZAP and hold a (zfs list).  The hold
#	   must fail.
#	4. Clear the injection, and verify that a can be held.
#

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"

DISK=${DISKS%% *}
FS=$TESTPOOL/enc

function cleanup
{
	zinject -c all >/dev/null 2>&1
	set_tunable32 SPA_LOAD_VERIFY_METADATA 1
	# Destroying a read-only pool would leave its labels active.
	if poolexists $TESTPOOL; then
		log_must zpool export $TESTPOOL
		log_must zpool import -N $TESTPOOL
	fi
	destroy_pool $TESTPOOL
}

log_assert "A snapshot hold that can't read the snapshot's ZAP fails"
log_onexit cleanup

log_must zpool create -f $TESTPOOL $DISK
log_must eval "echo password | zfs create -o encryption=on" \
    "-o keyformat=passphrase -o keylocation=prompt $FS"
log_must zfs snapshot $FS@a
log_must zfs snapshot $FS@b
typeset obj=$(get_prop objsetid $FS@a)

log_must zpool export $TESTPOOL
log_must set_tunable32 SPA_LOAD_VERIFY_METADATA 0
log_must zpool import -N -o readonly=on $TESTPOOL
log_must set_tunable32 SPA_LOAD_VERIFY_METADATA 1

log_must zinject -b $(printf "0:%x:0:0" $obj) -e io $TESTPOOL

#
# Without the fix, the hold panics the system: a debug build in
# load_zfeature(), a non-debug one in dsl_dataset_get_remap_deadlist_object().
#
log_mustnot zfs list $FS@a

log_must zinject -c all
log_must zfs list $FS@a

log_pass "A snapshot hold that can't read the snapshot's ZAP fails"
