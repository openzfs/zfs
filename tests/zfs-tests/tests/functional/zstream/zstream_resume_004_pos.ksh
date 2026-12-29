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
# Verify that "zstream resume" completes a receive of a compound stream
# (zfs send -R, -p, -h or -b) that was interrupted in any of its
# substreams.
#
# Strategy:
# 1. Create a file system with descendants, user properties and two
#    snapshots, and an encrypted one like it.
# 2. Map each stream's records to their byte offsets and substreams from
#    "zstream dump -v" output, and check that the map accounts for every
#    byte of the stream.
# 3. For each substream that has a WRITE record, cut the stream in the
#    middle of the payload of its middle WRITE record.  A substream with
#    no WRITE record is a few hundred bytes long, and a cut in it leaves
#    no resume token.
# 4. Receive the cut stream with "zfs recv -s", and check that the token
#    names the snapshot of the substream that was cut.
# 5. Build the rest with "zstream resume", reading the stream both from a
#    file and from a pipe, and check that the two are identical.
# 6. Receive it with the original options, and check that every snapshot
#    in the stream was received with the source's guid, with the user
#    properties of its file system when the stream carries them, with
#    the matching encryption root for raw streams, and, for unencrypted
#    streams, with the same contents.
# 7. Interrupt one resumed stream again, and resume from the original
#    stream once more.
#
# A raw full replication stream is cut only in its first substream.  A
# descendant that is completed by a resumed stream keeps its own
# encryption root rather than inheriting one, as it does when the receive
# is resumed with "zfs send -t".
#

verify_runnable "both"

log_assert "Verify zstream resume completes receives of compound streams."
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
typeset passphrase="password"
typeset token

#
# Receive <file> into <dst>, expecting it to be interrupted, and set token
# to the resume token, which must name <snapshot>.
#
function interrupted_recv # <name> <file> <dst> <recv options> <snapshot>
{
	typeset name=$1 file=$2 dst=$3 opts=$4 snap=$5
	typeset fs

	log_mustnot eval "zfs recv -s $opts $dst < $file"
	fs=$(zfs get -H -r -o name,value receive_resume_token $dst |
	    awk '$2 != "-" { print $1; exit }')
	[[ -n $fs ]] || log_fail "$name: no resume token in $dst"
	token=$(get_prop receive_resume_token $fs)
	[[ $(zstream token $token | awk '$1 == "toname:" { print $2 }') == \
	    "'$snap'" ]] || log_fail "$name: the token does not name $snap"
}

# Resume from <stream> with <token> into $resumed, from a file and a pipe.
function resume_both # <name> <token>
{
	log_must eval "zstream resume $2 $stream > $resumed"
	log_must eval "cat $stream | zstream resume $2 > $piped"
	cmp -s $resumed $piped ||
	    log_fail "$1: zstream resume output from a pipe differs"
}

#
# Cut <stream> in each substream that has a WRITE record, or only in the
# first when <which> is "first", resume and verify.
#
function test_cuts # <name> <srcfs> <base send args or -> <recv options> \
    # <props|-> <data|-> <all|first>
{
	typeset name=$1 src=$2 base=$3 opts=$4 props=$5 data=$6 which=$7
	typeset -i size=$(stat_size $stream)
	typeset -i n=0
	typeset s snap off dst

	record_map $stream
	[[ $(awk '$1 == "TOTAL" { print $2 }' $map) == $size ]] ||
	    log_fail "$name: record map does not cover the $size byte stream"

	while read -r s snap; do
		((s == 0)) && continue
		[[ $which == "first" ]] && ((s > 1)) && break
		off=$(write_cut $s)
		if [[ -z $off ]]; then
			log_note "$name: substream $s ($snap) has no WRITE"
			continue
		fi
		log_note "$name: cut substream $s ($snap) at byte $off of $size"
		dst=$recvfs$((n++))
		[[ $base == "-" ]] ||
		    log_must eval "zfs send $base | zfs recv $opts $dst"
		log_must eval "head -c $off $stream > $partial"
		interrupted_recv $name $partial $dst "$opts" $snap
		resume_both $name $token
		log_must eval "zfs recv -s $opts $dst < $resumed"
		verify_recv $name $src $dst $props $data
		destroy_dataset $dst -r
	done < $names
	((n > 0)) || log_fail "$name: no substream was cut"
}

log_must zfs create -o compress=lz4 $sendfs
populate $sendfs
log_must eval "echo $passphrase | zfs create -o encryption=on" \
    "-o keyformat=passphrase $encfs"
populate $encfs

log_must eval "zfs send -R $sendfs@s2 > $stream"
test_cuts R $sendfs - "" props data all

log_must eval "zfs send -R -I @s1 $sendfs@s2 > $stream"
test_cuts R_I $sendfs "-R $sendfs@s1" "-F" props data all

log_must eval "zfs send -p $sendfs@s2 > $stream"
test_cuts p $sendfs - "" props data all

log_must eval "zfs send -h $sendfs@s2 > $stream"
test_cuts h $sendfs - "" - data all

log_must eval "zfs send -b $sendfs@s2 > $stream"
test_cuts b $sendfs - "" - data all

log_must eval "zfs send -Rw $encfs@s2 > $stream"
test_cuts Rw $encfs - "" props - first

log_must eval "zfs send -Rw -I @s1 $encfs@s2 > $stream"
test_cuts Rw_I $encfs "-Rw $encfs@s1" "-F" props - all

#
# Interrupt a resumed stream in the last substream that has a WRITE record,
# and resume from the original stream again.  The first substream is the
# top-level file system's first snapshot.
#
log_must eval "zfs send -R $sendfs@s2 > $stream"
record_map $stream
typeset -i last=0
typeset s snap
while read -r s snap; do
	((s > 1)) && [[ -n $(write_cut $s) ]] && last=$s
done < $names
((last > 1)) || log_fail "twice: no later substream has a WRITE record"
typeset dst=$recvfs
log_must eval "head -c $(write_cut 1) $stream > $partial"
interrupted_recv twice $partial $dst "" $(awk '$1 == 1 { print $2 }' $names)
resume_both twice $token
# Everything the resumed stream leaves out comes before substream $last.
typeset -i shift=$(( $(stat_size $stream) - $(stat_size $resumed) ))
log_must eval "head -c $(( $(write_cut $last) - shift )) $resumed > $partial"
interrupted_recv twice $partial $dst "" \
    $(awk -v s=$last '$1 == s { print $2 }' $names)
resume_both twice $token
log_must eval "zfs recv -s $dst < $resumed"
verify_recv twice $sendfs $dst props data

log_pass "zstream resume completes receives of compound streams."
