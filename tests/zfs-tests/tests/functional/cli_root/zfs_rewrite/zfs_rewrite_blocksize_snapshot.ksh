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

# DESCRIPTION:
#	Verify that snapshots taken while zfs rewrite -b runs can be the
#	source of incremental streams.  A raw receive frees a file whose
#	block size changes, so a raw incremental from a snapshot taken during
#	the copy would lack the blocks copied before it: in an encrypted
#	dataset, the rewrite fails with EBUSY instead.
#
# STRATEGY:
#	1. In an encrypted and in an unencrypted dataset, write a file at a
#	   16k record size, snapshot it, and send the snapshot to a replica,
#	   raw for the encrypted one.
#	2. Rewrite each file with -b 1M while snapshots are taken in a loop.
#	3. Verify the rewrite succeeded in the unencrypted dataset, and
#	   succeeded or failed with EBUSY in the encrypted one.
#	4. Send all the snapshots to the replicas, raw for the encrypted one,
#	   and verify the files read back the same.

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"

typeset enc=$TESTPOOL/$TESTFS1
typeset plain=$TESTPOOL/$TESTFS2
typeset enc_repl=$TESTPOOL/$TESTFS3
typeset plain_repl=$TESTPOOL/$TESTFS3-plain
typeset keyfile=$TEST_BASE_DIR/rewrite_bs_snap.key
typeset stop=$TEST_BASE_DIR/rewrite_bs_snap.stop
typeset errfile=$TEST_BASE_DIR/rewrite_bs_snap.err
typeset loop_pid=""

function cleanup
{
	touch $stop
	[ -n "$loop_pid" ] && wait $loop_pid
	for ds in $enc_repl $plain_repl $enc $plain; do
		datasetexists $ds && destroy_dataset $ds -r
	done
	rm -f $keyfile $stop $errfile
}

function snapshot_loop # dataset
{
	typeset -i i=0

	while [ ! -e $stop ] && [ $i -lt 200 ]; do
		zfs snapshot $1@s$i || return 1
		i=$((i + 1))
	done
}

# Rewrite a file with -b 1M while snapshots of its dataset are taken; the
# exit status is that of zfs rewrite.
function rewrite_during_snapshots # dataset file
{
	typeset -i rc

	rm -f $stop
	snapshot_loop $1 &
	loop_pid=$!
	zfs rewrite -b 1M $2 2>$errfile
	rc=$?
	touch $stop
	wait $loop_pid
	loop_pid=""
	log_note "zfs rewrite exited $rc after $(zfs list -H -t snapshot \
	    -o name $1 | wc -l) snapshots: $(cat $errfile)"
	return $rc
}

log_assert "Snapshots taken during zfs rewrite -b can be the source of" \
    "incremental streams"
log_onexit cleanup

log_must eval "echo password > $keyfile"
log_must zfs create -o encryption=on -o keyformat=passphrase \
    -o keylocation=file://$keyfile -o recordsize=16k -o compression=off $enc
log_must zfs create -o recordsize=16k -o compression=off $plain
typeset enc_file=$(get_prop mountpoint $enc)/file
typeset plain_file=$(get_prop mountpoint $plain)/file
log_must dd if=/dev/urandom of=$enc_file bs=1M count=32
log_must dd if=/dev/urandom of=$plain_file bs=1M count=32
sync_pool $TESTPOOL
log_must zfs snapshot $enc@base $plain@base
log_must eval "zfs send -w $enc@base | zfs receive $enc_repl"
log_must eval "zfs send -L $plain@base | zfs receive $plain_repl"

# Without encryption no snapshot can make the receive lose data.
log_must rewrite_during_snapshots $plain $plain_file
log_must [ "$(stat -c %o $plain_file)" = "1048576" ]

if rewrite_during_snapshots $enc $enc_file; then
	log_must [ "$(stat -c %o $enc_file)" = "1048576" ]
else
	# The wording of strerror(EBUSY) depends on the C library.
	log_must grep -q "busy" $errfile
	log_must [ "$(stat -c %o $enc_file)" = "16384" ]
fi

log_must zfs snapshot $enc@last $plain@last
log_must eval "zfs send -w -I @base $enc@last | zfs receive -F $enc_repl"
log_must eval "zfs send -L -I @base $plain@last | zfs receive -F $plain_repl"
log_must zfs load-key -L file://$keyfile $enc_repl
log_must zfs mount $enc_repl
log_must cmp $enc_file $(get_prop mountpoint $enc_repl)/file
log_must cmp $plain_file $(get_prop mountpoint $plain_repl)/file

log_pass "Snapshots taken during zfs rewrite -b can be the source of" \
    "incremental streams"
