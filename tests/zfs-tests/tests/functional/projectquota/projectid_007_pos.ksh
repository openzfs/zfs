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
#	Symlinks have no project ID, and can be renamed within a project
#	directory.
#
# STRATEGY:
#	1. In a directory with a project ID and the inherit flag, create and
#	   replace symlinks.  They don't count toward the project's objects.
#	2. Reach the project's object quota.  A new file is refused, a new
#	   symlink isn't.
#	3. Rename and hard link a symlink into another directory with the same
#	   project ID.  Both fail with EXDEV, and mv copies it.
#	4. Rename a symlink that is already on disk within the directory, while
#	   no txg syncs by itself.  Versions before 2.4.5 can't replay that
#	   from the log, so it has to be on disk when the rename returns.  A
#	   file, a symlink that was just created, and sync=disabled don't need
#	   that.
#	5. The same for a symlink whose own txg is still syncing during the
#	   rename, and for one that was received from a pool with higher txgs.
#

verify_runnable "global"

RPOOL=$TESTPOOL.recv
RDIR=$TEST_BASE_DIR/dir.projectid_007_pos.$$

function cleanup
{
	log_must zinject -c all
	poolexists $RPOOL && destroy_pool $RPOOL
	rm -rf $RDIR
	log_must restore_tunable TXG_TIMEOUT
	log_must zfs set sync=standard $QFS
	log_must zfs set projectobjquota@$PRJID1=none $QFS
	log_must rm -rf $PRJDIR
}

function objused
{
	sync_pool $TESTPOOL > /dev/null
	get_prop projectobjused@$PRJID1 $QFS
}

# rename(2) or link(2) without mv's or ln's fallbacks.  Print the error.
function syscall # rename|link old new
{
	python3 -c '
import errno, os, sys
f, old, new = sys.argv[1:]
try:
    if f == "rename":
        os.rename(old, new)
    else:
        os.link(old, new, follow_symlinks=False)
except OSError as e:
    print(errno.errorcode[e.errno])
' "$@"
}

function on_disk # directory name [file-system]
{
	zdb -dddd ${3:-$QFS} $(get_objnum $1) | grep -q "^[[:space:]]*$2 = "
}

log_onexit cleanup
log_assert "Symlinks have no project ID, and can be renamed in a project"

log_must save_tunable TXG_TIMEOUT
log_must mkdir $PRJDIR $PRJDIR/a $PRJDIR/b
log_must zfs project -p $PRJID1 -s $PRJDIR/a
log_must zfs project -p $PRJID1 -s $PRJDIR/b

typeset -i before=$(objused)
log_must ln -s target $PRJDIR/a/link
log_must ln -s target $PRJDIR/a/link2
log_must ln -sfn other $PRJDIR/a/link2
log_must eval "[[ $(readlink $PRJDIR/a/link2) == other ]]"
typeset -i after=$(objused)
((after == before)) ||
    log_fail "symlinks changed the project's objects: $before, $after"
log_must touch $PRJDIR/a/file
after=$(objused)
((after == before + 1)) ||
    log_fail "a file didn't add one object: $before, $after"

log_must zfs set projectobjquota@$PRJID1=$after $QFS
log_must sync_pool $TESTPOOL
log_mustnot touch $PRJDIR/a/file2
log_must ln -s target $PRJDIR/a/link3
log_must zfs set projectobjquota@$PRJID1=none $QFS

typeset err
for f in rename link; do
	err=$(syscall $f $PRJDIR/a/link $PRJDIR/b/link)
	[[ $err == EXDEV ]] || log_fail "$f to another directory: \"$err\""
done
log_must mv $PRJDIR/a/link3 $PRJDIR/b/link3
log_must eval "[[ $(readlink $PRJDIR/b/link3) == target ]]"

#
# No txg syncs by itself from here on, which the file and the new symlink
# show: their renames aren't on disk yet.
#
log_must set_tunable32 TXG_TIMEOUT 600
log_must sync_pool $TESTPOOL true
for f in file link; do
	log_must on_disk $PRJDIR/a $f
done

log_must eval "[[ -z \"$(syscall rename $PRJDIR/a/file $PRJDIR/a/file.old)\" ]]"
log_mustnot on_disk $PRJDIR/a file.old
log_must ln -s target $PRJDIR/a/new
log_must eval "[[ -z \"$(syscall rename $PRJDIR/a/new $PRJDIR/a/new.old)\" ]]"
log_mustnot on_disk $PRJDIR/a new.old

log_must eval "[[ -z \"$(syscall rename $PRJDIR/a/link $PRJDIR/a/link.old)\" ]]"
log_must on_disk $PRJDIR/a link.old

#
# The rename gets into the txg after the one that is syncing.  Setting a
# property syncs just that one, while "zpool sync" would also sync the next.
#
log_must ln -s target $PRJDIR/a/straddle
log_must zinject -d ${DISKS%% *} -D 300:1 $TESTPOOL
zfs set test:projectid_007=straddle $QFS &
sleep 0.5
log_must eval "[[ -z \"$(syscall rename $PRJDIR/a/straddle $PRJDIR/a/straddle.old)\" ]]"
wait
log_must zinject -c all
log_must on_disk $PRJDIR/a straddle.old

for i in {1..50}; do
	zpool sync -f $TESTPOOL
done
log_must ln -s target $PRJDIR/a/received
log_must zfs snapshot $QFS@projectid_007
log_must mkdir -p $RDIR
log_must truncate -s $MINVDEVSIZE $RDIR/vdev
log_must zpool create -O mountpoint=$RDIR/mnt $RPOOL $RDIR/vdev
log_must eval "zfs send $QFS@projectid_007 | zfs receive $RPOOL/fs"
log_must zfs destroy $QFS@projectid_007
typeset rdir=$RDIR/mnt/fs/${PRJDIR##*/}/a
log_must sync_pool $RPOOL true
log_must on_disk $rdir received $RPOOL/fs
log_must eval "[[ -z \"$(syscall rename $rdir/received $rdir/received.old)\" ]]"
log_must on_disk $rdir received.old $RPOOL/fs

log_must zfs set sync=disabled $QFS
log_must sync_pool $TESTPOOL true
log_must eval "[[ -z \"$(syscall rename $PRJDIR/a/link.old $PRJDIR/a/link)\" ]]"
log_mustnot on_disk $PRJDIR/a link

log_pass "Symlinks have no project ID, and can be renamed in a project"
