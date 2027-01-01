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
. $STF_SUITE/tests/functional/rsend/rsend.kshlib

#
# Description:
# The size estimate of a resumed send subtracts the bytes that the
# interrupted send already wrote. When a stream sent without -c is
# resumed with -c, those bytes are uncompressed, while the estimate is
# for a compressed stream. The estimate must still be close to the size
# of the resumed stream, and must not wrap around to a value near 2^64.
#
# Strategy:
# 1. Write compressible data to a compression=lz4 dataset.
# 2. Send a full stream without -c and receive 90% of it with -s.
# 3. For 'zfs send -t' with and without -c, check that the dry-run
#    estimate is within a factor of two of the size of the stream.
# 4. Receive the rest of the stream, as resumed with -c.
# 5. Repeat with an incremental stream, then check the received data.
#

verify_runnable "both"

sendfs=$POOL/estimate_send
recvfs=$POOL2/estimate_recv
stream=$BACKDIR/estimate.zsend
resumed=$BACKDIR/estimate_resumed.zsend

function cleanup
{
	datasetexists $sendfs && destroy_dataset $sendfs -r
	datasetexists $recvfs && destroy_dataset $recvfs -r
	rm -f $stream $resumed
}

#
# Write about 20 MB of text that lz4 compresses well, but not to nothing.
#
function write_compressible # <file> <tag>
{
	awk -v tag="$2" 'BEGIN {
		for (i = 0; i < 500000; i++)
			printf("%s: line %d of a compressible file\n", tag, i)
	}' > $1
}

#
# Receive the first 90% of the stream in $stream with -s, then check the
# estimates for the resume token it leaves behind against the size of
# the resumed streams.
#
function check_estimates # <stream size>
{
	typeset size=$1
	typeset token flags est rsize

	# Most of the stream must be file data, which -c compresses.
	(( size > 10000000 )) || log_fail "the stream is only $size bytes"
	log_must truncate -s $((size * 9 / 10)) $stream
	log_mustnot eval "zfs receive -su $recvfs < $stream"
	token=$(get_prop receive_resume_token $recvfs)
	[[ -n $token && $token != "-" ]] || log_fail "no resume token"

	for flags in "" "-c"; do
		est=$(zfs send -nP $flags -t $token | \
		    awk '$1 == "size" { print $2 }')
		log_must eval "zfs send $flags -t $token > $resumed"
		rsize=$(stat_size $resumed)
		log_note "zfs send $flags -t: estimate $est, stream $rsize"
		[[ $est == +([0-9]) ]] || log_fail "no estimate: '$est'"
		awk -v est=$est -v rsize=$rsize \
		    'BEGIN { exit !(est >= rsize / 2 && est <= rsize * 2) }' ||
		    log_fail "estimate with '$flags' is $est," \
		    "the resumed stream has $rsize bytes"
	done

	# $resumed is the stream resumed with -c
	log_must eval "zfs receive -su $recvfs < $resumed"
}

log_assert "The estimate of a resumed send is close to its stream size"
log_onexit cleanup

log_must zfs create -o compression=lz4 $sendfs
log_must write_compressible /$sendfs/file1 full
log_must zfs snapshot $sendfs@a
log_must eval "zfs send $sendfs@a > $stream"
check_estimates $(stat_size $stream)

log_must write_compressible /$sendfs/file2 incremental
log_must zfs snapshot $sendfs@b
log_must eval "zfs send -i @a $sendfs@b > $stream"
check_estimates $(stat_size $stream)

log_must zfs mount $recvfs
log_must cmp /$sendfs/file1 /$recvfs/file1
log_must cmp /$sendfs/file2 /$recvfs/file2

log_pass "The estimate of a resumed send is close to its stream size"
