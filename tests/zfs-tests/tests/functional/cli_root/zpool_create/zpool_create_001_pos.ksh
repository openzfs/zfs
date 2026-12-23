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
# Copyright 2009 Sun Microsystems, Inc.  All rights reserved.
# Use is subject to license terms.
#

#
# Copyright (c) 2012, 2015 by Delphix. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zpool_create/zpool_create.shlib

#
# DESCRIPTION:
# 'zpool create <pool> <vspec> ...' can successfully create a
# new pool with a name in ZFS namespace.
#
# STRATEGY:
# 1. Create storage pools with a name in ZFS namespace with different
# vdev specs.
# 2. Verify the pool created successfully
#

verify_runnable "global"

function cleanup
{
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	delete_sparse_files
}

log_assert "'zpool create <pool> <vspec> ...' can successfully create" \
	"a new pool with a name in ZFS namespace."

log_onexit cleanup

create_sparse_files "disk" 5 $MINVDEVSIZE2

pooldevs="${DISK0} \
	\"${DISK0} ${DISK1}\" \
	\"${DISK0} ${DISK1} ${DISK2}\" \
	\"$disk0 $disk1\""
mirrordevs="\"${DISK0} ${DISK1}\" \
	$raidzdevs \
	\"$disk0 $disk1\""
anyraiddevs="\"$disk0 $disk1 $disk2 $disk3 $disk4\""
raidzdevs="\"${DISK0} ${DISK1} ${DISK2}\""
draiddevs="\"${DISK0} ${DISK1} ${DISK2}\""

create_pool_test "$TESTPOOL" "" "$pooldevs"
create_pool_test "$TESTPOOL" "mirror" "$mirrordevs"
create_pool_test "$TESTPOOL" "raidz" "$raidzdevs"
create_pool_test "$TESTPOOL" "raidz1" "$raidzdevs"
create_pool_test "$TESTPOOL" "anymirror" "$anyraiddevs"
create_pool_test "$TESTPOOL" "anymirror0" "$anyraiddevs"
create_pool_test "$TESTPOOL" "anymirror1" "$anyraiddevs"
create_pool_test "$TESTPOOL" "anymirror2" "$anyraiddevs"
create_pool_test "$TESTPOOL" "anymirror3" "$anyraiddevs"
create_pool_test "$TESTPOOL" "anymirror4" "$anyraiddevs"
create_pool_test "$TESTPOOL" "draid" "$draiddevs"

# An explicit relative path and a device short name can name different files.
export ZPOOL_IMPORT_PATH="$TESTDIR/sparse_files"
log_must mkdir "$ZPOOL_IMPORT_PATH/local"
log_must cd "$ZPOOL_IMPORT_PATH/local"
log_must truncate -s $MINVDEVSIZE2 disk.3

log_mustnot zpool create -n $TESTPOOL ./disk.4
log_must zpool create -O mountpoint=none $TESTPOOL mirror ./disk.3 disk.3
log_must zdb -l "$PWD/disk.3"
log_must zdb -l "$disk3"

log_pass "'zpool create <pool> <vspec> ...' success."
