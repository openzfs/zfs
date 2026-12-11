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
# Copyright 2007 Sun Microsystems, Inc.  All rights reserved.
# Use is subject to license terms.
#

#
# Copyright (c) 2012, 2016 by Delphix. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zpool_clear/zpool_clear.cfg

#
# DESCRIPTION:
# Verify 'zpool clear' can clear pool errors.
#
# STRATEGY:
# 1. Create various configuration pools, and one with a cache device
# 2. Make errors to pool
# 3. Use zpool clear to clear errors
# 4. Verify the errors has been cleared.
#

verify_runnable "global"

function cleanup
{
	zinject -c all
        poolexists $TESTPOOL1 && \
                log_must zpool destroy -f $TESTPOOL1

	log_must rm -f $fbase.{0..2}
}


log_assert "Verify 'zpool clear' can clear errors of a storage pool."
log_onexit cleanup

#make raw files to create various configuration pools
fbase=$TEST_BASE_DIR/file
log_must truncate -s $FILESIZE $fbase.{0..2}
set -A poolconf "mirror $fbase.0 $fbase.1 $fbase.2" \
                "raidz1 $fbase.0 $fbase.1 $fbase.2" \
                "raidz2 $fbase.0 $fbase.1 $fbase.2"

function do_testing #<clear type> <vdev_number> <vdevs>
{
	typeset FS=$TESTPOOL1/fs
	typeset file=/$FS/f
	typeset type=$1
	shift
	typeset i=$1
	shift
	typeset vdev="$@"

	log_must zpool create -f -O compression=off -O secondarycache=all \
	    $TESTPOOL1 $vdev
	log_must zfs create $FS

	# Write until the injected errors show on the vdev
	log_must zinject -d $fbase.$i -e io -T write -f 100 $TESTPOOL1
	typeset -i errors=0
	typeset -i deadline=$((SECONDS + 60))
	while (( errors == 0 && SECONDS < deadline )); do
		dd if=/dev/zero of=$file bs=1M count=1 conv=sync &>/dev/null
		errors=$(get_vdev_prop write_errors $TESTPOOL1 $fbase.$i)
	done
	log_must zinject -c all
	log_must test $errors -gt 0
	sync_pool $TESTPOOL1

	typeset dev=""
	if [ "$type" = "device" ]; then
		dev=$fbase.$i
	fi

	log_must zpool clear $TESTPOOL1 $dev

	errors=$(get_vdev_prop write_errors $TESTPOOL1 $fbase.$i)
	log_must test $errors -eq 0

	log_must zpool destroy $TESTPOOL1
}

# Check that we can clear errors on cache devices
do_testing "device" 1 "$fbase.0 cache $fbase.1"
do_testing "pool" 1 "$fbase.0 cache $fbase.1"

# Pick a random vdev to corrupt
rand=$((RANDOM % 3))
log_note "'zpool clear' clears leaf-device error."
for devconf in "${poolconf[@]}"; do
	do_testing "device" $rand $devconf
done
log_note "'zpool clear' clears top-level pool error."
for devconf in "${poolconf[@]}"; do
	do_testing "pool" $rand $devconf
done

log_pass "'zpool clear' clears pool errors as expected."
