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

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
# When a device of a pool being imported is smaller than the minimum
# device size (for example a disk that isn't fully there yet at boot, or
# another disk that has its path now), the kernel fails the import with
# EOVERFLOW.  'zpool import' must report that as an error and go on with
# the other pools, not abort with "internal error: Value too large for
# defined data type" (openzfs/zfs#18388).
#
# STRATEGY:
# 1. Create three pools on file vdevs with one cache file, each in its own
#    directory, save the cache file and export the pools.
# 2. Move the second pool's file away and put one below SPA_MINDEVSIZE in
#    its place.
# 3. 'zpool import -c CACHEFILE POOL' must fail with exit status 1 and say
#    that a device is too small.
# 4. 'zpool import -c CACHEFILE -aN' must do the same, and import the other
#    two pools.
# 5. If the second pool's own file is in its directory with another name,
#    'zpool import -c CACHEFILE -aN' must import all three.
#

verify_runnable "global"

typeset dir=$TEST_BASE_DIR/import_device_too_small
typeset pools="too_small1 too_small2 too_small3"
typeset small=too_small2

function cleanup
{
	typeset pool

	for pool in $pools; do
		poolexists $pool && destroy_pool $pool
	done
	rm -rf $dir
}

function check_import # expected exit status, arguments
{
	typeset expected=$1 out rc
	shift

	# A zpool that calls abort() may also never end.
	out=$(timeout -k 5 60 zpool import -c $dir/saved.cache "$@" 2>&1)
	rc=$?
	log_note "zpool import -c saved.cache $*: rc=$rc: $out"
	(( rc == expected )) || \
	    log_fail "zpool import $* exited $rc instead of $expected: $out"
	[[ "$out" == *"internal error"* ]] && \
	    log_fail "zpool import $* reported an internal error: $out"
	[[ "$out" == *"cannot import '$small'"* ]] || \
	    log_fail "zpool import $* doesn't name $small"
	[[ "$out" == *"less than the minimum size"* ]] || \
	    log_fail "zpool import $* doesn't say the device is too small"
}

log_onexit cleanup

log_assert "zpool import reports a device below the minimum size"

for pool in $pools; do
	log_must mkdir -p $dir/$pool
	log_must truncate -s $MINVDEVSIZE $dir/$pool/vdev
	log_must zpool create -o cachefile=$dir/pool.cache $pool \
	    $dir/$pool/vdev
done
log_must cp $dir/pool.cache $dir/saved.cache
for pool in $pools; do
	log_must zpool export $pool
done
log_must mv $dir/$small/vdev $dir/away
log_must truncate -s $(($SPA_MINDEVSIZE / 2)) $dir/$small/vdev

check_import 1 -N $small
for pool in $pools; do
	log_mustnot poolexists $pool
done

check_import 1 -aN
log_mustnot poolexists $small
for pool in too_small1 too_small3; do
	log_must poolexists $pool
	log_must test "$(get_pool_prop health $pool)" = "ONLINE"
	log_must zpool export $pool
done

log_must mv $dir/away $dir/$small/renamed
check_import 0 -aN
for pool in $pools; do
	log_must poolexists $pool
	log_must test "$(get_pool_prop health $pool)" = "ONLINE"
done

log_pass "zpool import reports a device below the minimum size"
