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

. $STF_SUITE/tests/functional/zstream/zstream.kshlib

#
# Description:
# Verify that "zstream resume" completes a receive interrupted at each kind
# of record boundary in full, -Lec, raw and incremental streams.
#
# Strategy:
# 1. Create file systems whose streams contain every record type of
#    interest: OBJECT, WRITE (several per object), FREE (sparse files),
#    SPILL (xattr=sa with large xattrs), WRITE_EMBEDDED (-e), OBJECT_RANGE
#    (raw) and FREEOBJECTS.
# 2. Map each stream's records to their byte offsets from "zstream dump -v"
#    output, and check that the map accounts for every byte of the stream
#    and contains each record type the stream must have.
# 3. For each stream, cut it at these points, each at most once:
#    - exactly at the middle OBJECT record,
#    - inside the header of the middle WRITE record,
#    - in the middle of the middle WRITE record's payload,
#    - exactly at a WRITE that follows a WRITE of the same object,
#    - in the middle of the first SPILL record's payload,
#    - exactly at the middle FREE record,
#    - inside the first WRITE_EMBEDDED record's payload,
#    - exactly at the last OBJECT_RANGE record,
#    - exactly at the last FREEOBJECTS record,
#    - exactly at the END record.
#    A cut that ends inside or just after the DRR_BEGIN record leaves no
#    resume token, so there is nothing to resume there.
# 4. Receive the cut stream with "zfs recv -s", build the rest with
#    "zstream resume -v", and check that the input stream offset it reports
#    is a record boundary at or before the cut.
# 5. Receive the resumed stream into a file system of its own.  After all
#    cuts of a stream, export and import the pool, and compare each
#    received snapshot with the source: guid, data and xattrs.
#

verify_runnable "both"

log_assert "Verify zstream resume at each kind of record boundary."
log_onexit cleanup_pool $POOL

typeset sendfs=$POOL/fs
typeset encfs=$POOL/enc
typeset recvfs=$POOL/recv
typeset stream=$BACKDIR/stream
typeset map=$BACKDIR/map
typeset partial=$BACKDIR/partial
typeset resumed=$BACKDIR/resumed
typeset errfile=$BACKDIR/err
typeset passphrase="password"

function populate # <fs>
{
	typeset dir=$(get_prop mountpoint $1)
	typeset value=$(head -c 200 /dev/zero | tr '\0' 'v')
	typeset -i i

	for ((i = 0; i < 4; i++)); do
		log_must dd if=/dev/urandom of=$dir/file$i bs=128k count=3 \
		    status=none
	done
	log_must dd if=/dev/urandom of=$dir/large bs=1M count=2 status=none
	log_must truncate -s 8M $dir/sparse
	log_must dd if=/dev/urandom of=$dir/sparse bs=1M seek=4 count=1 \
	    conv=notrunc status=none
	log_must truncate -s 16384 $dir/embedded
	log_must dd if=/dev/urandom of=$dir/embedded seek=16376 bs=1 \
	    count=8 conv=notrunc status=none
	log_must touch $dir/spill
	#
	# With legacy dnodes, a dnode block holds 32 objects.  64 more
	# objects give a raw stream more than one OBJECT_RANGE record.
	#
	typeset names=""
	for ((i = 0; i < 64; i++)); do
		names="$names $dir/empty$i"
	done
	log_must touch $names
	for ((i = 0; i < 8; i++)); do
		log_must set_xattr "attr$i" "$value" $dir/spill
	done
}

#
# Write "<stream offset> <type> <object> <payload bytes>" for each record,
# then "TOTAL <bytes>".  Each record is a dmu_replay_record_t (312 bytes)
# followed by its payload.
#
function record_map # <stream>
{
	zstream dump -v $1 | awk '
	function val(k,   m) {
		if (!match($0, "(^| )" k " = [0-9]+"))
			return (0)
		m = substr($0, RSTART, RLENGTH)
		sub(/.* = /, "", m)
		return (m + 0)
	}
	function r8(n) { return (int((n + 7) / 8) * 8) }
	function rec(t, o, p) { print pos, t, o, p; pos += 312 + p }
	/^BEGIN record/ { begin = 1; next }
	begin && /^\tpayloadlen = / { rec("BEGIN", 0, $3); begin = 0 }
	/^OBJECT object = / {
		p = val("raw_bonuslen")
		if (p == 0)
			p = r8(val("bonuslen"))
		rec("OBJECT", val("object"), p)
	}
	/^FREEOBJECTS / { rec("FREEOBJECTS", val("firstobj"), 0) }
	/^WRITE object = / {
		rec("WRITE", val("object"), val("payload_size"))
	}
	/^FREE object = / { rec("FREE", val("object"), 0) }
	/^SPILL block / { rec("SPILL", val("object"), val("payload_size")) }
	/^WRITE_EMBEDDED / {
		rec("WRITE_EMBEDDED", val("object"), r8(val("psize")))
	}
	/^OBJECT_RANGE / { rec("OBJECT_RANGE", val("firstobj"), 0) }
	/^END checksum/ { rec("END", 0, 0) }
	END { print "TOTAL", pos }' > $map
}

# Print the offset of a record of the given type: the first, the middle
# or the last one.
function record_offset # <type> <first|mid|last>
{
	awk -v t=$1 -v w=$2 '
	$2 == t { o[++n] = $1 }
	END {
		if (n == 0)
			exit
		print o[w == "first" ? 1 : w == "last" ? n : int((n + 1) / 2)]
	}' $map
}

function payload_len # <offset>
{
	awk -v off=$1 '$1 == off { print $4 }' $map
}

# Print the offset of the first WRITE that follows a WRITE of its object.
function write_after_write
{
	awk '$2 == "WRITE" && t == "WRITE" && $3 == o { print $1; exit }
	    { t = $2; o = $3 }' $map
}

function load_keys
{
	typeset fs

	for fs in $(zfs list -H -o name -r $POOL); do
		[[ $(get_prop encryption $fs) == "off" ]] && continue
		[[ $(get_prop keystatus $fs) == "available" ]] ||
		    log_must eval "echo $passphrase | zfs load-key $fs"
	done
}

#
# Cut the stream at each point that applies to it, resume, receive and
# verify.  <types> lists the record types the stream must contain.
#
function test_cuts # <name> <srcsnap> <base snapshot or -> <types>
{
	typeset name=$1
	typeset src=$2
	typeset base=$3
	typeset types=$4
	typeset -i size=$(stat_size $stream)
	typeset t off cut token reported
	typeset -i ncuts=0
	set -A cuts

	record_map $stream
	[[ $(awk '$1 == "TOTAL" { print $2 }' $map) == $size ]] ||
	    log_fail "$name: record map does not cover the $size byte stream"
	for t in $types; do
		[[ -n $(record_offset $t first) ]] ||
		    log_fail "$name: stream has no $t record"
	done

	off=$(record_offset OBJECT mid)
	cuts[ncuts++]="at_OBJECT:$off"
	off=$(record_offset WRITE mid)
	cuts[ncuts++]="in_WRITE_header:$((off + 100))"
	cuts[ncuts++]="in_WRITE_payload:$((off + 312 + \
	    $(payload_len $off) / 2))"
	off=$(write_after_write)
	[[ -n $off ]] && cuts[ncuts++]="at_WRITE_after_WRITE:$off"
	off=$(record_offset SPILL first)
	[[ -n $off ]] && cuts[ncuts++]="in_SPILL_payload:$((off + 312 + \
	    $(payload_len $off) / 2))"
	off=$(record_offset FREE mid)
	cuts[ncuts++]="at_FREE:$off"
	off=$(record_offset WRITE_EMBEDDED first)
	[[ -n $off ]] && cuts[ncuts++]="in_WRITE_EMBEDDED:$((off + 312 + 4))"
	off=$(record_offset OBJECT_RANGE last)
	if [[ -n $off ]]; then
		[[ $off != $(record_offset OBJECT_RANGE first) ]] ||
		    log_fail "$name: stream has one OBJECT_RANGE record"
		cuts[ncuts++]="at_OBJECT_RANGE:$off"
	fi
	off=$(record_offset FREEOBJECTS last)
	cuts[ncuts++]="at_FREEOBJECTS:$off"
	off=$(record_offset END first)
	cuts[ncuts++]="at_END:$off"

	typeset -i i=0
	for cut in "${cuts[@]}"; do
		off=${cut##*:}
		log_note "$name: cut ${cut%%:*} at byte $off of $size"

		if [[ $base != "-" ]]; then
			log_must eval "zfs send $base | zfs recv $recvfs$i"
		fi
		log_must eval "head -c $off $stream > $partial"
		log_mustnot eval "zfs recv -s $recvfs$i < $partial"
		datasetexists $recvfs$i ||
		    log_fail "$name: ${cut%%:*}: nothing received to resume"
		token=$(get_prop receive_resume_token $recvfs$i)
		[[ $token != "-" ]] || log_fail "$name: no resume token"

		log_must eval "zstream resume -v $token $stream > $resumed" \
		    "2>$errfile"
		reported=$(sed -n 's/.*input stream offset \([0-9]*\);.*/\1/p' \
		    $errfile)
		[[ -n $reported ]] && ((reported <= off)) ||
		    log_fail "$name: resumed at '$reported', cut at $off"
		awk -v r=$reported '$1 == r { f = 1 } END { exit !f }' $map ||
		    log_fail "$name: resume offset $reported is not a record"

		log_must eval "zfs recv -s $recvfs$i < $resumed"
		((i++))
	done

	# Verify from disk, not from what is cached.
	log_must zpool export $POOL
	log_must zpool import $POOL
	load_keys
	ismounted ${src%@*} || log_must zfs mount ${src%@*}
	typeset snapdir=$(get_prop mountpoint ${src%@*})/.zfs/snapshot/${src#*@}
	for ((i = 0; i < ncuts; i++)); do
		log_note "$name: verify cut ${cuts[i]%%:*}"
		ismounted $recvfs$i || log_must zfs mount $recvfs$i
		[[ $(get_prop guid $src) == \
		    $(get_prop guid $recvfs$i@${src#*@}) ]] ||
		    log_fail "$name: ${cuts[i]%%:*}: received guid differs"
		log_must directory_diff $snapdir \
		    $(get_prop mountpoint $recvfs$i)/.zfs/snapshot/${src#*@}
		destroy_dataset $recvfs$i -r
	done
}

log_must zfs create -o recordsize=1m -o compress=lz4 -o xattr=sa \
    -o dnodesize=legacy $sendfs
populate $sendfs
log_must zfs snapshot $sendfs@a
log_must eval "echo $passphrase | zfs create -o encryption=on" \
    "-o keyformat=passphrase -o recordsize=1m -o xattr=sa" \
    "-o dnodesize=legacy $encfs"
populate $encfs
log_must zfs snapshot $encfs@a

typeset common="OBJECT WRITE FREE SPILL FREEOBJECTS"

log_must eval "zfs send $sendfs@a > $stream"
test_cuts full $sendfs@a - "$common"

log_must eval "zfs send -Lec $sendfs@a > $stream"
test_cuts Lec $sendfs@a - "$common WRITE_EMBEDDED"

log_must eval "zfs send -w $encfs@a > $stream"
test_cuts raw $encfs@a - "$common OBJECT_RANGE"

typeset dir=$(get_prop mountpoint $sendfs)
log_must rm $dir/file1
log_must dd if=/dev/urandom of=$dir/file2 bs=128k count=2 conv=notrunc \
    status=none
log_must dd if=/dev/urandom of=$dir/sparse bs=1M seek=6 count=1 \
    conv=notrunc status=none
log_must set_xattr attr9 "$(head -c 200 /dev/zero | tr '\0' 'w')" \
    $dir/spill
log_must zfs snapshot $sendfs@b
log_must eval "zfs send -i @a $sendfs@b > $stream"
test_cuts incremental $sendfs@b $sendfs@a "$common"

log_pass "zstream resume works at each kind of record boundary."
