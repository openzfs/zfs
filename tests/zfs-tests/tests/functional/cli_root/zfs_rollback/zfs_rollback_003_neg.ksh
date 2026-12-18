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
# Copyright 2008 Sun Microsystems, Inc.  All rights reserved.
# Use is subject to license terms.
#

#
# Copyright (c) 2016 by Delphix. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zfs_rollback/zfs_rollback_common.kshlib

#
# DESCRIPTION:
#	Separately verify 'zfs rollback ''|-f|-r|-rf|-R|-rR will fail in
#	different conditions.
#
# STRATEGY:
#	1. Create pool and file system
#	2. Create 'snap' and 'snap1' of this file system.
#	3. Run 'zfs rollback ""|-f <snap>' and it should fail.
#	4. Create 'clone1' based on 'snap1'.
#	5. Run 'zfs rollback -r|-rf <snap>' and it should fail.
#	6. Destroy 'clone1', hold 'snap1', create 'snap2' and a bookmark
#	   of it.
#	7. Run 'zfs rollback -r|-R <snap>'. It should fail, and it should
#	   destroy neither 'snap2' nor the bookmark.
#	8. Create 'clone2' based on 'snap2'.
#	9. Run 'zfs rollback -R <snap>'. It should fail, and it should
#	   destroy neither 'clone2' nor 'snap2'.
#	10. Release 'snap1' and make the mount point of 'clone2' busy.
#	11. Run 'zfs rollback -R <snap>'. It should fail, and it should
#	    destroy none of 'clone2', 'snap1' and 'snap2'.
#	12. Leave the mount point and run 'zfs rollback -R <snap>'. It should
#	    succeed, and destroy all of them and the bookmark.
#

verify_runnable "both"

function cleanup
{
	pkill ${DD##*/}
	cd /
	zfs release zfstest $FSSNAP1 2>/dev/null
	bkmarkexists $FS#$TESTBKMARK && log_must zfs destroy $FS#$TESTBKMARK
	for snap in $FSSNAP0 $FSSNAP1 $FSSNAP2; do
		snapexists $snap && destroy_dataset $snap -Rf
	done
}

log_assert "Separately verify 'zfs rollback ''|-f|-r|-rf will fail in " \
	"different conditions."
log_onexit cleanup

# Create snapshot1 and snapshot2 for this file system.
#
create_snapshot $TESTPOOL/$TESTFS $TESTSNAP
create_snapshot $TESTPOOL/$TESTFS $TESTSNAP1

# Run 'zfs rollback ""|-f <snap>' and it should fail.
#
log_mustnot zfs rollback $TESTPOOL/$TESTFS@$TESTSNAP
log_mustnot zfs rollback -f $TESTPOOL/$TESTFS@$TESTSNAP

# Create 'clone1' based on 'snap1'.
#
create_clone $TESTPOOL/$TESTFS@$TESTSNAP1 $TESTPOOL/$TESTCLONE1

# Run 'zfs rollback -r|-rf <snap>' and it should fail.
#
log_mustnot zfs rollback -r $TESTPOOL/$TESTFS@$TESTSNAP
log_mustnot zfs rollback -rf $TESTPOOL/$TESTFS@$TESTSNAP

# Destroy 'clone1', hold 'snap1', create 'snap2' and a bookmark of it.
#
destroy_dataset $TESTPOOL/$TESTCLONE1
log_must zfs hold zfstest $TESTPOOL/$TESTFS@$TESTSNAP1
create_snapshot $TESTPOOL/$TESTFS $TESTSNAP2
log_must zfs bookmark $TESTPOOL/$TESTFS@$TESTSNAP2 \
    $TESTPOOL/$TESTFS#$TESTBKMARK

# Run 'zfs rollback -r|-R <snap>'. 'snap1' can't be destroyed, so it should
# fail, and it should destroy neither 'snap2' nor the bookmark.
#
for opt in "-r" "-R"; do
	log_mustnot zfs rollback $opt $TESTPOOL/$TESTFS@$TESTSNAP
	log_must snapexists $TESTPOOL/$TESTFS@$TESTSNAP2
	log_must bkmarkexists $TESTPOOL/$TESTFS#$TESTBKMARK
done

# Create 'clone2' based on 'snap2'.
#
create_clone $TESTPOOL/$TESTFS@$TESTSNAP2 $TESTPOOL/$TESTCLONE2

# Run 'zfs rollback -R <snap>'. 'snap1' still can't be destroyed, so it
# should fail, and it should destroy neither 'clone2' nor 'snap2'.
#
log_mustnot zfs rollback -R $TESTPOOL/$TESTFS@$TESTSNAP
log_must datasetexists $TESTPOOL/$TESTCLONE2
log_must snapexists $TESTPOOL/$TESTFS@$TESTSNAP2

# Release 'snap1' and make the mount point of 'clone2' busy.
#
log_must zfs release zfstest $TESTPOOL/$TESTFS@$TESTSNAP1
log_must cd $(get_prop mountpoint $TESTPOOL/$TESTCLONE2)

# Run 'zfs rollback -R <snap>'. 'clone2' can't be unmounted, so it should
# fail, and it should destroy none of 'clone2', 'snap1' and 'snap2'.
#
log_mustnot zfs rollback -R $TESTPOOL/$TESTFS@$TESTSNAP
log_must cd /
log_must datasetexists $TESTPOOL/$TESTCLONE2
log_must snapexists $TESTPOOL/$TESTFS@$TESTSNAP1
log_must snapexists $TESTPOOL/$TESTFS@$TESTSNAP2

# Nothing is held or busy now, so 'zfs rollback -R <snap>' should succeed,
# and destroy 'clone2', 'snap1', 'snap2' and the bookmark.
#
log_must zfs rollback -R $TESTPOOL/$TESTFS@$TESTSNAP
log_mustnot datasetexists $TESTPOOL/$TESTCLONE2
log_mustnot snapexists $TESTPOOL/$TESTFS@$TESTSNAP1
log_mustnot snapexists $TESTPOOL/$TESTFS@$TESTSNAP2
log_mustnot bkmarkexists $TESTPOOL/$TESTFS#$TESTBKMARK

log_pass "zfs rollback ''|-f|-r|-rf will fail in different conditions " \
	"passed."
