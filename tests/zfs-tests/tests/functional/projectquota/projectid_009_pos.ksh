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

. $STF_SUITE/tests/functional/projectquota/projectquota_common.kshlib

#
# DESCRIPTION:
#	An intent log written by OpenZFS 2.4.5 is replayed completely when it
#	contains symlinks that moved between directories of a project.
#
#	2.4.5 gave symlinks a project ID and allowed this.  If the replay of
#	such a record fails, everything that was logged after it is lost.
#
# STRATEGY:
#	1. Import a pool that 2.4.5 left behind as after a crash.  A file
#	   "before" is on disk.  In the log are: a symlink created in
#	   directory a and renamed into a2, another one created in a and hard
#	   linked into a2, and a file "after", written and fsynced.  a and a2
#	   have project ID 1001 and the inherit flag.
#	2. Check that all of it is there, with the right contents.
#

verify_runnable "global"

POOL=projlog
DIR=$TEST_BASE_DIR/dir.projectid_009_pos.$$
IMG=$STF_SUITE/tests/functional/projectquota/projectid_symlink_log.dat.bz2
MNT=/$POOL.$$

function cleanup
{
	poolexists $POOL && destroy_pool $POOL
	rm -rf $DIR
}

log_onexit cleanup
log_assert "A log from 2.4.5 with symlinks moved in a project is replayed"

log_must mkdir -p $DIR
log_must eval "bzcat $IMG > $DIR/projectid_symlink_log.dat"
log_must zpool import -f -d $DIR -o cachefile=none -N $POOL
log_must zfs set mountpoint=$MNT $POOL
ismounted $POOL || log_must zfs mount $POOL

log_must eval "[[ $(cat $MNT/before) == first ]]"
log_mustnot test -L $MNT/a/moved
for link in a2/moved a/linked a2/linked; do
	log_must eval "[[ $(readlink $MNT/$link) == t ]]"
done
log_must eval "[[ $(cat $MNT/after) == last ]]"

log_pass "A log from 2.4.5 with symlinks moved in a project is replayed"
