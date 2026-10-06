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

. $STF_SUITE/tests/functional/zstream/zstream_resume.kshlib

#
# Description:
# Verify that "zstream resume -d" completes a receive that was interrupted
# anywhere, using the receiving dataset rather than a resume token.
#
# Strategy:
# 1. Create a file system with descendants, user properties and two
#    snapshots, and an encrypted one like it.
# 2. Map each stream's records to their byte offsets and substreams.
# 3. For each substream that has a WRITE record, interrupt the receive in
#    three ways: in the middle of the substream with "zfs recv -s", which
#    leaves a resume token; exactly at the substream's DRR_BEGIN record,
#    which leaves none; and in the middle of the substream without -s,
#    which discards the partly received snapshot and leaves none.
# 4. Build the rest with "zstream resume -d", from a file and from a pipe,
#    and check that the two are identical.
# 5. Receive it with the original options, and check that every snapshot
#    was received with the source's guid, encryption root, user properties
#    and contents.
# 6. Do the same for a non-compound stream, and for a receive into a
#    dataset that does not exist.
# 7. Check that "zstream resume -d" fails when the dataset has every
#    snapshot in the stream, when two datasets under it have a partial
#    receive, and when its resume token names a snapshot that is not in
#    the stream.
#

verify_runnable "both"

log_assert "Verify zstream resume -d completes interrupted receives."
log_onexit cleanup_pool $POOL

typeset sendfs=$POOL/fs
typeset encfs=$POOL/enc
typeset recvfs=$POOL/recv
typeset stream=$BACKDIR/stream
typeset map=$BACKDIR/map
typeset names=$BACKDIR/names
typeset partial=$BACKDIR/partial
typeset resumed=$BACKDIR/resumed
typeset piped=$BACKDIR/piped
typeset errfile=$BACKDIR/err
typeset passphrase="password"

# Print the offset of the DRR_BEGIN record of a substream.
function begin_offset # <substream>
{
	awk -v s=$1 '$2 == "BEGIN" && $3 == s { print $1; exit }' $map
}

# Print the datasets under <dst> that have a resume token.
function token_holders # <dst>
{
	zfs get -H -r -o name,value receive_resume_token $1 2>/dev/null |
	    awk '$2 != "-" { print $1 }'
}

#
# Resume <stream> into $resumed with "zstream resume -d <dst>", from a file
# and a pipe, then receive it into <dst>.
#
function resume_recv # <name> <dst> <recv options>
{
	log_must eval "zstream resume -d $2 $stream > $resumed"
	log_must eval "cat $stream | zstream resume -d $2 > $piped"
	cmp -s $resumed $piped ||
	    log_fail "$1: zstream resume -d output from a pipe differs"
	log_must eval "zfs recv -s $3 $2 < $resumed"
}

#
# Interrupt a receive of <stream> in each substream that has a WRITE record,
# in each of three ways, continue it with "zstream resume -d" and verify.
#
function test_cuts # <name> <srcfs> <base send args or -> <recv options> \
    # <props|-> <data|->
{
	typeset name=$1 src=$2 base=$3 opts=$4 props=$5 data=$6
	typeset -i size=$(stat_size $stream)
	typeset -i n=0
	typeset s snap off how dst holders recvs

	record_map $stream
	[[ $(awk '$1 == "TOTAL" { print $2 }' $map) == $size ]] ||
	    log_fail "$name: record map does not cover the $size byte stream"

	while read -r s snap; do
		((s == 0)) && continue
		[[ -n $(write_cut $s) ]] || continue
		for how in token boundary nos; do
			recvs=-s
			case $how in
			token)	off=$(write_cut $s) ;;
			boundary) off=$(begin_offset $s) ;;
			nos)	off=$(write_cut $s); recvs= ;;
			esac
			log_note "$name: $how cut in substream $s ($snap)" \
			    "at byte $off of $size"
			dst=$recvfs$((n++))
			[[ $base == "-" ]] ||
			    log_must eval "zfs send $base | zfs recv $opts $dst"
			log_must eval "head -c $off $stream > $partial"
			log_mustnot eval "zfs recv $recvs $opts $dst < $partial"
			holders=$(token_holders $dst)
			if [[ $how == "token" ]]; then
				[[ -n $holders ]] ||
				    log_fail "$name: $how: no resume token"
			else
				[[ -z $holders ]] ||
				    log_fail "$name: $how: $holders has a token"
			fi
			resume_recv $name $dst "$opts"
			verify_recv $name $src $dst $props $data
			destroy_dataset $dst -r
		done
	done < $names
	((n > 0)) || log_fail "$name: no substream was cut"
}

log_must zfs create -o compress=lz4 $sendfs
populate $sendfs
log_must eval "echo $passphrase | zfs create -o encryption=on" \
    "-o keyformat=passphrase $encfs"
populate $encfs

log_must eval "zfs send -R $sendfs@s2 > $stream"
test_cuts R $sendfs - "" props data

log_must eval "zfs send -R -I @s1 $sendfs@s2 > $stream"
test_cuts R_I $sendfs "-R $sendfs@s1" "-F" props data

log_must eval "zfs send -Rw -I @s1 $encfs@s2 > $stream"
test_cuts Rw_I $encfs "-Rw $encfs@s1" "-F" props -

# A non-compound stream is treated as a single substream.
log_must eval "zfs send $sendfs@s2 > $stream"
record_map $stream
log_must eval "head -c $(write_cut 0) $stream > $partial"
log_mustnot eval "zfs recv -s $recvfs < $partial"
[[ -n $(token_holders $recvfs) ]] || log_fail "plain: no resume token"
resume_recv plain $recvfs ""
[[ $(get_prop guid $sendfs@s2) == $(get_prop guid $recvfs@s2) ]] ||
    log_fail "plain: $recvfs@s2 was not received with $sendfs@s2's guid"
log_must directory_diff $(get_prop mountpoint $sendfs)/.zfs/snapshot/s2 \
    $(get_prop mountpoint $recvfs)/.zfs/snapshot/s2

# Every snapshot in the stream has been received.
log_mustnot eval "zstream resume -d $recvfs $stream > $resumed 2> $errfile"
log_must grep -q "already has" $errfile
destroy_dataset $recvfs -r

# Nothing was received: the whole stream is passed through.
log_must eval "zfs send -R $sendfs@s2 > $stream"
record_map $stream
resume_recv none $recvfs ""
verify_recv none $sendfs $recvfs props data
cmp -s $stream $resumed ||
    log_fail "none: the stream was not passed through unchanged"
log_mustnot eval "zstream resume -d $recvfs $stream > $resumed 2> $errfile"
log_must grep -q "already has every snapshot" $errfile
destroy_dataset $recvfs -r

# Two datasets under the receiving dataset have a partial receive.
log_must zfs create $recvfs
for fs in a c; do
	log_must eval "zfs send $sendfs/$fs@s1 > $BACKDIR/$fs"
	record_map $BACKDIR/$fs
	log_must eval "head -c $(write_cut 0) $BACKDIR/$fs > $partial"
	log_mustnot eval "zfs recv -s $recvfs/$fs < $partial"
done
log_mustnot eval "zstream resume -d $recvfs $stream > $resumed 2> $errfile"
log_must grep -q "have a partial receive" $errfile

# The resume token names a snapshot that is not in the stream.
log_must zfs receive -A $recvfs/c
log_must eval "zfs send -R $sendfs/c@s2 > $stream"
log_mustnot eval "zstream resume -d $recvfs $stream > $resumed 2> $errfile"
log_must grep -q "which is not in the stream" $errfile

log_pass "zstream resume -d completes interrupted receives."
