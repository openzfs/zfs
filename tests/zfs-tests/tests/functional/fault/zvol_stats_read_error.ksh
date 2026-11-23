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
# DESCRIPTION:
#	When a volume's dnodes can't be read, "zfs get" and "zfs list" must
#	report the read error.  They must not panic the system, whatever the
#	error.
#
# STRATEGY:
#	1. Create a volume with volmode=none, so that no device node holds
#	   it open.  Turn off the dbuf caches, and export and import the
#	   pool without mounting, so that none of the volume's blocks stays
#	   in memory.
#	2. Inject checksum errors on the volume's first block of dnodes,
#	   which holds the dnodes of the volume's data object and of the
#	   ZAP that holds its size, and flush the ARC.  (EIO, unlike other
#	   errors, did not panic.)
#	3. "zfs get volsize" of the volume must fail, and "zfs list -r" of
#	   the pool, which reaches the volume by iterating the pool's
#	   datasets, must leave it out.
#	4. Clear the injection, and check that both see the volume.
#

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"

DISK=${DISKS%% *}
VOL=$TESTPOOL/vol

function cleanup
{
	zinject -c all >/dev/null 2>&1
	restore_tunable DBUF_CACHE_MAX_BYTES
	restore_tunable DBUF_METADATA_CACHE_MAX_BYTES
	destroy_pool $TESTPOOL
}

log_assert "A read error on a volume's dnodes fails zfs get and zfs list"
log_onexit cleanup

log_must zpool create -f $TESTPOOL $DISK
log_must zfs create -o volmode=none -V 64m $VOL
sync_pool $TESTPOOL
typeset objset=$(get_prop objsetid $VOL)

log_must zpool export $TESTPOOL
log_must save_tunable DBUF_CACHE_MAX_BYTES
log_must save_tunable DBUF_METADATA_CACHE_MAX_BYTES
log_must set_tunable64 DBUF_CACHE_MAX_BYTES 0
log_must set_tunable64 DBUF_METADATA_CACHE_MAX_BYTES 0
log_must zpool import -N $TESTPOOL
log_must zinject -b $(printf "%x:0:0:0" $objset) -e checksum $TESTPOOL
log_must zinject -a

log_mustnot zfs get volsize $VOL
# zfs list reports the error but still exits 0.  List volsize too: a list of
# only the names does not read the volume's dnodes.
log_mustnot eval "zfs list -rH -o name,volsize $TESTPOOL | grep -qw ^$VOL"

log_must zinject -c all
log_must zfs get volsize $VOL
log_must eval "zfs list -rH -o name,volsize $TESTPOOL | grep -qw ^$VOL"

log_pass "A read error on a volume's dnodes fails zfs get and zfs list"
