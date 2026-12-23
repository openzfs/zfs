#!/bin/ksh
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

. $STF_SUITE/tests/functional/redacted_send/redacted.kshlib

#
# Description:
# Verify that a redaction which doesn't finish leaves a redaction list that
# isn't marked as complete: a redacted send with its bookmark fails, and
# running the same zfs redact again finishes the list.
#
# Strategy:
# 1. Create a filesystem with 2000 one-block files, and a clone which
#    rewrites them all and then removes the files whose dnodes are in eight
#    blocks of dnodes.  Redact it, and keep the list for comparison.
# 2. Inject a read error into the block of dnodes of the filesystem's
#    snapshot that holds one of the removed files, and run zfs redact.  It
#    must fail and leave an incomplete bookmark, which a redacted send must
#    refuse.  Clear the error and run the same zfs redact: it must resume
#    among the freed blocks of dnodes and finish with the same list.
# 3. Do the same with a read error in the block of dnodes of the clone's
#    snapshot that holds a file which was rewritten.
# 4. Delay the pool's reads, start zfs redact and kill it.  It must leave
#    an incomplete bookmark, which a redacted send must refuse, and the
#    pool must still export.  The same zfs redact must finish the list,
#    and the redacted send must be received.  A signal doesn't always
#    stop the redaction; then the bookmark is complete and must have the
#    whole list, and the kill is tried again, up to three times.
#

typeset ds_name="incomplete"
typeset sendfs="$POOL/$ds_name"
typeset recvfs="$POOL2/$ds_name"
typeset clone="$POOL/${ds_name}_clone"
typeset tmpdir="$(get_prop mountpoint $POOL)/tmp"
typeset stream=$(mktemp $tmpdir/stream.XXXX)
typeset zdbout=$(mktemp $tmpdir/zdb.XXXX)
typeset reflist=$(mktemp $tmpdir/reflist.XXXX)
typeset list=$(mktemp $tmpdir/list.XXXX)
typeset inodes=$(mktemp $tmpdir/inodes.XXXX)
typeset -i nfiles=2000
typeset -i i try lo removed_obj kept_obj
typeset mntpnt files pid

function cleanup
{
	zinject -c all
	if [[ -n $pid ]]; then
		kill -9 $pid 2>/dev/null
		wait $pid 2>/dev/null
	fi
	poolexists $POOL || zpool import $POOL
	redacted_cleanup $sendfs $recvfs
}
log_onexit cleanup

# Print the entries of a bookmark's redaction list, one to a line.
function list_entries
{
	zdb -vv $1 2>/dev/null | tr -d '\n\t' | grep -o '{object: [^}]*}'
}

# Export and import the pool, so that the next redaction reads from disk.
function reimport
{
	log_must zpool export $POOL
	log_must zpool import $POOL
}

# Run zfs redact with a read error in the block of dnodes of snapshot $1 that
# holds object $2.  It must fail.  It reports this as an "internal error",
# which log_mustnot takes for a failure of the test.
function redact_with_error
{
	typeset objset=$(zfs get -Hpo value objsetid $1)

	reimport
	log_must zinject -b $(printf '%x:0:0:%x' $objset $(($2 / 32))) \
	    -e io -a $POOL
	zfs redact $sendfs@snap book $clone@snap >/dev/null 2>&1
	(($? != 0)) || log_fail "zfs redact succeeded in spite of a read error"
	log_must zinject -c all
	log_must zpool clear $POOL
}

# The bookmark's list must be unfinished, and a redacted send must refuse it.
function verify_incomplete
{
	log_must sync_pool $POOL
	log_must eval "zdb $sendfs#book >$zdbout"
	log_must grep -q '(incomplete)' $zdbout
	log_mustnot eval "zfs send --redact book $sendfs@snap >$stream"
}

# The same zfs redact must finish the list, with the entries of the
# reference list.
function resume_and_verify
{
	log_must zfs redact $sendfs@snap book $clone@snap
	log_must sync_pool $POOL
	log_must eval "zdb $sendfs#book >$zdbout"
	log_must grep -q 'Progress: complete' $zdbout
	log_must eval "list_entries $sendfs#book >$list"
	log_must cmp $reflist $list
}

log_must zfs create -o compression=off $sendfs
mntpnt=$(get_prop mountpoint $sendfs)
for i in {1..$nfiles}; do
	echo a >$mntpnt/$i
done
log_must zfs snapshot $sendfs@snap
log_must zfs clone $sendfs@snap $clone
mntpnt=$(get_prop mountpoint $clone)
for i in {1..$nfiles}; do
	echo b >$mntpnt/$i
done

#
# A block of dnodes holds 32 of them.  Remove the files in eight blocks.
# Note the object of the removed file in the middle of them, and of the
# last file before them, which stays.
#
log_must eval "ls -i $mntpnt | sort -n >$inodes"
lo=$((($(get_objnum $mntpnt/1) / 32 + 8) * 32))
files=$(awk -v lo=$lo '$1 >= lo && $1 < lo + 256 { printf("%s ", $2) }' \
    $inodes)
[[ -n $files ]] || log_fail "No file has an object number from $lo"
removed_obj=$(awk -v lo=$lo '$1 >= lo && $1 < lo + 256 { o[n++] = $1 }
    END { print o[int(n / 2)] }' $inodes)
kept_obj=$(awk -v lo=$lo '$1 < lo { o = $1 } END { print o }' $inodes)
log_must eval "cd $mntpnt && rm $files && cd /"
log_must zfs snapshot $clone@snap

# Every file was rewritten or removed, so each has an entry.
log_must zfs redact $sendfs@snap ref $clone@snap
log_must sync_pool $POOL
log_must eval "zdb $sendfs#ref >$zdbout"
log_must grep -q 'Progress: complete' $zdbout
log_must grep -q "Length: $nfiles\$" $zdbout
log_must eval "list_entries $sendfs#ref >$reflist"

redact_with_error $sendfs@snap $removed_obj
verify_incomplete
resume_and_verify

log_must zfs destroy $sendfs#book
redact_with_error $clone@snap $kept_obj
verify_incomplete
resume_and_verify

#
# The bookmark can be seen before zfs redact has started its threads, and on
# Linux a signal that arrives while it starts them may not be noticed until
# the redaction ends: spl_kthread_create() clears the pending flag when
# kthread_create() is interrupted.  So give it a moment first.  If the
# redaction ran to its end all the same, its list must be the whole one,
# and it is killed again.
#
for try in 1 2 3; do
	log_must zfs destroy $sendfs#book
	reimport
	log_must zinject -d $DISK1 -D 200:1 -T read $POOL
	zfs redact $sendfs@snap book $clone@snap &
	pid=$!
	for i in {1..600}; do
		bkmarkexists $sendfs#book && break
		sleep 0.1
	done
	log_must bkmarkexists $sendfs#book
	sleep 1
	kill -TERM $pid
	wait $pid
	pid=""
	log_must zinject -c all
	log_must sync_pool $POOL
	log_must eval "zdb $sendfs#book >$zdbout"
	grep -q '(incomplete)' $zdbout && break
	log_note "the signal did not stop zfs redact (attempt $try)"
	log_must grep -q 'Progress: complete' $zdbout
	log_must eval "list_entries $sendfs#book >$list"
	log_must cmp $reflist $list
done
if grep -q '(incomplete)' $zdbout; then
	verify_incomplete
	reimport
	resume_and_verify
fi

log_must eval "zfs send --redact book $sendfs@snap >$stream"
log_must eval "zfs recv $recvfs <$stream"

log_pass "A redaction that doesn't finish leaves an incomplete bookmark."
