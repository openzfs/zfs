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
. $STF_SUITE/tests/functional/cli_root/zpool_initialize/zpool_initialize.kshlib

#
# DESCRIPTION:
#	'zpool initialize <pool>' initializes every leaf vdev when
#	ZPOOL_VDEV_NAME_FOLLOW_LINKS is set and the vdevs were added by
#	symbolic links.
#
# STRATEGY:
#	1. Create a mirror pool of two files, named by symbolic links.
#	2. Run 'zpool initialize -w <pool>' with ZPOOL_VDEV_NAME_FOLLOW_LINKS
#	   set.
#	3. Verify that both vdevs were initialized.
#

verify_runnable "global"

VDEV_DIR=$TEST_BASE_DIR/zpool_initialize_follow_links

function cleanup
{
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
	log_must rm -rf $VDEV_DIR
}
log_onexit cleanup

log_assert "'zpool initialize <pool>' works with" \
    "ZPOOL_VDEV_NAME_FOLLOW_LINKS set"

log_must mkdir -p $VDEV_DIR
for i in 1 2; do
	log_must truncate -s $MINVDEVSIZE $VDEV_DIR/file$i
	log_must ln -s file$i $VDEV_DIR/link$i
done
log_must zpool create -f $TESTPOOL mirror $VDEV_DIR/link1 $VDEV_DIR/link2

log_must env ZPOOL_VDEV_NAME_FOLLOW_LINKS=1 zpool initialize -w $TESTPOOL

for i in 1 2; do
	progress="$(initialize_progress $TESTPOOL $VDEV_DIR/link$i)"
	[[ "$progress" == "100" ]] || \
	    log_fail "$VDEV_DIR/link$i was not initialized: '$progress'"
done

log_pass "'zpool initialize <pool>' works with" \
    "ZPOOL_VDEV_NAME_FOLLOW_LINKS set"
