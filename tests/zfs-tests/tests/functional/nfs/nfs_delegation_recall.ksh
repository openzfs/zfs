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
# Copyright (c) 2026 by Will Rouesnel. All rights reserved.
#

. $STF_SUITE/tests/functional/nfs/nfs.kshlib

#
# DESCRIPTION:
#	An NFS client that has a delegation for a file reads the new contents
#	after "zfs rollback" and "zfs receive -F".  What a client with a write
#	delegation hasn't sent yet isn't lost by a receive without -F.
#
# STRATEGY:
#	1. Mount a file system over NFS from this host, and read files until
#	   the server has given a delegation for each.  It gives none in its
#	   first 90 seconds.
#	2. Replace the files with a rollback and with a forced receive.
#	3. The client has the same contents as the server.
#	4. Open files for writing, which gives write delegations, if the
#	   kernel has them, and receive without -F.  The delegations are
#	   recalled.  If the client has written nothing, the receive works.
#	5. If the client has data that it hasn't sent, the kernels differ: some
#	   send a SETATTR before they give the delegation back, and then the
#	   receive is refused, else it works.  A third file system
#	   shows which it has to be: its delegation is recalled by a read.
#	   What the client wrote is on the server in the end, both times.
#

verify_runnable "global"

POOL=$TESTPOOL.nfsdeleg
DIR=$TEST_BASE_DIR/dir.nfs_delegation_recall.$$
MNT=$TEST_BASE_DIR/mnt.nfs_delegation_recall.$$
STATES="/proc/fs/nfsd/clients/*/states"
WRITEBACK=/proc/sys/vm/dirty_writeback_centisecs
writeback=$(<$WRITEBACK)

function cleanup
{
	typeset fs
	stop_holder
	echo $writeback > $WRITEBACK
	for fs in roll dst control unsent open; do
		mount | grep -q " $MNT/$fs " && umount -f $MNT/$fs
	done
	if poolexists $POOL; then
		nfsd_stop
		destroy_pool $POOL
		nfsd_start
	fi
	nfs_mountd_stop
	rm -rf $DIR $MNT
}

# Open the files for writing, and write to those on control and unsent.
# The shell can't do that: the client sends what was written when a process
# closes the file, and each command that the shell starts closes its copy.
function start_holder
{
	typeset -i i
	python3 -c "
import os, sys, time
files = [open(name, 'r+b', buffering=0) for name in sys.argv[2:]]
for f in files[:2]:
    f.write(b'version 4\n')
open(sys.argv[1] + '/ready', 'w').close()
while not os.path.exists(sys.argv[1] + '/stop'):
    time.sleep(0.1)
" $DIR $MNT/control/$FILE $MNT/unsent/$FILE $MNT/open/$FILE &
	holder=$!
	for ((i = 0; i < 300; i++)); do
		[[ -e $DIR/ready ]] && return 0
		sleep 0.1
	done
	return 1
}

function stop_holder
{
	typeset pid=$holder
	[[ -n $pid ]] || return 0
	holder=
	touch $DIR/stop
	wait $pid
}

# The number of delegations that the server has given for the test's files
function delegations
{
	cat $STATES 2> /dev/null | grep "type: deleg" | \
	    grep -c "$TESTPOOL.nfsdeleg.file"
}

function write_delegations
{
	cat $STATES 2> /dev/null | grep "type: deleg, access: r*w" | \
	    grep -c "$TESTPOOL.nfsdeleg.file"
}

log_assert "NFS delegations are recalled before a rollback or a receive"
log_onexit cleanup

[[ -e $NFSD_THREADS && $(<$NFSD_THREADS) -gt 0 ]] ||
    log_unsupported "The NFS server isn't running"
[[ -d /proc/fs/nfsd/clients ]] ||
    log_unsupported "The NFS server doesn't show its delegations"

log_must mkdir -p $DIR $MNT/roll $MNT/dst
log_must mkdir -p $MNT/control $MNT/unsent $MNT/open
log_must truncate -s $MINVDEVSIZE $DIR/vdev
log_must zpool create -f -O mountpoint=/$POOL -O atime=off \
    -O sharenfs=rw,no_root_squash,crossmnt $POOL $DIR/vdev
nfs_mountd_start
FILE=$TESTPOOL.nfsdeleg.file

log_must zfs create $POOL/roll
log_must zfs create $POOL/src
log_must eval "echo version 1 > /$POOL/roll/$FILE"
log_must eval "echo version 1 > /$POOL/src/$FILE"
log_must zfs snapshot $POOL/roll@1
log_must zfs snapshot $POOL/src@1
log_must eval "zfs send $POOL/src@1 | zfs receive $POOL/dst"
log_must eval "echo version 2 > /$POOL/roll/$FILE"
log_must eval "echo version 2 > /$POOL/dst/$FILE"

for fs in roll dst; do
	log_must mount -t nfs -o vers=4.2 127.0.0.1:/$POOL/$fs $MNT/$fs
done
for ((i = 0; i < 150; i++)); do
	for fs in roll dst; do
		[[ $(<$MNT/$fs/$FILE) == "version 2" ]] ||
		    log_fail "the client can't read $fs"
	done
	(($(delegations) == 2)) && break
	sleep 1
done
log_note "$(delegations) delegations after $i s"
(($(delegations) == 2)) || log_unsupported "The server gives no delegations"

log_must zfs rollback $POOL/roll@1
log_must eval "echo version 3 > /$POOL/src/$FILE"
log_must zfs snapshot $POOL/src@2
log_must eval "zfs send -i @1 $POOL/src@2 > $DIR/stream"
log_must eval "zfs receive -F $POOL/dst < $DIR/stream"

for fs in roll dst; do
	server=$(</$POOL/$fs/$FILE)
	client=$(<$MNT/$fs/$FILE)
	log_note "$fs: the server has '$server', the client '$client'"
	[[ $server != "version 2" ]] || log_fail "$fs wasn't replaced"
	[[ $server == $client ]] || log_fail "the client has old contents"
done

for fs in control unsent open; do
	log_must eval "zfs send $POOL/src@1 | zfs receive $POOL/$fs"
	log_must mount -t nfs -o vers=4.2 127.0.0.1:/$POOL/$fs $MNT/$fs
done
# Without this the client sends its data after 5 seconds, by itself.
log_must eval "echo 360000 > $WRITEBACK"
# Nothing on the server may open the files from here on, that recalls the
# delegations.
start_holder || log_fail "the client can't open the files for writing"
log_note "$(write_delegations) write delegations"
if (($(write_delegations) == 3)); then
	sync_pool $POOL
	for fs in control unsent open; do
		[[ $(get_prop written $POOL/$fs) == 0 ]] ||
		    log_fail "$fs was changed before the receive"
	done

	server=$(</$POOL/control/$FILE)
	sync_pool $POOL
	written=$(get_prop written $POOL/control)
	log_note "control: $(write_delegations) write delegations are left," \
	    "the server has '$server', written $written"
	(($(write_delegations) == 2)) || log_fail "no delegation was given back"
	[[ $server == "version 1" ]] || log_fail "the client sent its data"
	expected=works
	((written > 0)) && expected=refused

	result=works
	zfs receive $POOL/unsent < $DIR/stream 2> $DIR/err || result=refused
	log_note "unsent: the receive $result: $(<$DIR/err)"
	[[ $result == $expected ]] ||
	    log_fail "the receive $result, expected: $expected"
	if [[ $result == refused ]]; then
		log_must grep "has been modified" $DIR/err
	else
		log_must zfs list $POOL/unsent@2
	fi
	log_must eval "zfs receive $POOL/open < $DIR/stream"
	(($(write_delegations) == 0)) ||
	    log_fail "the delegations weren't recalled"
	stop_holder || log_fail "the client can't close the files"

	server=$(</$POOL/unsent/$FILE)
	client=$(<$MNT/unsent/$FILE)
	[[ $server == "version 4" && $client == "version 4" ]] ||
	    log_fail "unsent: the server has '$server', the client '$client'"
	server=$(</$POOL/open/$FILE)
	client=$(<$MNT/open/$FILE)
	[[ $server == "version 3" && $client == "version 3" ]] ||
	    log_fail "open: the server has '$server', the client '$client'"
else
	log_note "The server gives no write delegations, not tested"
fi

log_pass "NFS delegations are recalled before a rollback or a receive"
